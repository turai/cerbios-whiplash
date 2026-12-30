/* ntfsd: see ntfsd.h. ntfs-3g behind fsd's table.
 *
 * The library knows a file or folder ("inode") by its number, and must never
 * have one open twice: each has a copy of its record, and the one closed last
 * would win. So whatever is done opens and closes what it needs, folders
 * first, and only files that a program has open stay so (File, one for each
 * number); everything looks there before it opens one. */
#include "ntfsd.h"
#include "library.h"
#include "runtime.h"

#define SETTABLE 0x27u  // read-only, hidden, system, archive: the same bits as FILE_ATTRIBUTE_*
#define THROUGH 65536u
#define FAR 1048576
#define RESERVE 65536u  // bytes of memory that must be there before a change begins, and 2 clusters

typedef struct File {
    struct File *next;
    struct Volume *volume;
    u64 number;
    u32 uses;
    ntfs_inode *inode;
    ntfs_attr *data;
    bool told;  // of a write that is refused
} File;

typedef struct Volume {
    FSD_DISK *disk;
    ntfs_volume *ntfs;
    File *files;
    bool counted;  // the free clusters
} Volume;

static NTSTATUS problem(const Volume *v)
{
    switch (errno) {
    case EIO: return NT_SUCCESS(v->disk->trouble) ? STATUS_FILE_CORRUPT_ERROR : v->disk->trouble;
    case ENOENT: return STATUS_OBJECT_NAME_NOT_FOUND;
    case ENOTDIR: return STATUS_OBJECT_PATH_NOT_FOUND;
    case EINVAL: case EILSEQ: case ENAMETOOLONG: return STATUS_OBJECT_NAME_INVALID;
    case EEXIST: return STATUS_OBJECT_NAME_COLLISION;
    case ENOTEMPTY: return STATUS_DIRECTORY_NOT_EMPTY;
    case ENOSPC: return STATUS_DISK_FULL;
    case ENOMEM: return STATUS_INSUFFICIENT_RESOURCES;
    case EROFS: return STATUS_MEDIA_WRITE_PROTECTED;
    case EACCES: case EPERM: return STATUS_ACCESS_DENIED;  // encrypted
    case EOPNOTSUPP: return STATUS_NOT_IMPLEMENTED;
    default: return STATUS_FILE_CORRUPT_ERROR;
    }
}

static bool read_only(const Volume *v) { return NVolReadOnly(v->ntfs); }

static bool reserved(const Volume *v) { return reserve_memory(RESERVE + 2 * v->ntfs->cluster_size); }

// Before every change
static NTSTATUS may_write(const Volume *v)
{
    if (read_only(v)) return STATUS_MEDIA_WRITE_PROTECTED;
    if (!reserved(v)) return STATUS_INSUFFICIENT_RESOURCES;
    reserve_open(true);
    return STATUS_SUCCESS;
}

// After one of an open file: without a reserve, what the library still wants to write is written now.
static void may_wait(const File *f)
{
    if (!reserved(f->volume)) ntfs_inode_sync(f->inode);
}

// Nothing has been written for a while
static void rest(void *own)
{
    for (File *f = ((Volume *)own)->files; f; f = f->next) ntfs_inode_sync(f->inode);
    reserve_open(false);
    reserve_free();
}

// --- finding things -------------------------------------------------------------

static File *file_with(const Volume *v, u64 number)
{
    File *f = v->files;
    while (f && f->number != number) f = f->next;
    return f;
}

static bool is_folder(const ntfs_inode *inode) { return inode->mrec->flags & MFT_RECORD_IS_DIRECTORY; }

// A folder, to be closed again with ntfs_inode_close(). NULL: *status
static ntfs_inode *open_folder(const Volume *v, u64 number, NTSTATUS *status)
{
    ntfs_inode *folder = file_with(v, number) ? NULL : ntfs_inode_open(v->ntfs, number);
    if (folder && is_folder(folder) && !(folder->flags & FILE_ATTR_REPARSE_POINT)) return folder;
    *status = STATUS_OBJECT_PATH_NOT_FOUND;
    if (folder) ntfs_inode_close(folder);
    return NULL;
}

