// fatfsd: see fatfsd.h. FatFs behind fsd's table.
#include "fatfsd.h"
#include "../ini.h"
#include "../plugin.h"

#define SETTABLE (AM_RDO | AM_HID | AM_SYS | AM_ARC)  // the same bits as FILE_ATTRIBUTE_*
#define FAR_AWAY (2u << 20)      // seeking further than this is worth a map
#define MAP_FIRST 130u           // entries: 64 pieces
#define MAP_MOST 4096u

typedef struct File {
    FIL f;
    DWORD *map;   // FatFs's list of the file's pieces, for seeking far
    bool no_map;  // too many pieces for a map, or the file grows
} File;

static bool fat, exfat;  // which are on
static FILINFO info;     // 0.8 KB

static Volume *volume_of(const File *file) { return (Volume *)file->f.obj.fs; }

static NTSTATUS status_of(const Volume *v, FRESULT r)
{
    switch (r) {
    case FR_OK: return STATUS_SUCCESS;
    case FR_DISK_ERR: return v->disk->trouble;
    case FR_NO_FILE: return STATUS_OBJECT_NAME_NOT_FOUND;
    case FR_NO_PATH: return STATUS_OBJECT_PATH_NOT_FOUND;
    case FR_INVALID_NAME: return STATUS_OBJECT_NAME_INVALID;
    case FR_DENIED: return STATUS_ACCESS_DENIED;
    case FR_EXIST: return STATUS_OBJECT_NAME_COLLISION;
    case FR_NOT_ENOUGH_CORE: return STATUS_INSUFFICIENT_RESOURCES;
    default: return STATUS_FILE_CORRUPT_ERROR;
    }
}

// --- volumes --------------------------------------------------------------------

static void unmount(void *own)
{
    Volume *v = own;
    f_mount(NULL, v->root, 0);
    volumes[v->root[0] - '0'] = NULL;
    ExFreePool(v);
}

static NTSTATUS mount(FSD_DISK *disk, FSD_VOLUME *volume)
{
    u32 number = 0;
    while (number < FF_VOLUMES && volumes[number]) number++;
    Volume *v = number < FF_VOLUMES ? fsd_allocate(sizeof *v) : NULL;
    if (!v) return STATUS_INSUFFICIENT_RESOURCES;
    v->disk = disk;
    v->root[0] = (char)('0' + number), v->root[1] = ':';
    volumes[number] = v;
    FATFS *fs = &v->fs;
    FRESULT r = f_mount(fs, v->root, 1);
    NTSTATUS status = r == FR_DISK_ERR ? disk->trouble : STATUS_UNRECOGNIZED_VOLUME;
    if (r == FR_OK && (fs->fs_type == FS_EXFAT ? exfat : fat)) {
        // The serial number is in the first sector, where depends on the kind
        u8 *sector = ExAllocatePool(SECTOR);
        u32 at = fs->fs_type == FS_EXFAT ? 100 : fs->fs_type == FS_FAT32 ? 67 : 39;
        status = !sector ? STATUS_INSUFFICIENT_RESOURCES : disk->read(disk, sector, fs->volbase, 1) ? STATUS_SUCCESS : disk->trouble;
        if (NT_SUCCESS(status)) volume->serial = sector[at] | sector[at + 1] << 8 | sector[at + 2] << 16 | (u32)sector[at + 3] << 24;
        if (sector) ExFreePool(sector);
    }
    if (!NT_SUCCESS(status)) {
        unmount(v);
        return status;
    }
    volume->own = v;
    volume->root = v->root;
    volume->kind = fs->fs_type == FS_EXFAT ? "exFAT" : fs->fs_type == FS_FAT32 ? "FAT32" : "FAT";
    volume->clusters = fs->n_fatent - 2;
    volume->cluster_sectors = fs->csize;
    return STATUS_SUCCESS;
}

static NTSTATUS space(void *own, u64 *clusters)
{
    Volume *v = own;
    FATFS *fs;
    DWORD left = 0;
    FRESULT r = f_getfree(v->root, &left, &fs);
    *clusters = left;
    return status_of(v, r);
}

// --- names, times, attributes ---------------------------------------------------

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

static void tell(FSD_INFO *out)
{
    *out = (FSD_INFO){ info.fattrib, info.fsize, time_of(info.crdate, info.crtime), time_of(info.fdate, info.ftime), info.fname };
}

