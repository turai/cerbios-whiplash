// ntfsd: see ntfsd.h. The library's device: bytes at any place, on fsd's sectors.
#include "ntfsd.h"
#include "library.h"

static Byte part[FSD_SECTOR];  // for the ends that are no whole sector

static s64 move(struct ntfs_device *device, Byte *buffer, s64 count, s64 offset, bool write)
{
    FSD_DISK *disk = device->d_private;
    s64 left = count;
    while (left) {
        u64 sector = (u64)offset / FSD_SECTOR;
        u32 skip = (u32)offset % FSD_SECTOR, n = left >> 30 ? 1u << 30 : (u32)left;
        bool good;
        if (skip || n < FSD_SECTOR) {
            if (n > FSD_SECTOR - skip) n = FSD_SECTOR - skip;
            good = disk->read(disk, part, sector, 1);
            if (good && !write) fsd_copy_to_reader(buffer, part + skip, n);
            if (good && write) {
                memcpy(part + skip, buffer, n);
                good = disk->write(disk, part, sector, 1);
            }
        } else {
            n &= ~(FSD_SECTOR - 1);
            good = write ? disk->write(disk, buffer, sector, n / FSD_SECTOR) : disk->read(disk, buffer, sector, n / FSD_SECTOR);
        }
        if (!good) {
            errno = EIO;
            return left < count ? count - left : -1;
        }
        buffer += n, offset += n, left -= n;
    }
    return count;
}

static s64 pread(struct ntfs_device *device, void *buffer, s64 count, s64 offset) { return move(device, buffer, count, offset, false); }
static s64 pwrite(struct ntfs_device *device, const void *buffer, s64 count, s64 offset) { return move(device, (Byte *)buffer, count, offset, true); }

static int open(struct ntfs_device *device, int flags)
{
    (void)flags;
    NDevSetOpen(device);
    return 0;
}
static int close(struct ntfs_device *device)
{
    NDevClearOpen(device);
    return 0;
}
// Only asked about the last sector: whether the volume is all there.
static s64 seek(struct ntfs_device *device, s64 offset, int from)
{
    if ((u64)offset / FSD_SECTOR < ((FSD_DISK *)device->d_private)->sectors) return offset;
    errno = EINVAL;
    return -1;
}
static int sync(struct ntfs_device *device)
{
    NDevClearDirty(device);  // nothing is kept back in fsd
    return 0;
}

struct ntfs_device *disk_device(FSD_DISK *disk)
{
    static struct ntfs_device_operations operations = { .open = open, .close = close, .seek = seek, .pread = pread, .pwrite = pwrite, .sync = sync };
    return ntfs_device_alloc("", 0, &operations, disk);
}