// A name for the library, to be freed; NULL: *status. Only names Windows allows too.
static ntfschar *name_of(const Volume *v, const char *name, u8 *length, NTSTATUS *status)
{
    ntfschar *wide = NULL;
    int n = ntfs_mbstoucs(name, &wide);
    if (n > 0 && n <= 255 && !ntfs_forbidden_names(v->ntfs, wide, n, TRUE)) {
        *length = (u8)n;
        return wide;
    }
    *status = n < 0 && errno == ENOMEM ? STATUS_INSUFFICIENT_RESOURCES : STATUS_OBJECT_NAME_INVALID;
    free(wide);
    return NULL;
}

// What to say of a name that is not there: as FATX does, that it could not be if so.
static NTSTATUS not_there(const Volume *v, const char *name, NTSTATUS status)
{
    ntfschar *wide = NULL;
    if (errno != ENOENT) return problem(v);
    int n = ntfs_mbstoucs(name, &wide);
    if (n <= 0 || n > 255 || ntfs_forbidden_chars(wide, n, FALSE) || (name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2])))) status = STATUS_OBJECT_NAME_INVALID;
    free(wide);
    return status;
}

/* The number of the folder a path's last name is in, and that name. A path is
 * "\folder\file", and "" the root. */
static NTSTATUS find_folder(const Volume *v, const char *path, u64 *number, const char **last)
{
    static char name[FSD_NAME_MOST + 1];
    NTSTATUS status = STATUS_SUCCESS;
    *number = FILE_root;
    while (*path) {
        const char *end = ++path;
        while (*end && *end != '\\') end++;
        *last = path;
        if (!*end) return STATUS_SUCCESS;
        u32 length = (u32)(end - path);
        if (length > FSD_NAME_MOST) return STATUS_OBJECT_NAME_INVALID;
        memcpy(name, path, length);
        name[length] = 0;
        ntfs_inode *folder = open_folder(v, *number, &status);
        if (!folder) return status;
        u64 next = ntfs_inode_lookup_by_mbsname(folder, name);
        if (next == (u64)-1) status = not_there(v, name, STATUS_OBJECT_PATH_NOT_FOUND);
        ntfs_inode_close(folder);
        if (!NT_SUCCESS(status)) return status;
        *number = MREF(next);
        if (*number < FILE_first_user) return STATUS_OBJECT_PATH_NOT_FOUND;
        path = end;
    }
    *last = path;
    return STATUS_SUCCESS;
}

static NTSTATUS find(const Volume *v, const char *path, u64 *number)
{
    const char *last;
    NTSTATUS status = find_folder(v, path, number, &last);
    if (!NT_SUCCESS(status) || !*last) return status;
    ntfs_inode *folder = open_folder(v, *number, &status);
    if (!folder) return status;
    u64 found = ntfs_inode_lookup_by_mbsname(folder, last);
    if (found == (u64)-1) status = not_there(v, last, STATUS_OBJECT_NAME_NOT_FOUND);
    ntfs_inode_close(folder);
    *number = MREF(found);
    if (NT_SUCCESS(status) && *number < FILE_first_user) status = STATUS_OBJECT_NAME_NOT_FOUND;  // $MFT and the like
    return status;
}

// Something for a moment: the one a program has open, or one of its own.
static ntfs_inode *borrow(const Volume *v, u64 number)
{
    File *f = file_with(v, number);
    return f ? f->inode : ntfs_inode_open(v->ntfs, number);
}
static NTSTATUS give_back(const Volume *v, ntfs_inode *inode)
{
    return (file_with(v, inode->mft_no) ? ntfs_inode_sync(inode) : ntfs_inode_close(inode)) ? problem(v) : STATUS_SUCCESS;
}

// --- volumes --------------------------------------------------------------------

