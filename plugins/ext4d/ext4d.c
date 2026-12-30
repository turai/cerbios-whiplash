/* ext4d: see ext4d.h. lwext4 behind fsd's table.
 *
 * The library is given paths ("/0/folder/file", 0 is the drive) and tells
 * upper from lower case, as Linux does. The Xbox's programs do not, so find() goes
 * through a path first and puts in every name as it is on the disk. */
#include "ext4d.h"

#define DRIVES CONFIG_EXT4_MOUNTPOINTS_COUNT
#define BLOCK_MOST 4096u            // Linux on a PC knows no others either
#define PIECE (1u << 20)            // of a write, for the library
#define KEPT_BYTES (4u << 20)       // written before a file's new size and place are
#define KEPT_BLOCKS 16              // changed by that, which stay in memory until then
#define KEPT_FREE 64                // free blocks there must be besides what is written
#define RESERVE 49152u               // bytes of memory that must be there before a change begins
#define JOURNAL_MOST 128u           // blocks in it that are not at their places yet: each costs memory, and time at the next mount
#define SECONDS_1601_TO_1970 11644473600ll
#define ALL_WRITE 0222u
#define ORPHANS_PRESENT 0x10000u    // read-only feature: Linux has the drive mounted, or has not unmounted it

typedef struct Volume {
    Disk disk;
    struct ext4_fs *fs;
    char name[4];              // "/0/"
    unsigned shift, block;     // of a block's size; that size
    bool journal, read_only;
    bool writing;              // since the last rest()
    struct jbd_trans *kept;    // write()'s
    u64 since;                 // bytes written since the last commit
} Volume;
static Volume *volumes[DRIVES];

typedef struct File {
    Volume *volume;
    ext4_file is;
} File;

static NTSTATUS problem(const Volume *v, int error)
{
    switch (error) {
    case EOK: return STATUS_SUCCESS;
    case EIO: return NT_SUCCESS(v->disk.disk->trouble) ? STATUS_FILE_CORRUPT_ERROR : v->disk.disk->trouble;
    case ENOENT: return STATUS_OBJECT_NAME_NOT_FOUND;
    case ENOTDIR: return STATUS_OBJECT_PATH_NOT_FOUND;
    case EEXIST: return STATUS_OBJECT_NAME_COLLISION;
    case ENOTEMPTY: return STATUS_DIRECTORY_NOT_EMPTY;
    case ENOSPC: return STATUS_DISK_FULL;
    case ENOMEM: return STATUS_INSUFFICIENT_RESOURCES;
    case EROFS: return STATUS_MEDIA_WRITE_PROTECTED;
    case EINVAL: case EPERM: case EACCES: return STATUS_ACCESS_DENIED;  // a folder moved into itself
    default: return STATUS_FILE_CORRUPT_ERROR;
    }
}

// --- the journal ----------------------------------------------------------------

static unsigned journal_used(const struct jbd_journal *journal)
{
    unsigned end = jbd_get32(&journal->jbd_fs->sb, maxlen);
    return journal->last >= journal->start ? journal->last - journal->start : journal->last + end - journal->first - journal->start;
}

// After every change: it is in the journal, or, on a drive without one, at its place.
static NTSTATUS done(Volume *v, int error)
{
    struct ext4_fs *fs = v->fs;
    reserve_open(true);
    if (v->kept) {
        fs->curr_trans = v->kept;
        v->kept = NULL;
        int late = trans_end(fs, fs->jbd_journal->error);
        if (error == EOK) error = late;
    }
    v->since = 0;
    if (!fs->jbd_journal || journal_used(fs->jbd_journal) > JOURNAL_MOST) {
        int late = ext4_block_cache_flush(&v->disk.device);
        if (error == EOK && !fs->jbd_journal) error = late;
    }
    if (!disk_settle(&v->disk)) {
        if (fs->jbd_journal && fs->jbd_journal->error == EOK) fs->jbd_journal->error = EIO;  // ends without writing
        fs->read_only = true;
        error = EIO;
    }
    if (fs->read_only && !v->read_only) {
        v->read_only = true;
        note("a write failed: from now on only reading");
    }
    reserve_open(false);
    return problem(v, error);
}