static NTSTATUS look(void *own, const char *path, FSD_INFO *out)
{
    FRESULT r = f_stat(path, &info);
    if (r == FR_OK) tell(out);
    return status_of(own, r);
}

static NTSTATUS place(void *own, const char *path, FSD_PLACE *out)
{
    DIR dir;
    FRESULT r = f_opendir(&dir, path);
    *out = (FSD_PLACE){ dir.obj.sclust, 0 };
    return status_of(own, r);
}

static NTSTATUS change(void *own, const char *path, const FSD_INFO *to)
{
    FRESULT r = f_stat(path, &info);
    if (r != FR_OK) return status_of(own, r);
    bool changed = dos_time(to->written, &info.fdate, &info.ftime);
    changed |= dos_time(to->created, &info.crdate, &info.crtime);
    if (changed) r = f_utime(path, &info);
    if (r == FR_OK && to->attributes) r = f_chmod(path, to->attributes & SETTABLE, SETTABLE);
    return status_of(own, r);
}

static NTSTATUS make_folder(void *own, const char *path) { return status_of(own, f_mkdir(path)); }
static NTSTATUS delete(void *own, const char *path)
{
    /* f_unlink() looks itself whether a folder is empty, but of an exFAT folder
     * in several pieces perhaps only at the first (it leaves n_frag unset). */
    static DIR dir;
    FRESULT r = f_opendir(&dir, path);
    if (r == FR_OK) {
        r = f_readdir(&dir, &info);
        if (r != FR_OK) return status_of(own, r);
        if (info.fname[0]) return STATUS_DIRECTORY_NOT_EMPTY;
    }
    return status_of(own, f_unlink(path));
}
static NTSTATUS rename(void *own, const char *from, const char *to) { return status_of(own, f_rename(from, to)); }

// --- files ----------------------------------------------------------------------

static void drop_map(File *file)
{
    file->f.cltbl = NULL;
    if (file->map) ExFreePool(file->map);
    file->map = NULL;
}

static NTSTATUS open(void *own, const char *path, unsigned long how, void **out, FSD_PLACE *place)
{
    Volume *v = own;
    File *file = fsd_allocate(sizeof *file);
    if (!file) return STATUS_INSUFFICIENT_RESOURCES;
    FIL *f = &file->f;
    FRESULT r = f_open(f, path, FA_READ | (how & FSD_WRITE ? FA_WRITE : 0) | (how & FSD_NEW ? FA_CREATE_NEW : 0));
    if (r != FR_OK) {
        ExFreePool(file);
        return how & FSD_NEW && r == FR_DENIED ? STATUS_DISK_FULL : status_of(v, r);  // no room for the name
    }
    // Where its directory entry is
    if (v->fs.fs_type == FS_EXFAT) *place = (FSD_PLACE){ f->obj.c_scl, f->obj.c_ofs };
    else *place = (FSD_PLACE){ f->dir_sect, (u32)(f->dir_ptr - v->fs.win) };
    *out = file;
    return STATUS_SUCCESS;
}

static void close(void *own)
{
    File *file = own;
    drop_map(file);
    f_close(&file->f);
    ExFreePool(file);
}

static u64 size(void *file) { return f_size(&((File *)file)->f); }
static NTSTATUS sync(void *file) { return status_of(volume_of(file), f_sync(&((File *)file)->f)); }

/* FatFs follows a file's chain of clusters in the file table to get to a place,
 * from the beginning if that lies behind it: slow in a big file on FAT32. With
 * a map (a list of the file's pieces) it is at once. */
static void make_map(File *file)
{
    file->no_map = true;  // unless it works out
    for (u32 entries = MAP_FIRST; entries <= MAP_MOST;) {
        DWORD *map = ExAllocatePool(entries * sizeof *map);
        if (!map) return;
        map[0] = entries;
        file->f.cltbl = map;
        FRESULT r = f_lseek(&file->f, CREATE_LINKMAP);
        if (r == FR_OK) {
            file->map = map;
            file->no_map = false;
            return;
        }
        file->f.cltbl = NULL;
        entries = map[0] > entries ? map[0] : MAP_MOST + 1;  // what it needs
        ExFreePool(map);
        if (r != FR_NOT_ENOUGH_CORE) return;
    }
}