static NTSTATUS mount(FSD_DISK *disk, FSD_VOLUME *volume)
{
    static const char magic[8] = "NTFS    ";
    Byte *sector = ExAllocatePool(FSD_SECTOR);
    if (!sector) return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS status = !disk->read(disk, sector, 0, 1) ? disk->trouble : memcmp(sector + 3, magic, 8) ? STATUS_UNRECOGNIZED_VOLUME : STATUS_SUCCESS;
    if (NT_SUCCESS(status)) memcpy(&volume->serial, sector + 72, 4);
    ExFreePool(sector);
    if (!NT_SUCCESS(status)) return status;

    Volume *v = fsd_allocate(sizeof *v);
    struct ntfs_device *device = v ? disk_device(disk) : NULL;
    if (!device) {
        if (v) ExFreePool(v);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    v->disk = disk;
    v->ntfs = ntfs_device_mount(device, NTFS_MNT_MAY_RDONLY);
    if (!v->ntfs) {
        status = problem(v);
        static u32 told;  // the kernel tries again at every file that is asked for
        if (told++ < 4) note("not mounted, error %d", (ULONG)errno);
        ntfs_device_free(device);
        ExFreePool(v);
        return status == STATUS_INSUFFICIENT_RESOURCES ? status : STATUS_UNRECOGNIZED_VOLUME;
    }
    ntfs_create_lru_caches(v->ntfs);
    if (!v->ntfs->lookup_cache) {  // without it every name looked up would lose memory
        ntfs_umount(v->ntfs, TRUE);
        ExFreePool(v);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    NVolClearCaseSensitive(v->ntfs);
    if (read_only(v)) note("only reading: Windows has not closed this drive properly. Eject it there, or shut Windows down with Shift held");
    volume->own = v;
    volume->root = "";
    volume->kind = "NTFS";
    volume->clusters = (u64)v->ntfs->nr_clusters;
    volume->cluster_sectors = v->ntfs->cluster_size / FSD_SECTOR;
    return STATUS_SUCCESS;
}

static void unmount(void *own)
{
    Volume *v = own;
    ntfs_umount(v->ntfs, TRUE);
    reserve_open(false);
    reserve_free();
    ExFreePool(v);
}

// Counted when it is first asked for: all of the volume's bitmap is read, 2 MB for 64 GB.
static NTSTATUS space(void *own, u64 *clusters)
{
    Volume *v = own;
    if (!v->counted && ntfs_volume_get_free_space(v->ntfs)) return problem(v);
    v->counted = true;
    *clusters = v->ntfs->free_clusters > 0 ? (u64)v->ntfs->free_clusters : 0;
    return STATUS_SUCCESS;
}

// --- names, times, attributes ---------------------------------------------------

static NTSTATUS look(void *own, const char *path, FSD_INFO *out)
{
    Volume *v = own;
    u64 number;
    NTSTATUS status = find(v, path, &number);
    if (!NT_SUCCESS(status)) return status;
    ntfs_inode *inode = borrow(v, number);
    if (!inode) return problem(v);
    File *f = file_with(v, number);
    bool folder = is_folder(inode);
    *out = (FSD_INFO){ .attributes = (inode->flags & SETTABLE) | (folder ? FILE_ATTRIBUTE_DIRECTORY : 0) };
    out->size = folder ? 0 : (u64)(f ? f->data->data_size : inode->data_size);
    out->created.QuadPart = (LONGLONG)inode->creation_time;
    out->written.QuadPart = (LONGLONG)inode->last_data_change_time;
    if (!f) ntfs_inode_close(inode);
    return STATUS_SUCCESS;
}

static NTSTATUS place(void *own, const char *path, FSD_PLACE *out)
{
    out->entry = 0;
    return find(own, path, &out->place);
}

static NTSTATUS change(void *own, const char *path, const FSD_INFO *to)
{
    Volume *v = own;
    u64 number;
    NTSTATUS status = may_write(v);
    if (NT_SUCCESS(status)) status = find(v, path, &number);
    if (!NT_SUCCESS(status)) return status;
    ntfs_inode *inode = borrow(v, number);
    if (!inode) return problem(v);
    if (to->attributes) inode->flags = (inode->flags & ~SETTABLE) | (to->attributes & SETTABLE);
    if (to->created.QuadPart && to->created.QuadPart != -1) inode->creation_time = (ntfs_time)to->created.QuadPart;
    if (to->written.QuadPart && to->written.QuadPart != -1) inode->last_data_change_time = (ntfs_time)to->written.QuadPart;
    NInoFileNameSetDirty(inode);
    ntfs_inode_mark_dirty(inode);
    return give_back(v, inode);
}

// Closes a folder in which something was made or removed.
static NTSTATUS close_changed(const Volume *v, ntfs_inode *folder, NTSTATUS status)
{
    if (NT_SUCCESS(status)) ntfs_inode_update_times(folder, NTFS_UPDATE_MCTIME);
    if (ntfs_inode_close(folder) && NT_SUCCESS(status)) status = problem(v);
    return status;
}

static NTSTATUS make(Volume *v, const char *path, mode_t type)
{
    u64 parent;
    const char *last;
    u8 length;
    NTSTATUS status = may_write(v);
    if (NT_SUCCESS(status)) status = find_folder(v, path, &parent, &last);
    if (!NT_SUCCESS(status)) return status;
    ntfschar *name = name_of(v, last, &length, &status);
    ntfs_inode *folder = name ? open_folder(v, parent, &status) : NULL;
    if (folder) {
        if (ntfs_inode_lookup_by_mbsname(folder, last) != (u64)-1) {  // ntfs_create() would not notice in time
            status = STATUS_OBJECT_NAME_COLLISION;
        } else {
            ntfs_inode *made = ntfs_create(folder, 0, name, length, type);
            if (made) {
                ntfs_inode_update_mbsname(folder, last, made->mft_no);
                if (ntfs_inode_close_in_dir(made, folder)) status = problem(v);
            } else {
                status = problem(v);
            }
        }
        status = close_changed(v, folder, status);
    }
    free(name);
    return status;
}

static NTSTATUS make_folder(void *own, const char *path) { return make(own, path, S_IFDIR); }

// One name of a file, and the file if that was its last.
static NTSTATUS remove_name(Volume *v, const char *path)
{
    u64 parent, number;
    const char *last;
    u8 length;
    NTSTATUS status = find(v, path, &number);
    if (NT_SUCCESS(status)) status = find_folder(v, path, &parent, &last);
    if (!NT_SUCCESS(status)) return status;
    if (file_with(v, number)) return STATUS_ACCESS_DENIED;
    ntfschar *name = NULL;
    int n = ntfs_mbstoucs(last, &name);
    if (n <= 0) return STATUS_OBJECT_NAME_INVALID;
    length = (u8)n;
    ntfs_inode *folder = open_folder(v, parent, &status);
    ntfs_inode *inode = folder ? ntfs_inode_open(v->ntfs, number) : NULL;
    if (!folder) {
        // *status is set
    } else if (!inode || inode->flags & FILE_ATTR_REPARSE_POINT) {
        status = inode ? STATUS_ACCESS_DENIED : problem(v);
        if (inode) ntfs_inode_close(inode);
        ntfs_inode_close(folder);
    } else if (ntfs_delete(v->ntfs, NULL, inode, folder, name, length)) {  // closes both
        status = problem(v);
    }
    free(name);
    return status;
}

static NTSTATUS delete(void *own, const char *path)
{
    Volume *v = own;
    FSD_INFO info;
    NTSTATUS status = may_write(v);
    if (NT_SUCCESS(status)) status = look(v, path, &info);
    if (NT_SUCCESS(status) && info.attributes & FILE_ATTRIBUTE_READONLY) return STATUS_ACCESS_DENIED;
    return NT_SUCCESS(status) ? remove_name(v, path) : status;
}

static NTSTATUS add_name(Volume *v, u64 number, u64 parent, const char *last)
{
    u8 length;
    NTSTATUS status = STATUS_SUCCESS;
    ntfschar *name = name_of(v, last, &length, &status);
    ntfs_inode *folder = name ? open_folder(v, parent, &status) : NULL, *inode = folder ? ntfs_inode_open(v->ntfs, number) : NULL;
    if (folder) {
        if (!inode || ntfs_link(inode, folder, name, length)) status = problem(v);
        else ntfs_inode_update_mbsname(folder, last, number);
        // First the folder: closing the file looks for its name there
        status = close_changed(v, folder, status);
        if (inode && ntfs_inode_close(inode) && NT_SUCCESS(status)) status = problem(v);
    }
    free(name);
    return status;
}

static u32 path_with(char *out, const char *path, const char *last, const char *name)  // `name` in place of `last`
{
    u32 n = (u32)(last - path);
    memcpy(out, path, n);
    while (*name) out[n++] = *name++;
    out[n] = 0;
    return n;
}

// As the library's own programs do it: the new name is added, then the old one removed.
static NTSTATUS move(void *own, const char *from, const char *to)
{
    static const char between[] = "~fsd-rename~";
    Volume *v = own;
    u64 number, there, from_folder, to_folder;
    const char *from_last, *to_last;
    NTSTATUS status = may_write(v);
    if (NT_SUCCESS(status)) status = find(v, from, &number);
    if (NT_SUCCESS(status)) status = find_folder(v, from, &from_folder, &from_last);
    if (NT_SUCCESS(status)) status = find_folder(v, to, &to_folder, &to_last);
    if (!NT_SUCCESS(status)) return status;
    if (file_with(v, number)) return STATUS_ACCESS_DENIED;
    status = find(v, to, &there);
    if (status != STATUS_OBJECT_NAME_NOT_FOUND) {
        if (!NT_SUCCESS(status)) return status;
        if (there != number || to_folder != from_folder) return STATUS_OBJECT_NAME_COLLISION;
        // Itself, in other case perhaps: the library sees one name in both, so by way of another
        char *path = malloc((u32)(from_last - from) + sizeof between);
        if (!path) return STATUS_INSUFFICIENT_RESOURCES;
        path_with(path, from, from_last, between);
        status = add_name(v, number, from_folder, between);
        if (NT_SUCCESS(status)) status = remove_name(v, from);
        if (NT_SUCCESS(status)) status = add_name(v, number, from_folder, to_last);
        if (NT_SUCCESS(status)) status = remove_name(v, path);
        free(path);
        return status;
    }
    status = add_name(v, number, to_folder, to_last);
    if (!NT_SUCCESS(status)) return status;
    status = remove_name(v, from);
    if (!NT_SUCCESS(status)) remove_name(v, to);
    return status;
}

// --- files ----------------------------------------------------------------------

static NTSTATUS open(void *own, const char *path, unsigned long how, void **out, FSD_PLACE *place)
{
    Volume *v = own;
    NTSTATUS status = how & FSD_NEW ? make(v, path, S_IFREG) : STATUS_SUCCESS;
    if (NT_SUCCESS(status)) status = find(v, path, &place->place);
    if (!NT_SUCCESS(status)) return status;
    place->entry = 0;
    File *f = file_with(v, place->place);
    if (!f) {
        f = fsd_allocate(sizeof *f);
        if (!f) return STATUS_INSUFFICIENT_RESOURCES;
        f->volume = v;
        f->number = place->place;
        f->inode = ntfs_inode_open(v->ntfs, f->number);
        if (f->inode && f->inode->flags & FILE_ATTR_REPARSE_POINT) errno = EOPNOTSUPP;  // a link, or a file whose data is elsewhere
        else if (f->inode) f->data = ntfs_attr_open(f->inode, AT_DATA, AT_UNNAMED, 0);
        if (!f->data) {
            status = problem(v);
            if (f->inode) ntfs_inode_close(f->inode);
            ExFreePool(f);
            return status;
        }
        f->next = v->files;
        v->files = f;
    }
    f->uses++;
    *out = f;
    return STATUS_SUCCESS;
}

static bool compressed(const File *f) { return f->data->data_flags & ATTR_COMPRESSION_MASK; }

static void close(void *own)
{
    File *f = own;
    if (--f->uses) return;
    ntfs_attr_close(f->data);
    if (ntfs_inode_close(f->inode)) note("a file was not closed properly, error %d", (ULONG)errno);
    File **at = &f->volume->files;
    while (*at != f) at = &(*at)->next;
    *at = f->next;
    ExFreePool(f);
}

static u64 size(void *file) { return (u64)((File *)file)->data->data_size; }

static NTSTATUS sync(void *own)
{
    File *f = own;
    return ntfs_inode_sync(f->inode) ? problem(f->volume) : STATUS_SUCCESS;
}

/* The disk reads into the caller's buffer; where the library itself writes there
 * (a small file, a hole, compressed data), it gets one of its own: the
 * caller's may be a read-only page (fsd_copy_to_reader). */
static NTSTATUS read(void *own, u64 offset, void *buffer, unsigned long length, unsigned long *moved)
{
    File *f = own;
    bool direct = NAttrNonResident(f->data) && !compressed(f) && !(f->data->data_flags & ATTR_IS_SPARSE) &&
                  offset + length <= (u64)f->data->initialized_size;
    u32 most = direct || length > THROUGH ? THROUGH : (u32)length;
    Byte *own_buffer = direct ? NULL : malloc(most);
    *moved = 0;
    if (!direct && !own_buffer) return STATUS_INSUFFICIENT_RESOURCES;
    s64 n = 0;
    while (*moved < length) {
        u32 want = length - *moved;
        if (!direct && want > most) want = most;
        n = ntfs_attr_pread(f->data, (s64)(offset + *moved), want, direct ? (Byte *)buffer + *moved : own_buffer);
        if (n <= 0) break;
        if (!direct) fsd_copy_to_reader((Byte *)buffer + *moved, own_buffer, (u32)n);
        *moved += (u32)n;
    }
    NTSTATUS status = n < 0 ? problem(f->volume) : STATUS_SUCCESS;
    free(own_buffer);
    return status;
}

/* Compressed files are only read. ntfs-3g fails in about every second longer
 * run of changes inside one, its own driver too (2026.12.17). A file that is
 * made empty first, as whoever replaces one does, is a plain one from then on. */
static bool refused(File *f)
{
    if (compressed(f) && !f->told) note("a compressed file is not changed, only read or replaced");
    if (compressed(f)) return f->told = true;
    f->inode->flags &= ~FILE_ATTR_COMPRESSED;  // a mark an empty file may still have
    return false;
}

static void written(File *f)
{
    f->inode->flags |= FILE_ATTR_ARCHIVE;
    ntfs_inode_update_times(f->inode, NTFS_UPDATE_MCTIME);
}

// Whether a file can become that much longer, as far as is known: counting takes a while on a big drive.
static bool too_much(const Volume *v, u64 more)
{
    return more >> v->ntfs->cluster_size_bits > (u64)(v->counted ? v->ntfs->free_clusters : v->ntfs->nr_clusters);
}

static NTSTATUS write(void *own, u64 offset, const void *buffer, unsigned long length)
{
    File *f = own;
    NTSTATUS status = may_write(f->volume);
    if (!NT_SUCCESS(status)) return status;
    if (refused(f)) return STATUS_ACCESS_DENIED;
    s64 old = f->data->data_size, filled = f->data->initialized_size;
    if (old > filled && (s64)offset > filled + FAR) {
        /* Far behind what is written of a file whose size was set first: all up
         * to there would be filled with zeros now, minutes on a stick. A hole
         * instead of the rest does the same at once. */
        if (ntfs_attr_truncate(f->data, filled) || ntfs_attr_truncate(f->data, old)) return problem(f->volume);
    }
    if ((s64)offset > old + FAR) {  // the gap becomes a hole, but as if it took its room
        u64 left;
        status = space(f->volume, &left);
        if (NT_SUCCESS(status) && too_much(f->volume, offset + length - (u64)old)) status = STATUS_DISK_FULL;
        if (!NT_SUCCESS(status)) return status;
    }
    // To fill up the last cluster the library copies all of a write: so that one goes by itself
    unsigned tail = (unsigned)(offset + length) & (f->volume->ntfs->cluster_size - 1), before = tail < length ? length - tail : length;
    errno = 0;
    s64 n = ntfs_attr_pwrite(f->data, (s64)offset, before, buffer);
    if (n == (s64)before && before < length) n += ntfs_attr_pwrite(f->data, (s64)offset + n, tail, (const Byte *)buffer + n);
    written(f);
    status = n == (s64)length ? STATUS_SUCCESS : errno && errno != ENOSPC ? problem(f->volume) : STATUS_DISK_FULL;
    if (!NT_SUCCESS(status) && f->data->data_size > old) ntfs_attr_truncate(f->data, old);
    may_wait(f);
    return status;
}

static NTSTATUS resize(void *own, u64 to)
{
    File *f = own;
    Volume *v = f->volume;
    s64 old = f->data->data_size;
    NTSTATUS status = may_write(v);
    if (!NT_SUCCESS(status)) return status;
    if ((s64)to == old) return STATUS_SUCCESS;
    if (to && refused(f)) return STATUS_ACCESS_DENIED;
    if ((s64)to > old && too_much(v, to - (u64)old)) return STATUS_DISK_FULL;
    // The room is taken now, not by the writes to come: whoever sets a size wants to know
    bool plain = !compressed(f), bad = (s64)to > old ? ntfs_attr_truncate_solid(f->data, (s64)to) : ntfs_attr_truncate(f->data, (s64)to);
    status = bad ? problem(v) : STATUS_SUCCESS;
    written(f);
    if (bad && f->data->data_size > old) ntfs_attr_truncate(f->data, old);
    may_wait(f);
    if (bad || plain) return status;
    // Empty now: opened again, it is what the file is marked as
    f->inode->flags &= ~FILE_ATTR_COMPRESSED;
    ntfs_attr *data = ntfs_attr_open(f->inode, AT_DATA, AT_UNNAMED, 0);
    if (!data) return problem(v);
    ntfs_attr_close(f->data);
    f->data = data;
    return STATUS_SUCCESS;
}

// --- folders --------------------------------------------------------------------

/* A folder is a tree sorted by name. It is read a piece at a time, and each
 * piece begins with the first name behind the last one seen: a program may
 * remove and add files while it lists, which moves the others about. */
typedef struct List {
    Volume *volume;
    u64 folder;
    u32 used, next;
    bool end;
    u8 last_length;
    ntfschar last[255];
    Byte entries[4096] __attribute__((aligned(8)));  // Entry after Entry
} List;

typedef struct Entry {
    u64 number, size, created, written;
    u32 attributes, length;
    ntfschar name[];
} Entry;

static u32 entry_bytes(u32 length) { return (sizeof(Entry) + length * 2 + 7) & ~7u; }

static void add_entry(List *l, const INDEX_ENTRY *from)
{
    const FILE_NAME_ATTR *name = &from->key.file_name;
    l->last_length = name->file_name_length;
    memcpy(l->last, name->file_name, l->last_length * 2u);
    u64 number = MREF(le64_to_cpu(from->indexed_file));
    if (number < FILE_first_user || name->file_name_type == FILE_NAME_DOS) return;  // $MFT and the like; a second, short name
    Entry *e = (Entry *)(l->entries + l->used);
    bool folder = name->file_attributes & FILE_ATTR_I30_INDEX_PRESENT;
    *e = (Entry){ .number = number, .size = folder ? 0 : (u64)name->data_size, .created = (u64)name->creation_time, .written = (u64)name->last_data_change_time,
                  .attributes = (name->file_attributes & SETTABLE) | (folder ? FILE_ATTRIBUTE_DIRECTORY : 0), .length = l->last_length };
    memcpy(e->name, l->last, l->last_length * 2u);
    l->used += entry_bytes(l->last_length);
}

static NTSTATUS read_piece(List *l)
{
    static Byte room[sizeof(FILE_NAME_ATTR) + 512] __attribute__((aligned(8)));
    FILE_NAME_ATTR *key = (FILE_NAME_ATTR *)room;
    Volume *v = l->volume;
    NTSTATUS status = STATUS_SUCCESS;
    ntfs_inode *folder = open_folder(v, l->folder, &status);
    if (!folder) return status;
    ntfs_index_context *index = ntfs_index_ctx_get(folder, NTFS_INDEX_I30, 4);
    if (!index) status = problem(v);
    else {
        // The last name and a zero more: nothing has that name, and it sorts right behind the last
        memcpy(key->file_name, l->last, l->last_length * 2u);
        key->file_name[l->last_length] = 0;
        key->file_name_length = l->last_length < 255 ? l->last_length + (l->last_length != 0) : 255;
        const INDEX_ENTRY *e = NULL;
        bool found = !ntfs_index_lookup(key, sizeof room, index);
        if (!found && errno != ENOENT) {
            status = problem(v);
        } else {
            e = index->entry;
            errno = 0;
            if (found || e->ie_flags & INDEX_ENTRY_END) e = ntfs_index_next(index->entry, index);
            while (e && l->used + entry_bytes(e->key.file_name.file_name_length) <= sizeof l->entries) {
                add_entry(l, e);
                // From the top of the tree down again: the next piece's business (the library would not notice being out of memory)
                if (index->is_in_root && index->pindex == 0 && ((const INDEX_ENTRY *)((const Byte *)e + le16_to_cpu(e->length)))->ie_flags & INDEX_ENTRY_NODE) break;
                e = ntfs_index_next(index->entry = (INDEX_ENTRY *)e, index);
            }
            if (!e) {
                l->end = true;
                if (errno == EIO) status = problem(v);
            }
        }
        ntfs_index_ctx_put(index);
    }
    ntfs_inode_close(folder);
    return status;
}

static NTSTATUS list_open(void *own, const char *path, void **list)
{
    List *l = malloc(sizeof *l);
    if (!l) return STATUS_INSUFFICIENT_RESOURCES;
    memset(l, 0, offsetof(List, last));
    l->volume = own;
    NTSTATUS status = find(own, path, &l->folder);
    if (NT_SUCCESS(status)) *list = l;
    else free(l);
    return status;
}

static NTSTATUS list_next(void *own, FSD_INFO *info)
{
    static char text[FSD_NAME_MOST + 1];
    List *l = own;
    while (l->next == l->used) {
        if (l->end) return STATUS_NO_MORE_FILES;
        l->used = l->next = 0;
        NTSTATUS status = read_piece(l);
        if (!NT_SUCCESS(status)) return status;
    }
    const Entry *e = (const Entry *)(l->entries + l->next);
    l->next += entry_bytes(e->length);
    char *out = text;
    if (ntfs_ucstombs(e->name, (int)e->length, &out, sizeof text) < 0) return problem(l->volume);
    const File *f = file_with(l->volume, e->number);  // what the folder says of an open file may be old
    *info = (FSD_INFO){ .attributes = e->attributes, .size = f ? (u64)f->data->data_size : e->size, .name = text };
    info->created.QuadPart = (LONGLONG)e->created;
    info->written.QuadPart = (LONGLONG)e->written;
    return STATUS_SUCCESS;
}

static NTSTATUS list_restart(void *own)
{
    List *l = own;
    l->last_length = 0;
    l->used = l->next = 0;
    l->end = false;
    return STATUS_SUCCESS;
}

static void list_close(void *list) { free(list); }

static const FSD_SYSTEM system_ntfs = {
    FSD_VERSION, mount, unmount, space, look, place, change, make_folder, delete, move,
    open, close, size, read, write, resize, sync, list_open, list_next, list_restart, list_close, rest,
};

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *plugin)
{
    if (plugin->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    note_open(plugin, false);
    return fsd_offer(&system_ntfs);
}
