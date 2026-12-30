// fatfsd: see fatfsd.h. The requests a volume gets, carried out with FatFs.
// Only the worker is here, one request after the other: static buffers do.
#include "fatfsd.h"

#define OPEN_TARGET_FOLDER 4  // stack flag: for a rename, the folder of the name is meant
#define RESTART_SCAN 1
#define FILE_IS_SYNCHRONOUS 1  // FILE_OBJECT.Flags
#define FILE_IS_CLEANED_UP 0x10

enum { DISPOSITION_SUPERSEDE, DISPOSITION_OPEN, DISPOSITION_CREATE, DISPOSITION_OPEN_IF, DISPOSITION_OVERWRITE, DISPOSITION_OVERWRITE_IF };
enum { DID_OPEN = 1, DID_CREATE, DID_OVERWRITE, DOES_EXIST, DOES_NOT_EXIST };  // IO_STATUS_BLOCK.Information

#define SETTABLE (AM_RDO | AM_HID | AM_SYS | AM_ARC)
#define FAR_AWAY (2u << 20)      // seeking further than this is worth a map
#define MAP_FIRST 130u           // entries: 64 pieces
#define MAP_MOST 4096u

static FILINFO info;  // 0.8 KB

static NTSTATUS status_of(const Volume *v, FRESULT r)
{
    switch (r) {
    case FR_OK: return STATUS_SUCCESS;
    case FR_DISK_ERR: return v->trouble;
    case FR_NO_FILE: return STATUS_OBJECT_NAME_NOT_FOUND;
    case FR_NO_PATH: return STATUS_OBJECT_PATH_NOT_FOUND;
    case FR_INVALID_NAME: return STATUS_OBJECT_NAME_INVALID;
    case FR_DENIED: return STATUS_ACCESS_DENIED;
    case FR_EXIST: return STATUS_OBJECT_NAME_COLLISION;
    case FR_NOT_ENOUGH_CORE: return STATUS_INSUFFICIENT_RESOURCES;
    default: return STATUS_FILE_CORRUPT_ERROR;
    }
}

static bool is_root(const char *path) { return !path[2]; }

// f_stat, which has nothing to say about the root.
static FRESULT look(const char *path)
{
    if (!is_root(path)) return f_stat(path, &info);
    info = (FILINFO){ .fattrib = AM_DIR };
    return FR_OK;
}

// --- open files and folders -----------------------------------------------------

static void find_place(Node *node)
{
    const FIL *f = &node->file;
    bool exfat = f->obj.fs->fs_type == FS_EXFAT;
    node->place = exfat ? f->obj.c_scl : f->dir_sect;
    node->entry = exfat ? f->obj.c_ofs : (u32)(f->dir_ptr - f->obj.fs->win);
}

static void drop_map(Node *node)
{
    node->file.cltbl = NULL;
    if (node->map) ExFreePool(node->map);
    node->map = NULL;
}

static void close_file(Node *node)
{
    if (!node->open) return;
    drop_map(node);
    f_close(&node->file);
    node->open = false;
}

static FRESULT open_file(Node *node, BYTE mode)
{
    FRESULT r = f_open(&node->file, node->path, mode);
    node->open = r == FR_OK;
    if (node->open) find_place(node);
    return r;
}

// Nobody has a handle any more: other openers get a new node.
static void forget(Volume *v, Node *node)
{
    close_file(node);
    for (Node **n = &v->nodes; *n; n = &(*n)->next)
        if (*n == node) {
            *n = node->next;
            break;
        }
    if (node->objects) return;
    ExFreePool(node->path);
    ExFreePool(node);
}

/* The node of a file or folder that exists (or is to be made: FA_CREATE_NEW).
 * Takes path over. */
static Node *node_of(Volume *v, char *path, bool folder, BYTE mode, FRESULT *r)
{
    Node *node = allocate(sizeof *node);
    if (!node) {
        ExFreePool(path);
        *r = FR_NOT_ENOUGH_CORE;
        return NULL;
    }
    node->path = path;
    if (folder) {
        DIR dir;
        node->kind = A_FOLDER;
        *r = f_opendir(&dir, path);
        node->place = dir.obj.sclust;
    } else {
        node->writable = mode & FA_WRITE;
        *r = open_file(node, mode);
    }
    Node *same = NULL;
    for (Node *n = v->nodes; *r == FR_OK && n && !same; n = n->next)
        if (n->kind == node->kind && n->place == node->place && n->entry == node->entry) same = n;
    if (*r != FR_OK || same) {
        forget(v, node);
        return same;
    }
    node->next = v->nodes;
    return v->nodes = node;
}