// Before every change.
static NTSTATUS begin(Volume *v)
{
    struct ext4_fs *fs = v->fs;
    NTSTATUS status = v->read_only ? STATUS_MEDIA_WRITE_PROTECTED : v->kept ? done(v, EOK) : STATUS_SUCCESS;
    if (!NT_SUCCESS(status)) return status;
    if (!v->writing) disk_gather(&v->disk, true);
    if (!reserve_memory(RESERVE)) {
        if (!v->writing) disk_gather(&v->disk, false);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    reserve_open(true);
    if (v->writing) return STATUS_SUCCESS;
    fs->read_only = false;
    int error = EOK;
    if (v->journal) {
        if (ext4_get32(&fs->sb, last_orphan)) error = ext4_recover(v->name);  // files that were deleted while open
        if (error == EOK) error = ext4_block_cache_flush(&v->disk.device);
        if (error == EOK) error = ext4_journal_start(v->name);
    } else {  // as in Linux: only without a journal does an open drive look different
        ext4_set16(&fs->sb, state, ext4_get16(&fs->sb, state) & ~EXT4_SUPERBLOCK_STATE_VALID_FS);
        error = ext4_sb_write(&v->disk.device, &fs->sb);
    }
    if (error == EOK && !disk_settle(&v->disk)) error = EIO;
    if (error == EOK) {
        v->disk.checked = v->journal && JBD_HAS_INCOMPAT_FEATURE(&fs->jbd_fs->sb, JBD_FEATURE_INCOMPAT_CSUM_V2 | JBD_FEATURE_INCOMPAT_CSUM_V3);
        v->writing = true;
        return STATUS_SUCCESS;
    }
    reserve_open(false);
    note("only reading: writing could not begin, error %d", (ULONG)error);
    fs->read_only = v->read_only = true;
    disk_gather(&v->disk, false);
    return problem(v, error);
}

// All goes to its place, and the drive looks unmounted.
static void end(Volume *v)
{
    struct ext4_fs *fs = v->fs;
    if (!v->writing) return;
    done(v, EOK);
    reserve_open(true);
    if (!v->read_only) {
        int error = EOK;
        ext4_set32(&fs->sb, write_time, ext4_clock_get());
        if (v->journal) {
            error = ext4_journal_stop(v->name);
        } else {
            ext4_set16(&fs->sb, state, ext4_get16(&fs->sb, state) | EXT4_SUPERBLOCK_STATE_VALID_FS);
            error = ext4_sb_write(&v->disk.device, &fs->sb);
        }
        if (error != EOK) v->disk.failed = true;
    }
    if ((!disk_gather(&v->disk, false) || fs->jbd_journal) && !v->read_only) {
        v->read_only = true;
        note("a write failed: from now on only reading");
    }
    if (fs->jbd_journal) {  // what could not be written stays in the journal for the next mount
        fs->jbd_journal->error = EIO;
        ext4_journal_stop(v->name);
    }
    fs->read_only = true;
    v->writing = false;
    reserve_open(false);
    for (unsigned i = 0; i < DRIVES; i++)
        if (volumes[i] && volumes[i]->writing) return;
    reserve_free();
}

// Nothing has been written for a while. Without memory it stays as it is: the next mount finds all of it in the journal.
static void rest(void *own)
{
    Volume *v = own;
    if (v->writing && reserve_memory(RESERVE)) end(v);
}

// --- volumes --------------------------------------------------------------------

// The superblock's numbers of what is free are only right if the drive was unmounted.
static int count_free(struct ext4_fs *fs)
{
    u64 blocks = 0;
    unsigned inodes = 0;
    for (unsigned i = 0; i < ext4_block_group_cnt(&fs->sb); i++) {
        struct ext4_block_group_ref group;
        int error = ext4_fs_get_block_group_ref(fs, i, &group);
        if (error != EOK) return error;
        blocks += ext4_bg_get_free_blocks_count(group.block_group, &fs->sb);
        inodes += ext4_bg_get_free_inodes_count(group.block_group, &fs->sb);
        ext4_fs_put_block_group_ref(&group);
    }
    ext4_sb_set_free_blocks_cnt(&fs->sb, blocks);
    ext4_set32(&fs->sb, free_inodes_count, inodes);
    return EOK;
}

/* What the drive was left like. The library mounts it for reading, and only a
 * journal that is not empty is carried out: before that, nothing on the drive is sure. */
static int look_over(Volume *v)
{
    struct ext4_sblock *sb = &v->fs->sb;
    unsigned state = ext4_get16(sb, state);
    bool open = ext4_sb_feature_incom(sb, EXT4_FINCOM_RECOVER), cannot = false;
    const char *why = NULL;
    v->block = ext4_sb_get_block_size(sb);
    v->shift = (unsigned)__builtin_ctz(v->block);
    if (v->block > BLOCK_MOST || ext4_sb_get_blocks_cnt(sb) > v->disk.device.part_size >> v->shift) return ENOTSUP;
    v->journal = ext4_sb_feature_com(sb, EXT4_FCOM_HAS_JOURNAL);
    if (v->journal && !ext4_get32(sb, journal_inode_number)) why = "its journal is on another drive";
    int error = open && !why ? ext4_recover(v->name) : EOK;
    if (error == ENOMEM) return error;
    if (open && (why || error != EOK || !disk_settle(&v->disk))) why = "what Linux left in its journal could not be carried out. Mount it there once";
    if (open || !(state & EXT4_SUPERBLOCK_STATE_VALID_FS)) {
        error = count_free(v->fs);
        if (error != EOK) return error;
    }
    ext4_fs_check_features(v->fs, &cannot);
    if (ext4_get32(sb, features_read_only) & ORPHANS_PRESENT) why = "Linux has not unmounted this drive. Mount and unmount it there once";
    else if (cannot) why = "this drive has features that only Linux can write";
    if (!(state & EXT4_SUPERBLOCK_STATE_VALID_FS)) why = "it was not unmounted, and has no journal. Check it on a PC with e2fsck";
    if (state & EXT4_SUPERBLOCK_STATE_ERROR_FS) why = "Linux has found errors on this drive. Check it there with e2fsck";
    v->read_only = why;
    if (why) note("only reading: %s", (ULONG)why);
    return EOK;
}

static NTSTATUS mount(FSD_DISK *disk, FSD_VOLUME *volume)
{
    static unsigned told;  // the kernel tries again at every file that is asked for
    unsigned slot = 0;
    struct ext4_sblock *sb = malloc(sizeof *sb);
    if (!sb) return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS status = !disk->read(disk, sb, EXT4_SUPERBLOCK_OFFSET / FSD_SECTOR, sizeof *sb / FSD_SECTOR) ? disk->trouble
                      : ext4_get16(sb, magic) != EXT4_SUPERBLOCK_MAGIC                                    ? STATUS_UNRECOGNIZED_VOLUME
                                                                                                         : STATUS_SUCCESS;
    unsigned features = ext4_get32(sb, features_incompatible);
    memcpy(&volume->serial, sb->uuid, sizeof volume->serial);
    free(sb);
    if (!NT_SUCCESS(status)) return status;
    while (slot < DRIVES && volumes[slot]) slot++;
    Volume *v = slot < DRIVES ? fsd_allocate(sizeof *v) : NULL;
    if (!v) return STATUS_INSUFFICIENT_RESOURCES;

    disk_open(&v->disk, disk);
    disk->in_order = true;
    memcpy(v->name, "/0/", sizeof v->name);
    v->name[1] = (char)('0' + slot);
    int error = ext4_device_register(&v->disk.device, v->name);
    if (error == EOK) error = ext4_mount(v->name, v->name, true);
    if (error == EOK) {
        v->fs = v->disk.device.fs;
        ext4_cache_write_back(v->name, true);  // for good: done() decides
        error = look_over(v);
        v->fs->read_only = true;
        if (error != EOK) ext4_umount(v->name);
    }
    if (error != EOK) {
        if (told++ < 4) note("not mounted: error %d, features %x", (ULONG)error, features);
        ext4_device_unregister(v->name);
        ExFreePool(v);
        return error == ENOMEM ? STATUS_INSUFFICIENT_RESOURCES : error == EIO && !NT_SUCCESS(disk->trouble) ? disk->trouble : STATUS_UNRECOGNIZED_VOLUME;
    }
    volumes[slot] = v;
    volume->own = v;
    volume->root = "";
    volume->kind = ext4_sb_feature_incom(&v->fs->sb, EXT4_FINCOM_EXTENTS) ? "ext4" : v->journal ? "ext3" : "ext2";
    volume->clusters = ext4_sb_get_blocks_cnt(&v->fs->sb);
    volume->cluster_sectors = v->block / FSD_SECTOR;
    return STATUS_SUCCESS;
}

static void unmount(void *own)
{
    Volume *v = own;
    end(v);
    ext4_umount(v->name);
    ext4_device_unregister(v->name);
    volumes[v->name[1] - '0'] = NULL;
    ExFreePool(v);
}

static NTSTATUS space(void *own, u64 *clusters)
{
    *clusters = ext4_sb_get_free_blocks_cnt(&((Volume *)own)->fs->sb);
    return STATUS_SUCCESS;
}

// --- finding things -------------------------------------------------------------

static bool is_dots(const char *name, unsigned length) { return name[0] == '.' && (length == 1 || (length == 2 && name[1] == '.')); }

// Linux allows nearly everything; whoever reads the drive after it may not.
static bool is_allowed(const char *name, unsigned length)
{
    if (!length || length > 255 || is_dots(name, length)) return false;
    for (unsigned i = 0; i < length; i++)
        if ((Byte)name[i] < ' ' || strchr("\"*/:<>?\\|", name[i])) return false;
    return true;
}

// As FATX and Windows do, for the letters a program on the Xbox can have: those of Latin-1, here in UTF-8.
static Byte upper(const char *name, unsigned i)
{
    Byte c = (Byte)name[i];
    bool small = (c >= 'a' && c <= 'z') || (i && (Byte)name[i - 1] == 0xC3 && c >= 0xA0 && c <= 0xBE && c != 0xB7);
    return small ? c - 32 : c;
}
static bool same_name(const char *a, const char *b, unsigned length)
{
    unsigned i = 0;
    while (i < length && upper(a, i) == upper(b, i)) i++;
    return i == length;
}

static bool is_folder(const Volume *v, struct ext4_inode *inode) { return ext4_inode_is_type(&v->fs->sb, inode, EXT4_INODE_MODE_DIRECTORY); }

/* A folder's content, a block at a time: a program may remove and add files
 * while it lists, and what is in one block stays the same until then. */
typedef struct List {
    Volume *volume;
    unsigned folder, block;  // the next one
    unsigned used, at;
    Byte data[] __attribute__((aligned(8)));
} List;

static List *list_of(Volume *v, unsigned folder)
{
    List *l = malloc(sizeof *l + v->block);
    if (l) *l = (List){ .volume = v, .folder = folder };
    return l;
}

// ENOENT: that was the last one
static int next_entry(List *l, const struct ext4_dir_en **out)
{
    Volume *v = l->volume;
    for (;;) {
        while (l->used - l->at >= offsetof(struct ext4_dir_en, name)) {
            struct ext4_dir_en *e = (struct ext4_dir_en *)(l->data + l->at);
            unsigned bytes = ext4_dir_en_get_entry_len(e), length = e->name_len;
            if (bytes < offsetof(struct ext4_dir_en, name) + length || bytes % 4 || bytes > l->used - l->at) break;  // damaged
            l->at += bytes;
            if (!ext4_dir_en_get_inode(e) || ext4_dir_en_get_inode(e) > ext4_get32(&v->fs->sb, inodes_count) || !length || is_dots((const char *)e->name, length)) continue;
            *out = e;
            return EOK;
        }
        struct ext4_inode_ref folder;
        ext4_fsblk_t at = 0;
        l->used = l->at = 0;
        int error = ext4_fs_get_inode_ref(v->fs, l->folder, &folder);
        if (error != EOK) return error;
        if (is_folder(v, folder.inode) && l->block < ext4_inode_get_size(&v->fs->sb, folder.inode) >> v->shift)
            error = ext4_fs_get_inode_dblk_idx(&folder, l->block++, &at, true);
        ext4_fs_put_inode_ref(&folder);
        struct ext4_block block;
        if (error == EOK) error = at ? ext4_block_get(&v->disk.device, &block, at) : ENOENT;  // folders have no holes
        if (error != EOK) return error;
        memcpy(l->data, block.data, v->block);
        ext4_block_set(&v->disk.device, &block);
        l->used = v->block;
    }
}

/* One name in a folder. If it is only there in other case, `name` becomes what is there. */
static int look_up(Volume *v, unsigned folder, char *name, unsigned length, unsigned *number)
{
    struct ext4_inode_ref ref;
    struct ext4_dir_search_result result;
    int error = ext4_fs_get_inode_ref(v->fs, folder, &ref);
    if (error != EOK) return error;
    if (!is_folder(v, ref.inode)) {
        error = ENOTDIR;
    } else {
        error = ext4_dir_find_entry(&result, &ref, name, length);
        if (error == EOK) *number = ext4_dir_en_get_inode(result.dentry);
        ext4_dir_destroy_result(&ref, &result);
        ref.dirty = false;  // with a damaged index the library wants to give that up, which is nothing for now
    }
    ext4_fs_put_inode_ref(&ref);
    if (error != ENOENT) return error;
    List *l = list_of(v, folder);
    const struct ext4_dir_en *e;
    if (!l) return ENOMEM;
    while ((error = next_entry(l, &e)) == EOK)
        if (e->name_len == length && same_name((const char *)e->name, name, length)) {
            memcpy(name, e->name, length);
            *number = to_le32(e->inode);
            break;
        }
    free(l);
    return error;
}

typedef struct Found {
    char *path;                // for the library, to be freed; the names as they are on the disk
    char *name;                // the last one, in `path`
    const char *asked;         // the last one as the caller has it
    unsigned folder, number;   // where the name is; the inode
} Found;

/* STATUS_OBJECT_NAME_NOT_FOUND: only the last name is not there, and all but `number` is
 * set. The path is freed by drop() in any case. */
static NTSTATUS find(Volume *v, const char *path, Found *f)
{
    unsigned length = strlen(path);
    *f = (Found){ .path = malloc(length + sizeof v->name), .asked = path, .folder = EXT4_INODE_ROOT_INDEX, .number = EXT4_INODE_ROOT_INDEX };
    if (!f->path) return STATUS_INSUFFICIENT_RESOURCES;
    memcpy(f->path, v->name, sizeof v->name);
    char *at = f->name = f->path + sizeof v->name - 1;
    if (!length) return STATUS_SUCCESS;
    memcpy(at, path + 1, length);
    for (;;) {
        char *end = at;
        while (*end && *end != '\\') end++;
        bool last = !*end;
        f->name = at;
        f->asked = path + 1 + (at - f->path - (sizeof v->name - 1));
        f->folder = f->number;
        if (!last) *end = '/';
        int error = end - at > 255 || is_dots(at, (unsigned)(end - at)) ? EINVAL : look_up(v, f->folder, at, (unsigned)(end - at), &f->number);
        if (error == EINVAL || (error == ENOENT && !is_allowed(at, (unsigned)(end - at)))) return STATUS_OBJECT_NAME_INVALID;
        if (error == ENOENT) return last ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_OBJECT_PATH_NOT_FOUND;
        if (error != EOK || last) return problem(v, error);
        at = end + 1;
    }
}
static void drop(Found *f) { free(f->path); }

// --- names, times, attributes ---------------------------------------------------

uint32_t now(void)
{
    LARGE_INTEGER time;
    KeQuerySystemTime(&time);
    return (uint32_t)(time.QuadPart / 10000000 - SECONDS_1601_TO_1970);
}

/* A time is seconds since 1970, signed, and in larger inodes 2 more bits of it with the
 * nanoseconds above them. */
static LONGLONG time_from(uint32_t seconds, uint32_t extra)
{
    return ((int)to_le32(seconds) + ((long long)(to_le32(extra) & 3) << 32) + SECONDS_1601_TO_1970) * 10000000 + (to_le32(extra) >> 2) / 100;
}
static void time_to(LONGLONG time, uint32_t *seconds, uint32_t *extra)
{
    long long all = time / 10000000 - SECONDS_1601_TO_1970;
    *seconds = to_le32((uint32_t)all);
    if (extra) *extra = to_le32((uint32_t)(time % 10000000) * 100 << 2 | ((uint32_t)((all - (int)all) >> 32) & 3));
}

static bool has_field(const Volume *v, const struct ext4_inode *inode, unsigned end)
{
    return ext4_get16(&v->fs->sb, inode_size) > EXT4_GOOD_OLD_INODE_SIZE && EXT4_GOOD_OLD_INODE_SIZE + to_le16(inode->extra_isize) >= end;
}
#define HAS(v, inode, field) has_field(v, inode, offsetof(struct ext4_inode, field) + sizeof((inode)->field))

static void describe(const Volume *v, struct ext4_inode *inode, FSD_INFO *out)
{
    bool folder = is_folder(v, inode), locked = !(ext4_inode_get_mode(&v->fs->sb, inode) & ALL_WRITE);
    *out = (FSD_INFO){ .attributes = folder ? FILE_ATTRIBUTE_DIRECTORY : locked ? FILE_ATTRIBUTE_READONLY : 0 };
    out->size = folder ? 0 : ext4_inode_get_size(&v->fs->sb, inode);
    out->written.QuadPart = time_from(inode->modification_time, HAS(v, inode, mtime_extra) ? inode->mtime_extra : 0);
    out->created.QuadPart = HAS(v, inode, crtime_extra) && inode->crtime ? time_from(inode->crtime, inode->crtime_extra) : out->written.QuadPart;
}

static NTSTATUS describe_number(Volume *v, unsigned number, FSD_INFO *out, unsigned *links)
{
    struct ext4_inode_ref ref;
    int error = ext4_fs_get_inode_ref(v->fs, number, &ref);
    if (error != EOK) return problem(v, error);
    describe(v, ref.inode, out);
    if (links) *links = ext4_inode_get_mode(&v->fs->sb, ref.inode) ? ext4_inode_get_links_cnt(ref.inode) : 0;
    ext4_fs_put_inode_ref(&ref);
    return STATUS_SUCCESS;
}

static NTSTATUS look(void *own, const char *path, FSD_INFO *out)
{
    Found f;
    NTSTATUS status = find(own, path, &f);
    if (NT_SUCCESS(status)) status = describe_number(own, f.number, out, NULL);
    drop(&f);
    return status;
}

static NTSTATUS place(void *own, const char *path, FSD_PLACE *out)
{
    Found f;
    NTSTATUS status = find(own, path, &f);
    *out = (FSD_PLACE){ .place = f.number };
    drop(&f);
    return status;
}

// Of the attributes only "read-only" has a place here: nobody may write.
static NTSTATUS change(void *own, const char *path, const FSD_INFO *to)
{
    Volume *v = own;
    Found f;
    FSD_INFO is = { 0 };
    if (v->read_only) return STATUS_MEDIA_WRITE_PROTECTED;
    NTSTATUS status = find(v, path, &f);
    drop(&f);
    if (NT_SUCCESS(status)) status = describe_number(v, f.number, &is, NULL);
    bool written = to->written.QuadPart && to->written.QuadPart != -1, created = to->created.QuadPart && to->created.QuadPart != -1;
    bool lock = to->attributes && !(is.attributes & FILE_ATTRIBUTE_DIRECTORY) && (to->attributes ^ is.attributes) & FILE_ATTRIBUTE_READONLY;
    if (!NT_SUCCESS(status) || !(written || created || lock)) return status;
    status = begin(v);
    if (!NT_SUCCESS(status)) return status;
    struct ext4_inode_ref ref;
    int error = trans_begin(v->fs);
    if (error == EOK && (error = ext4_fs_get_inode_ref(v->fs, f.number, &ref)) == EOK) {
        struct ext4_inode *inode = ref.inode;
        unsigned mode = ext4_inode_get_mode(&v->fs->sb, inode);
        // Again for those who may read it
        if (lock) ext4_inode_set_mode(&v->fs->sb, inode, to->attributes & FILE_ATTRIBUTE_READONLY ? mode & ~ALL_WRITE : mode | (mode & 0444) >> 1);
        if (written) time_to(to->written.QuadPart, &inode->modification_time, HAS(v, inode, mtime_extra) ? &inode->mtime_extra : NULL);
        if (created && HAS(v, inode, crtime_extra)) time_to(to->created.QuadPart, &inode->crtime, &inode->crtime_extra);
        time_to((now() + SECONDS_1601_TO_1970) * 10000000, &inode->change_inode_time, HAS(v, inode, ctime_extra) ? &inode->ctime_extra : NULL);
        ref.dirty = true;
        error = ext4_fs_put_inode_ref(&ref);
    }
    return done(v, trans_end(v->fs, error));
}

static NTSTATUS make_folder(void *own, const char *path)
{
    Volume *v = own;
    Found f;
    if (v->read_only) return STATUS_MEDIA_WRITE_PROTECTED;
    NTSTATUS status = find(v, path, &f);
    if (NT_SUCCESS(status)) status = STATUS_OBJECT_NAME_COLLISION;
    else if (status == STATUS_OBJECT_NAME_NOT_FOUND) status = begin(v);
    if (NT_SUCCESS(status)) status = done(v, ext4_dir_mk(f.path));
    drop(&f);
    return status;
}

static NTSTATUS delete(void *own, const char *path)
{
    Volume *v = own;
    Found f;
    FSD_INFO info = { 0 };
    const struct ext4_dir_en *e;
    if (v->read_only) return STATUS_MEDIA_WRITE_PROTECTED;
    NTSTATUS status = find(v, path, &f);
    if (NT_SUCCESS(status)) status = describe_number(v, f.number, &info, NULL);
    bool folder = info.attributes & FILE_ATTRIBUTE_DIRECTORY;
    if (NT_SUCCESS(status) && (info.attributes & FILE_ATTRIBUTE_READONLY || f.number == EXT4_INODE_ROOT_INDEX)) status = STATUS_ACCESS_DENIED;
    if (NT_SUCCESS(status) && folder) {  // the library would take all that is in it too
        List *l = list_of(v, f.number);
        int error = l ? next_entry(l, &e) : ENOMEM;
        status = error == ENOENT ? STATUS_SUCCESS : error == EOK ? STATUS_DIRECTORY_NOT_EMPTY : problem(v, error);
        free(l);
    }
    if (NT_SUCCESS(status)) status = begin(v);
    if (NT_SUCCESS(status)) status = done(v, folder ? ext4_dir_rm(f.path) : ext4_fremove(f.path));
    drop(&f);
    return status;
}

static NTSTATUS move(void *own, const char *from, const char *to)
{
    Volume *v = own;
    Found a, b;
    if (v->read_only) return STATUS_MEDIA_WRITE_PROTECTED;
    NTSTATUS status = find(v, from, &a), there = find(v, to, &b);
    if (NT_SUCCESS(status) && there != STATUS_OBJECT_NAME_NOT_FOUND) {
        unsigned length = b.path ? strlen(b.name) : 0;
        bool itself = NT_SUCCESS(there) && a.folder == b.folder && !strcmp(a.name, b.name);
        status = !NT_SUCCESS(there) ? there : itself ? STATUS_SUCCESS : STATUS_OBJECT_NAME_COLLISION;
        if (itself && !memcmp(b.name, b.asked, length)) goto out;  // nothing to do
        if (itself) memcpy(b.name, b.asked, length);  // in other case
    }
    if (NT_SUCCESS(status)) status = begin(v);
    if (NT_SUCCESS(status)) status = done(v, ext4_frename(a.path, b.path));
out:
    drop(&a);
    drop(&b);
    return status;
}

// --- files ----------------------------------------------------------------------

static NTSTATUS open(void *own, const char *path, unsigned long how, void **out, FSD_PLACE *place)
{
    Volume *v = own;
    Found found;
    File *f = fsd_allocate(sizeof *f);
    if (!f) return STATUS_INSUFFICIENT_RESOURCES;
    f->volume = v;
    NTSTATUS status = find(v, path, &found);
    if (how & FSD_NEW) {
        if (NT_SUCCESS(status)) status = STATUS_OBJECT_NAME_COLLISION;
        if (status == STATUS_OBJECT_NAME_NOT_FOUND) status = begin(v);
        if (NT_SUCCESS(status)) {  // stays open for what is written next, as write()'s changes do
            trans_keep(v->fs, &v->kept);
            int error = ext4_fopen2(&f->is, found.path, O_RDWR | O_CREAT);
            trans_keep(v->fs, NULL);
            status = error == EOK && v->kept && reserve_memory(RESERVE) ? STATUS_SUCCESS : done(v, error);
            reserve_open(false);
        }
    } else if (NT_SUCCESS(status)) {
        struct ext4_inode_ref ref;
        status = problem(v, ext4_fs_get_inode_ref(v->fs, found.number, &ref));
        if (NT_SUCCESS(status)) {
            f->is = (ext4_file){ .mp = trans_mount(v->fs), .inode = found.number, .flags = O_RDWR, .fsize = ext4_inode_get_size(&v->fs->sb, ref.inode) };
            if (!ext4_inode_is_type(&v->fs->sb, ref.inode, EXT4_INODE_MODE_FILE)) status = STATUS_ACCESS_DENIED;  // a link, a device
            ext4_fs_put_inode_ref(&ref);
        }
    }
    drop(&found);
    if (!NT_SUCCESS(status)) {
        ExFreePool(f);
        return status;
    }
    *place = (FSD_PLACE){ .place = f->is.inode };
    *out = f;
    return STATUS_SUCCESS;
}

static u64 size(void *file) { return ((File *)file)->is.fsize; }

static NTSTATUS sync(void *file)
{
    Volume *v = ((File *)file)->volume;
    return v->writing ? done(v, EOK) : STATUS_SUCCESS;
}

static void close(void *file)
{
    sync(file);
    ExFreePool(file);
}

static void zeros(Byte *to, unsigned count)
{
    static const Byte zero[FSD_SECTOR];
    for (unsigned n; count; to += n, count -= n) fsd_copy_to_reader(to, zero, n = count < sizeof zero ? count : sizeof zero);
}

/* Not the library's own way, which now and then copies: the caller's
 * buffer may be a read-only page (fsd_copy_to_reader). */
static NTSTATUS read(void *own, u64 offset, void *buffer, unsigned long length, unsigned long *moved)
{
    File *f = own;
    Volume *v = f->volume;
    u64 left = offset < f->is.fsize ? f->is.fsize - offset : 0;
    unsigned end = left < length ? (unsigned)left : (unsigned)length, at = 0;
    struct ext4_inode_ref ref;
    *moved = 0;
    int error = ext4_fs_get_inode_ref(v->fs, f->is.inode, &ref);
    if (error != EOK) return problem(v, error);
    while (at < end && error == EOK) {
        ext4_lblk_t first = (ext4_lblk_t)((offset + at) >> v->shift), last = (ext4_lblk_t)((offset + end - 1) >> v->shift), count = 1;
        ext4_fsblk_t here, next;
        unsigned skip = (unsigned)(offset + at) & (v->block - 1);
        error = ext4_fs_get_inode_dblk_idx(&ref, first, &here, true);
        while (error == EOK && first + count <= last) {
            error = ext4_fs_get_inode_dblk_idx(&ref, first + count, &next, true);
            if (next != (here ? here + count : 0)) break;
            count++;
        }
        unsigned n = (count << v->shift) - skip;
        if (error != EOK) break;
        if (n > end - at) n = end - at;
        if (!here) zeros((Byte *)buffer + at, n);  // a hole
        else if (!disk_bytes(&v->disk, (here << v->shift) + skip, (Byte *)buffer + at, n)) error = EIO;
        at += n;
    }
    ext4_fs_put_inode_ref(&ref);
    if (error == EOK) *moved = at;
    return problem(v, error);
}

// Whether a file can become that much longer. The rest of its last block is no matter.
static bool too_much(const Volume *v, u64 from, u64 to)
{
    return to > from && ((to - 1) >> v->shift) - (from ? (from - 1) >> v->shift : -1ull) > ext4_sb_get_free_blocks_cnt(&v->fs->sb);
}

// The size as it is on the drive. A write that failed is taken back, and `is` does not know.
static void refresh(File *f)
{
    struct ext4_inode_ref ref;
    if (ext4_fs_get_inode_ref(f->volume->fs, f->is.inode, &ref) != EOK) return;
    f->is.fsize = ext4_inode_get_size(&f->volume->fs->sb, ref.inode);
    ext4_fs_put_inode_ref(&ref);
}

/* The data goes to its place at once. What it changes otherwise, the file's size
 * and which blocks are taken, stays open for the next write, which mostly
 * changes the same: KEPT_* at most, and until the file is closed or fsd says rest().
 * Not when the drive is nearly full: a write that finds no room in the middle takes
 * back all that is open, and those before it were already said to be done. */
static NTSTATUS write(void *own, u64 offset, const void *buffer, unsigned long length)
{
    File *f = own;
    Volume *v = f->volume;
    u64 old = f->is.fsize;
    int error = EOK;
    NTSTATUS status = v->writing && !v->read_only ? STATUS_SUCCESS : begin(v);
    reserve_open(true);
    if (NT_SUCCESS(status) && too_much(v, old, offset + length)) status = STATUS_DISK_FULL;
    while (length && NT_SUCCESS(status)) {
        size_t n = length < PIECE ? length : PIECE, written;
        bool keep = ext4_sb_get_free_blocks_cnt(&v->fs->sb) > (n >> v->shift) + KEPT_FREE;
        if (!keep && v->kept && !NT_SUCCESS(status = done(v, EOK))) break;
        if (!reserve_memory(RESERVE)) {
            status = done(v, error = ENOMEM);
            break;
        }
        reserve_open(true);
        bool more = v->kept;
        f->is.fpos = offset;
        trans_keep(v->fs, &v->kept);
        error = ext4_fwrite(&f->is, buffer, n, &written);
        trans_keep(v->fs, NULL);
        if (more && !v->kept) v->disk.failed = true;  // no memory, or the disk: what is lost now cannot be told to anyone
        offset += n, buffer = (const Byte *)buffer + n, length -= n;
        v->since += n;
        if (error != EOK || !keep || v->disk.failed || v->since >= KEPT_BYTES || (v->kept && v->kept->data_cnt > KEPT_BLOCKS)) status = done(v, error);
    }
    if (error == EOK && v->kept && !reserve_memory(RESERVE)) status = done(v, EOK);  // nobody asks close() how it went
    reserve_open(false);
    if (error == EOK) return status;
    refresh(f);
    if (f->is.fsize > old && NT_SUCCESS(begin(v))) done(v, ext4_ftruncate(&f->is, old));
    return status;
}

static NTSTATUS resize(void *own, u64 to)
{
    File *f = own;
    Volume *v = f->volume;
    if (v->read_only) return STATUS_MEDIA_WRITE_PROTECTED;
    if (to == f->is.fsize) return STATUS_SUCCESS;
    // A hole, but as if it took its room: whoever sets a size wants to know
    if (too_much(v, f->is.fsize, to)) return STATUS_DISK_FULL;
    NTSTATUS status = begin(v);
    return NT_SUCCESS(status) ? done(v, ext4_ftruncate(&f->is, to)) : status;
}

// --- folders --------------------------------------------------------------------

static NTSTATUS list_open(void *own, const char *path, void **list)
{
    Found f;
    NTSTATUS status = find(own, path, &f);
    drop(&f);
    if (!NT_SUCCESS(status)) return status;
    *list = list_of(own, f.number);
    return *list ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static NTSTATUS list_next(void *own, FSD_INFO *info)
{
    static char text[256];
    List *l = own;
    const struct ext4_dir_en *e;
    unsigned links;
    for (;;) {
        int error = next_entry(l, &e);
        if (error != EOK) return error == ENOENT ? STATUS_NO_MORE_FILES : problem(l->volume, error);
        NTSTATUS status = describe_number(l->volume, to_le32(e->inode), info, &links);
        if (!NT_SUCCESS(status)) return status;
        if (!links) continue;  // removed meanwhile
        memcpy(text, e->name, e->name_len);
        text[e->name_len] = 0;
        info->name = text;
        return STATUS_SUCCESS;
    }
}

static NTSTATUS list_restart(void *own)
{
    List *l = own;
    l->block = l->used = l->at = 0;
    return STATUS_SUCCESS;
}

static void list_close(void *list) { free(list); }

static const FSD_SYSTEM system_ext4 = {
    FSD_VERSION, mount, unmount, space, look, place, change, make_folder, delete, move,
    open, close, size, read, write, resize, sync, list_open, list_next, list_restart, list_close, rest,
};

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *plugin)
{
    if (plugin->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    note_open(plugin, false);
    ext4_clock_setup(now);
    return fsd_offer(&system_ext4);
}