static FRESULT seek(File *file, u64 offset)
{
    u64 at = f_tell(&file->f);
    if (at == offset) return FR_OK;
    if (!file->map && !file->no_map && (offset > at ? offset - at : offset) > FAR_AWAY) make_map(file);
    return f_lseek(&file->f, offset);
}

static void will_grow(File *file)
{
    drop_map(file);
    file->no_map = true;
}

// To a place the file may have to grow to; if there is no room for that, it stays as it was.
static NTSTATUS reach(File *file, u64 offset)
{
    FIL *f = &file->f;
    u64 old = f_size(f);
    if (offset > old) {  // FatFs would take all there is before it finds out, which takes a stick minutes
        const FATFS *fs = f->obj.fs;
        u64 more = (offset - old) / ((u32)fs->csize * SECTOR);
        bool known = fs->free_clst <= fs->n_fatent - 2;
        if (more > (known ? fs->free_clst : fs->n_fatent) || (fs->fs_type != FS_EXFAT && offset >> 32)) return STATUS_DISK_FULL;
    }
    FRESULT r = seek(file, offset);
    if (r != FR_OK || f_tell(f) == offset) return status_of(volume_of(file), r);
    if (f_lseek(f, old) == FR_OK) f_truncate(f);
    return STATUS_DISK_FULL;
}

static NTSTATUS read(void *own, u64 offset, void *buffer, unsigned long length, unsigned long *moved)
{
    File *file = own;
    UINT n = 0;
    FRESULT r = seek(file, offset);
    disk_gather(volume_of(file));
    if (r == FR_OK) r = f_read(&file->f, buffer, length, &n);
    if (!disk_settle() && r == FR_OK) r = FR_DISK_ERR;
    *moved = n;
    return status_of(volume_of(file), r);
}

static NTSTATUS write(void *own, u64 offset, const void *buffer, unsigned long length)
{
    File *file = own;
    u64 old = f_size(&file->f);
    UINT n = 0;
    if (offset + length > old) will_grow(file);
    NTSTATUS status = reach(file, offset);
    if (!NT_SUCCESS(status)) return status;
    disk_gather(volume_of(file));
    FRESULT r = f_write(&file->f, buffer, length, &n);
    if (!disk_settle() && r == FR_OK) r = FR_DISK_ERR;
    if (r != FR_OK || n == length) return status_of(volume_of(file), r);
    if (f_lseek(&file->f, old) == FR_OK) f_truncate(&file->f);  // no room for all of it: as it was
    return STATUS_DISK_FULL;
}

static NTSTATUS resize(void *own, u64 to)
{
    File *file = own;
    u64 old = f_size(&file->f);
    will_grow(file);  // or shrink: the map would be wrong too
    NTSTATUS status = reach(file, to);
    return NT_SUCCESS(status) && to < old ? status_of(volume_of(file), f_truncate(&file->f)) : status;
}

// --- folders --------------------------------------------------------------------

static NTSTATUS list_open(void *own, const char *path, void **list)
{
    DIR *dir = fsd_allocate(sizeof *dir);
    if (!dir) return STATUS_INSUFFICIENT_RESOURCES;
    FRESULT r = f_opendir(dir, path);
    if (r == FR_OK) *list = dir;
    else ExFreePool(dir);
    return status_of(own, r);
}

static NTSTATUS list_next(void *list, FSD_INFO *out)
{
    FRESULT r = f_readdir(list, &info);
    if (r != FR_OK) return status_of((Volume *)((DIR *)list)->obj.fs, r);
    if (!info.fname[0]) return STATUS_NO_MORE_FILES;
    tell(out);
    return STATUS_SUCCESS;
}

static NTSTATUS list_restart(void *list) { return status_of((Volume *)((DIR *)list)->obj.fs, f_readdir(list, NULL)); }
static void list_close(void *list) { ExFreePool(list); }  // FatFs has nothing to close

static const FSD_SYSTEM fatfs = {
    FSD_VERSION, mount, unmount, space, look, place, change, make_folder, delete, rename,
    open, close, size, read, write, resize, sync, list_open, list_next, list_restart, list_close,
};

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *plugin)
{
    if (plugin->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    char *ini = ini_load();
    fat = ini_bool(ini, "FATFSD_FAT", true);
    exfat = ini_bool(ini, "FATFSD_EXFAT", true);
    ini_free(ini);
    return fsd_offer(&fatfs);
}