static NTSTATUS take_share(Node *node, const Stack *s)
{
    if (node->handles) return IoCheckShareAccess(s->create.access, s->create.share, s->file, &node->share, TRUE);
    IoSetShareAccess(s->create.access, s->create.share, s->file, &node->share);
    return STATUS_SUCCESS;
}

static NTSTATUS attach(Node *node, const Stack *s)
{
    s->file->FsContext = node;
    s->file->FsContext2 = NULL;
    node->objects++;
    node->handles++;
    return STATUS_SUCCESS;
}

static NTSTATUS set_attributes(Volume *v, const char *path, u32 attributes)
{
    return status_of(v, f_chmod(path, attributes & SETTABLE, SETTABLE));
}

static NTSTATUS open_volume(Volume *v, const Stack *s, u32 options, u32 disposition, u32 *information)
{
    if (disposition != DISPOSITION_OPEN && disposition != DISPOSITION_OPEN_IF) return STATUS_ACCESS_DENIED;
    if (options & FILE_DIRECTORY_FILE) return STATUS_NOT_A_DIRECTORY;
    if (options & FILE_DELETE_ON_CLOSE) return STATUS_CANNOT_DELETE;
    if (s->flags & OPEN_TARGET_FOLDER) return STATUS_INVALID_PARAMETER;
    NTSTATUS status = take_share(&v->whole, s);
    if (!NT_SUCCESS(status)) return status;
    *information = DID_OPEN;
    return attach(&v->whole, s);
}

static NTSTATUS create(Volume *v, const Stack *s, u32 *information)
{
    const OBJECT_STRING *name = s->create.name;
    u32 options = s->create.options & 0xFFFFFF, disposition = s->create.options >> 24;
    const Node *base = related_to(s->file) ? related_to(s->file)->FsContext : NULL;
    bool slash = name->Length && name->Buffer[name->Length - 1] == '\\', parent = s->flags & OPEN_TARGET_FOLDER;

    if (options & FILE_OPEN_BY_FILE_ID) return STATUS_NOT_IMPLEMENTED;
    if (!base && !name->Length) return open_volume(v, s, options, disposition, information);
    if (base && base->kind != A_FOLDER) return STATUS_INVALID_PARAMETER;
    if (base && base->remove) return STATUS_DELETE_PENDING;
    if (name->Length && (name->Buffer[0] == '\\') == (base != NULL)) return STATUS_OBJECT_NAME_INVALID;
    NTSTATUS status;
    char *path = path_make(base ? base->path : v->root, name->Buffer, name->Length, &status);
    if (!path) return status;

    FRESULT r = look(path);
    if (parent) {
        if (is_root(path)) r = FR_INVALID_NAME;
        if (r == FR_OK || r == FR_NO_FILE) {
            *information = r == FR_OK ? DOES_EXIST : DOES_NOT_EXIST;
            u32 end = length_of(path);
            while (path[--end] != '\\') {}
            path[end] = 0;
            info.fattrib = AM_DIR;
            r = FR_OK;
        }
    }
    if (r != FR_OK && r != FR_NO_FILE) {
        ExFreePool(path);
        return status_of(v, r);
    }

    if (r == FR_NO_FILE) {
        status = disposition == DISPOSITION_OPEN || disposition == DISPOSITION_OVERWRITE ? STATUS_OBJECT_NAME_NOT_FOUND
                 : slash && !(options & FILE_DIRECTORY_FILE)                             ? STATUS_OBJECT_NAME_INVALID
                                                                                         : STATUS_SUCCESS;
        bool folder = options & FILE_DIRECTORY_FILE;
        if (NT_SUCCESS(status) && folder) status = status_of(v, f_mkdir(path));
        if (!NT_SUCCESS(status)) {
            ExFreePool(path);
            return status;
        }
        Node *node = node_of(v, path, folder, FA_CREATE_NEW | FA_READ | FA_WRITE, &r);
        if (!node) return r == FR_DENIED ? STATUS_DISK_FULL : status_of(v, r);  // no room for the name
        if (s->create.attributes & (SETTABLE & ~AM_ARC)) set_attributes(v, node->path, s->create.attributes | (folder ? 0 : AM_ARC));
        take_share(node, s);
        if (options & FILE_DELETE_ON_CLOSE && !folder) node->remove = true;
        *information = DID_CREATE;
        return attach(node, s);
    }

    bool folder = info.fattrib & AM_DIR, locked = info.fattrib & AM_RDO;
    bool only_open = disposition == DISPOSITION_OPEN || disposition == DISPOSITION_OPEN_IF;
    status = parent                                                     ? STATUS_SUCCESS
             : disposition == DISPOSITION_CREATE || (folder && !only_open) ? STATUS_OBJECT_NAME_COLLISION
             : folder && options & FILE_NON_DIRECTORY_FILE              ? STATUS_FILE_IS_A_DIRECTORY
             : !folder && (slash || options & FILE_DIRECTORY_FILE)      ? STATUS_NOT_A_DIRECTORY
             : locked && options & FILE_DELETE_ON_CLOSE                 ? STATUS_CANNOT_DELETE
             : locked && !folder && (!only_open || s->create.access & (FILE_WRITE_DATA | FILE_APPEND_DATA)) ? STATUS_ACCESS_DENIED
                                                                        : STATUS_SUCCESS;
    if (!NT_SUCCESS(status)) {
        ExFreePool(path);
        return status;
    }
    Node *node = node_of(v, path, folder, locked ? FA_READ : FA_READ | FA_WRITE, &r);
    if (!node) return status_of(v, r);
    status = take_share(node, s);
    if (NT_SUCCESS(status) && !folder && !only_open) {
        drop_map(node);
        r = f_lseek(&node->file, 0);
        if (r == FR_OK) r = f_truncate(&node->file);
        status = status_of(v, r);
        if (NT_SUCCESS(status)) status = set_attributes(v, node->path, s->create.attributes | AM_ARC);
        if (!NT_SUCCESS(status)) IoRemoveShareAccess(s->file, &node->share);
    }
    if (!NT_SUCCESS(status)) {
        if (!node->handles) forget(v, node);
        return status;
    }
    if (options & FILE_DELETE_ON_CLOSE && !folder) node->remove = true;
    if (!parent) *information = only_open ? DID_OPEN : DID_OVERWRITE;
    return attach(node, s);
}

static NTSTATUS cleanup(Volume *v, const Stack *s)
{
    Node *node = s->file->FsContext;
    IoRemoveShareAccess(s->file, &node->share);
    s->file->Flags |= FILE_IS_CLEANED_UP;
    if (--node->handles || node->kind == THE_VOLUME) return STATUS_SUCCESS;
    bool remove = node->remove && v->target;
    close_file(node);
    if (remove) {
        FRESULT r = f_unlink(node->path);
        if (r != FR_OK) note("a file was not deleted (%u)", (ULONG)r);
    }
    forget(v, node);
    return STATUS_SUCCESS;
}

static NTSTATUS close(const Stack *s)
{
    Node *node = s->file->FsContext;
    if (s->file->FsContext2) ExFreePool(s->file->FsContext2);
    s->file->FsContext = s->file->FsContext2 = NULL;
    if (--node->objects || node->kind == THE_VOLUME) return STATUS_SUCCESS;
    ExFreePool(node->path);
    ExFreePool(node);
    return STATUS_SUCCESS;
}

// --- reading and writing --------------------------------------------------------

/* FatFs follows a file's chain of clusters in the file table to get to a place,
 * from the beginning if that lies behind it: slow in a big file on FAT32. With
 * a map (a list of the file's pieces) it is at once. */
static void make_map(Node *node)
{
    node->no_map = true;  // unless it works out
    for (u32 entries = MAP_FIRST; entries <= MAP_MOST;) {
        DWORD *map = ExAllocatePool(entries * sizeof *map);
        if (!map) return;
        map[0] = entries;
        node->file.cltbl = map;
        FRESULT r = f_lseek(&node->file, CREATE_LINKMAP);
        if (r == FR_OK) {
            node->map = map;
            node->no_map = false;
            return;
        }
        node->file.cltbl = NULL;
        entries = map[0] > entries ? map[0] : MAP_MOST + 1;  // what it needs
        ExFreePool(map);
        if (r != FR_NOT_ENOUGH_CORE) return;
    }
}

static FRESULT seek(Node *node, u64 offset)
{
    u64 at = f_tell(&node->file);
    if (at == offset) return FR_OK;
    if (!node->map && !node->no_map && (offset > at ? offset - at : offset) > FAR_AWAY) make_map(node);
    return f_lseek(&node->file, offset);
}

static void will_grow(Node *node)
{
    drop_map(node);
    node->no_map = true;
}

// To a place the file may have to grow to; if there is no room for that, it stays as it was.
static NTSTATUS reach(Volume *v, Node *node, u64 offset)
{
    FIL *f = &node->file;
    u64 old = f_size(f);
    if (offset > old) {  // FatFs would take all there is before it finds out, which takes a stick minutes
        const FATFS *fs = f->obj.fs;
        u64 more = (offset - old) / ((u32)fs->csize * SECTOR);
        bool known = fs->free_clst <= fs->n_fatent - 2;
        if (more > (known ? fs->free_clst : fs->n_fatent) || (fs->fs_type != FS_EXFAT && offset >> 32)) return STATUS_DISK_FULL;
    }
    FRESULT r = seek(node, offset);
    if (r != FR_OK || f_tell(f) == offset) return status_of(v, r);
    if (f_lseek(f, old) == FR_OK) f_truncate(f);
    return STATUS_DISK_FULL;
}

// The volume opened by its name: sectors, past the file system (programs that format).
static NTSTATUS transfer_raw(Volume *v, u8 *buffer, u32 length, u64 offset, bool write, u32 *done)
{
    if ((length | (u32)offset) & (SECTOR - 1)) return STATUS_INVALID_PARAMETER;
    u64 sector = offset / SECTOR;
    if (sector >= v->sectors) return STATUS_END_OF_FILE;
    u32 count = length / SECTOR;
    if (count > v->sectors - sector) count = (u32)(v->sectors - sector);
    if (write) disk_forget(v);
    if (!disk_transfer(v, buffer, sector, count, write)) return v->trouble;
    *done = count * SECTOR;
    return STATUS_SUCCESS;
}

static NTSTATUS transfer(Volume *v, PIRP irp, const Stack *s, u32 *done)
{
    Node *node = s->file->FsContext;
    bool write = s->major == MAJOR_WRITE;
    u32 length = s->transfer.length;
    u64 offset = (u64)s->transfer.offset[1] << 32 | s->transfer.offset[0];
    u8 *buffer = (u8 *)irp->UserBuffer + s->transfer.buffer_offset;
    if (node->kind == A_FOLDER) return STATUS_INVALID_DEVICE_REQUEST;
    if (!length) return STATUS_SUCCESS;
    if (node->kind == THE_VOLUME) return transfer_raw(v, buffer, length, offset, write, done);
    if (!node->open) return STATUS_FILE_CORRUPT_ERROR;

    u64 size = f_size(&node->file);
    UINT moved = 0;
    FRESULT r;
    if (!write) {
        if (offset >= size) return STATUS_END_OF_FILE;
        r = seek(node, offset);
        disk_gather(v);
        if (r == FR_OK) r = f_read(&node->file, buffer, length, &moved);
    } else {
        if (!node->writable) return STATUS_ACCESS_DENIED;
        if (offset == ~0ull) offset = size;  // "to the end"
        if (offset + length > size) will_grow(node);
        NTSTATUS status = reach(v, node, offset);
        if (!NT_SUCCESS(status)) return status;
        disk_gather(v);
        r = f_write(&node->file, buffer, length, &moved);
    }
    if (!disk_settle() && r == FR_OK) r = FR_DISK_ERR;
    if (r != FR_OK) return status_of(v, r);
    if (write && moved < length) {  // no room for all of it: as it was
        if (f_lseek(&node->file, size) == FR_OK) f_truncate(&node->file);
        return STATUS_DISK_FULL;
    }
    *done = moved;
    if (s->file->Flags & FILE_IS_SYNCHRONOUS) *position_of(s->file) = (long long)(offset + moved);
    return STATUS_SUCCESS;
}

static NTSTATUS flush(Volume *v, const Stack *s)
{
    Node *node = s->file->FsContext;
    if (node->kind == A_FILE && node->open) {
        FRESULT r = f_sync(&node->file);
        if (r != FR_OK) return status_of(v, r);
    }
    return IoSynchronousFsdRequest(MAJOR_FLUSH, v->target, NULL, 0, NULL);
}

static NTSTATUS control(Volume *v, PIRP irp, const Stack *s, u32 *returned)
{
    ULONG n = 0;
    NTSTATUS status = IoSynchronousDeviceIoControlRequest(s->control_code.code, v->target, s->control_code.in, s->control_code.in_length,
                                                          irp->UserBuffer, s->control_code.out_length, &n, FALSE);
    *returned = n;
    return status;
}

// --- what is known about files --------------------------------------------------

static LARGE_INTEGER time_of(WORD date, WORD time)
{
    LARGE_INTEGER t = { .QuadPart = 0 };
    TIME_FIELDS fields = { .Year = (SHORT)(1980 + (date >> 9)), .Month = date >> 5 & 15, .Day = date & 31,
                           .Hour = time >> 11, .Minute = time >> 5 & 63, .Second = (time & 31) * 2 };
    if (!date || !RtlTimeFieldsToTime(&fields, &t)) t.QuadPart = 0;
    return t;
}

static bool dos_time(LARGE_INTEGER t, WORD *date, WORD *time)
{
    TIME_FIELDS f;
    if (!t.QuadPart || t.QuadPart == -1) return false;  // to be left as it is
    RtlTimeToTimeFields(&t, &f);
    if (f.Year < 1980 || f.Year > 2107) return false;
    *date = (WORD)((f.Year - 1980) << 9 | f.Month << 5 | f.Day);
    *time = (WORD)(f.Hour << 11 | f.Minute << 5 | f.Second / 2);
    return true;
}

static u32 attributes_shown(void)
{
    u32 a = info.fattrib & (SETTABLE | AM_DIR);
    return a ? a : FILE_ATTRIBUTE_NORMAL;
}

static NTSTATUS query(Volume *v, const Stack *s, void *out, u32 *length)
{
    Node *node = s->file->FsContext;
    if (s->information.class == FilePositionInformation) {
        *(Position *)out = *position_of(s->file);
        *length = sizeof(FILE_POSITION_INFORMATION);
        return STATUS_SUCCESS;
    }
    if (node->kind == THE_VOLUME) return STATUS_INVALID_PARAMETER;
    if (s->information.class == FileInternalInformation) {
        *(u64 *)out = (u64)(u32)v << 32 | (u32)node;  // a number no other open file has
        *length = sizeof(u64);
        return STATUS_SUCCESS;
    }
    if (s->information.class != FileNetworkOpenInformation) return STATUS_INVALID_PARAMETER;
    FRESULT r = look(node->path);
    if (r != FR_OK) return status_of(v, r);
    FILE_NETWORK_OPEN_INFORMATION *all = out;
    *all = (FILE_NETWORK_OPEN_INFORMATION){ 0 };
    all->CreationTime = time_of(info.crdate, info.crtime);
    all->LastWriteTime = all->LastAccessTime = all->ChangeTime = time_of(info.fdate, info.ftime);
    if (node->kind == A_FILE) all->EndOfFile.QuadPart = all->AllocationSize.QuadPart = (LONGLONG)(node->open ? f_size(&node->file) : info.fsize);
    all->FileAttributes = attributes_shown();
    *length = 0x38;
    return STATUS_SUCCESS;
}

static NTSTATUS set_basic(Volume *v, Node *node, const FILE_BASIC_INFORMATION *to)
{
    if (is_root(node->path)) return STATUS_INVALID_PARAMETER;
    // What was written so far gets its time now, not at the end, over the one set here
    if (node->open) f_sync(&node->file);
    FRESULT r = look(node->path);
    if (r != FR_OK) return status_of(v, r);
    bool changed = dos_time(to->LastWriteTime, &info.fdate, &info.ftime);
    changed |= dos_time(to->CreationTime, &info.crdate, &info.crtime);
    if (changed) r = f_utime(node->path, &info);
    if (r != FR_OK || !to->FileAttributes) return status_of(v, r);
    return set_attributes(v, node->path, to->FileAttributes);
}

static NTSTATUS set_size(Volume *v, Node *node, u64 size)
{
    FIL *f = &node->file;
    u64 old = f_size(f);
    if (!node->writable) return STATUS_ACCESS_DENIED;
    if (size == old) return STATUS_SUCCESS;
    will_grow(node);  // or shrink: the map would be wrong too
    NTSTATUS status = reach(v, node, size);
    return NT_SUCCESS(status) && size < old ? status_of(v, f_truncate(f)) : status;
}

static NTSTATUS set_remove(Volume *v, const Stack *s, bool remove)
{
    Node *node = s->file->FsContext;
    if (remove) {
        if (is_root(node->path)) return STATUS_CANNOT_DELETE;
        FRESULT r = look(node->path);
        if (r != FR_OK) return status_of(v, r);
        if (info.fattrib & AM_RDO) return STATUS_CANNOT_DELETE;
        if (node->kind == A_FOLDER) {
            DIR dir;
            r = f_opendir(&dir, node->path);
            if (r == FR_OK) r = f_readdir(&dir, &info);
            if (r != FR_OK) return status_of(v, r);
            if (info.fname[0]) return STATUS_DIRECTORY_NOT_EMPTY;
        }
    }
    node->remove = remove;
    s->file->DeletePending = remove;
    return STATUS_SUCCESS;
}

static NTSTATUS rename(Volume *v, const Stack *s, const FILE_RENAME_INFORMATION *to)
{
    Node *node = s->file->FsContext;
    if (is_root(node->path)) return STATUS_ACCESS_DENIED;
    const char *name = to->FileName.Buffer;
    u32 length = to->FileName.Length, last;
    if (length && name[length - 1] == '\\') length--;
    if (!length) return STATUS_INVALID_PARAMETER;
    for (last = length; last && name[last - 1] != '\\';) last--;
    // The kernel has opened the folder the name leads to; without one the file stays in its own.
    u32 end = length_of(node->path);
    while (node->path[--end] != '\\') {}
    node->path[end] = 0;
    NTSTATUS status;
    char *path = path_make(s->information.folder ? ((Node *)s->information.folder->FsContext)->path : node->path, name + last, length - last, &status);
    node->path[end] = '\\';
    if (!path) return status;
    if (node->kind == A_FOLDER) {
        bool busy = path_inside(path, node->path);  // into itself
        for (const Node *n = v->nodes; n; n = n->next) busy |= path_inside(n->path, node->path);
        if (busy) {
            ExFreePool(path);
            return STATUS_ACCESS_DENIED;
        }
    }

    close_file(node);  // FatFs keeps the place of the old name
    FRESULT r = f_rename(node->path, path);
    status = status_of(v, r);
    if (r == FR_EXIST && to->ReplaceIfExists && look(path) == FR_OK && !(info.fattrib & (AM_DIR | AM_RDO))) {
        // A file somebody has open stays
        Node *there = NULL;
        char *copy = path_make(path, "", 0, &status);
        if (copy) there = node_of(v, copy, false, FA_READ, &r);
        if (there && there->handles) status = STATUS_ACCESS_DENIED;
        else if (there) {
            forget(v, there);
            r = f_unlink(path);
            if (r == FR_OK) r = f_rename(node->path, path);
            status = status_of(v, r);
        } else if (copy) {
            status = status_of(v, r);
        }
    }
    if (NT_SUCCESS(status)) {
        ExFreePool(node->path);
        node->path = path;
    } else {
        ExFreePool(path);
    }
    if (node->kind == A_FILE) open_file(node, node->writable ? FA_READ | FA_WRITE : FA_READ);
    return status;
}

static NTSTATUS set(Volume *v, const Stack *s, const void *in)
{
    Node *node = s->file->FsContext;
    u32 class = s->information.class;
    if (class == FilePositionInformation) {
        *position_of(s->file) = *(const Position *)in;
        return STATUS_SUCCESS;
    }
    if (node->kind == THE_VOLUME) return STATUS_INVALID_PARAMETER;
    if (class == FileBasicInformation) return set_basic(v, node, in);
    if (class == FileRenameInformation) return rename(v, s, in);
    if (class == FileDispositionInformation) return set_remove(v, s, ((const FILE_DISPOSITION_INFORMATION *)in)->DeleteFile);
    if (node->kind != A_FILE || !node->open) return STATUS_INVALID_PARAMETER;
    if (class == FileEndOfFileInformation) return set_size(v, node, (u64)((const LARGE_INTEGER *)in)->QuadPart);
    return class == FileAllocationInformation ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;  // room is found as it is needed
}

// --- folders --------------------------------------------------------------------

typedef struct Listing {
    DIR dir;
    u32 length;
    char pattern[];  // empty: everything
} Listing;

static NTSTATUS list(Volume *v, const Stack *s, void *out, u32 *length)
{
    static char name[FF_LFN_BUF + 1];
    Node *node = s->file->FsContext;
    Listing *l = s->file->FsContext2;
    bool first = !l;
    u32 header = s->listing.class == FileDirectoryInformation ? __builtin_offsetof(FILE_DIRECTORY_INFORMATION, FileName)
                 : s->listing.class == FileNamesInformation   ? __builtin_offsetof(FILE_NAMES_INFORMATION, FileName) : 0;
    if (node->kind != A_FOLDER) return STATUS_INVALID_PARAMETER;
    if (!header) return STATUS_INVALID_INFO_CLASS;
    if (s->listing.length < header) return STATUS_INFO_LENGTH_MISMATCH;
    if (node->remove) return STATUS_DELETE_PENDING;
    FRESULT r = FR_OK;
    if (first) {
        const OBJECT_STRING *pattern = s->listing.pattern;
        u32 n = pattern ? pattern->Length : 0;
        l = allocate(sizeof *l + n);
        if (!l) return STATUS_INSUFFICIENT_RESOURCES;
        l->length = n;
        for (u32 i = 0; i < n; i++) l->pattern[i] = pattern->Buffer[i];
        r = f_opendir(&l->dir, node->path);
        if (r != FR_OK) {
            ExFreePool(l);
            return status_of(v, r);
        }
        s->file->FsContext2 = l;
    } else if (s->flags & RESTART_SCAN) {
        r = f_readdir(&l->dir, NULL);
    }
    u32 n;
    do {
        if (r == FR_OK) r = f_readdir(&l->dir, &info);
        if (r != FR_OK) return status_of(v, r);
        if (!info.fname[0]) return first ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES;
        n = name_show(name, info.fname);
    } while (l->length && !name_matches(l->pattern, l->length, name, n));

    char *to = (char *)out + header;
    if (s->listing.class == FileDirectoryInformation) {
        FILE_DIRECTORY_INFORMATION *all = out;
        *all = (FILE_DIRECTORY_INFORMATION){ .FileNameLength = n, .FileAttributes = attributes_shown() };
        all->CreationTime = time_of(info.crdate, info.crtime);
        all->LastWriteTime = all->LastAccessTime = all->ChangeTime = time_of(info.fdate, info.ftime);
        if (!(info.fattrib & AM_DIR)) all->EndOfFile.QuadPart = all->AllocationSize.QuadPart = (LONGLONG)info.fsize;
    } else {
        *(FILE_NAMES_INFORMATION *)out = (FILE_NAMES_INFORMATION){ .FileNameLength = n };
    }
    u32 fits = s->listing.length - header < n ? s->listing.length - header : n;
    for (u32 i = 0; i < fits; i++) to[i] = name[i];
    *length = header + fits;
    return fits < n ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

// --- the volume -----------------------------------------------------------------

static const char *kind_name(const Volume *v)
{
    return v->fs.fs_type == FS_EXFAT ? "exFAT" : v->fs.fs_type == FS_FAT32 ? "FAT32" : "FAT";
}

static NTSTATUS query_volume(Volume *v, const Stack *s, void *out, u32 *length)
{
    if (s->information.class == FileFsSizeInformation) {
        FATFS *fs;
        DWORD left;
        FRESULT r = f_getfree(v->root, &left, &fs);
        if (r != FR_OK) return status_of(v, r);
        FILE_FS_SIZE_INFORMATION *size = out;
        size->TotalAllocationUnits.QuadPart = v->fs.n_fatent - 2;
        size->AvailableAllocationUnits.QuadPart = left;
        size->SectorsPerAllocationUnit = v->fs.csize;
        size->BytesPerSector = SECTOR;
        *length = sizeof *size;
    } else if (s->information.class == FileFsVolumeInformation) {
        // The serial number is in the first sector, where depends on the kind
        static u8 sector[SECTOR];
        u32 at = v->fs.fs_type == FS_EXFAT ? 100 : v->fs.fs_type == FS_FAT32 ? 67 : 39;
        if (!disk_transfer(v, sector, v->fs.volbase, 1, false)) return v->trouble;
        FILE_FS_VOLUME_INFORMATION *volume = out;
        volume->VolumeCreationTime.QuadPart = 0;
        volume->VolumeSerialNumber = sector[at] | sector[at + 1] << 8 | sector[at + 2] << 16 | (u32)sector[at + 3] << 24;
        volume->VolumeLabelLength = 0;
        volume->SupportsObjects = FALSE;
        *length = 0x11;
    } else if (s->information.class == FileFsDeviceInformation) {
        *(FILE_FS_DEVICE_INFORMATION *)out = (FILE_FS_DEVICE_INFORMATION){ .DeviceType = v->target->DeviceType };
        *length = sizeof(FILE_FS_DEVICE_INFORMATION);
    } else if (s->information.class == FileFsAttributeInformation) {
        const char *name = kind_name(v);
        u32 header = __builtin_offsetof(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName), n = length_of(name);
        FILE_FS_ATTRIBUTE_INFORMATION *all = out;
        if (s->information.length < header) return STATUS_INFO_LENGTH_MISMATCH;
        all->FileSystemAttributes = 0;
        all->MaximumComponentNameLength = FF_MAX_LFN;
        all->FileSystemNameLength = n;
        u32 fits = s->information.length - header < n ? s->information.length - header : n;
        for (u32 i = 0; i < fits; i++) all->FileSystemName[i] = name[i];
        *length = header + fits;
        if (fits < n) return STATUS_BUFFER_OVERFLOW;
    } else {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

void files_flush(Volume *v)
{
    for (Node *n = v->nodes; n; n = n->next)
        if (n->open) f_sync(&n->file);
}

void files_let_go(Volume *v)
{
    for (Node *n = v->nodes; n; n = n->next) close_file(n);
}

NTSTATUS serve(PIRP irp)
{
    const Stack *s = stack_of(irp);
    Volume *v = s->device->DeviceExtension;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    u32 information = 0;
    if (s->major == MAJOR_CLEANUP) status = cleanup(v, s);
    else if (s->major == MAJOR_CLOSE) status = close(s);
    else if (!v->target) status = STATUS_VOLUME_DISMOUNTED;
    else if (s->major == MAJOR_CREATE) status = create(v, s, &information);
    else if (s->major == MAJOR_DEVICE_CONTROL) status = control(v, irp, s, &information);
    else if (!s->file || s->file->Flags & FILE_IS_CLEANED_UP) status = STATUS_FILE_CLOSED;
    else if (s->major == MAJOR_READ || s->major == MAJOR_WRITE) status = transfer(v, irp, s, &information);
    else if (s->major == MAJOR_QUERY_INFORMATION) status = query(v, s, irp->UserBuffer, &information);
    else if (s->major == MAJOR_SET_INFORMATION) status = set(v, s, irp->UserBuffer);
    else if (s->major == MAJOR_FLUSH) status = flush(v, s);
    else if (s->major == MAJOR_QUERY_VOLUME) status = query_volume(v, s, irp->UserBuffer, &information);
    else if (s->major == MAJOR_DIRECTORY) status = list(v, s, irp->UserBuffer, &information);
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = information;
    IofCompleteRequest(irp, 1);  // last: it may close a file, which comes back here
    return status;
}
