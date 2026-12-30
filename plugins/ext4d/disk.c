// ext4d: see ext4d.h. The library's device, on fsd's sectors.
#include "ext4d.h"

/* Small writes that lie side by side become one. A change goes to the journal
 * a block at a time: first its content, then the block in front that lists it,
 * last the one behind that makes it valid. */
#define BEFORE 8u  // sectors kept free in front

static bool makes_valid(const void *block)
{
    static const Byte mark[8] = { 0xC0, 0x3B, 0x39, 0x98, 0, 0, 0, JBD_COMMIT_BLOCK };
    return !memcmp(block, mark, sizeof mark);
}

bool disk_settle(Disk *d)
{
    unsigned count = d->count;
    d->count = 0;
    if (count && !d->disk->write(d->disk, d->gathered + d->start * FSD_SECTOR, d->first, count)) d->failed = true;
    return !d->failed;
}

static int write(struct ext4_blockdev *device, const void *buffer, uint64_t sector, uint32_t count)
{
    Disk *d = CONTAINING_RECORD(device, Disk, device);
    bool behind = d->count && sector == d->first + d->count && d->start + d->count + count <= ROOM;
    bool before = d->count && sector + count == d->first && count <= d->start;
    if (d->failed) return EIO;
    if (d->count && sector == d->first && count == d->count) {  // the journal's superblock, once for every change that is done
        memcpy(d->gathered + d->start * FSD_SECTOR, buffer, count * FSD_SECTOR);
        return EOK;
    }
    // A disk may do the parts of one write in any order; without checksums nobody would notice
    if (behind && !d->checked && makes_valid(buffer)) behind = false;
    if (!behind && !before) {
        if (!disk_settle(d)) return EIO;
        if (!d->gathered || count > ROOM / 2) return d->disk->write(d->disk, buffer, sector, count) ? EOK : EIO;
        d->first = sector;
        d->start = BEFORE;
    }
    if (before) d->first -= count, d->start -= count;
    memcpy(d->gathered + (before ? d->start : d->start + d->count) * FSD_SECTOR, buffer, count * FSD_SECTOR);
    d->count += count;
    return EOK;
}

static int read(struct ext4_blockdev *device, void *buffer, uint64_t sector, uint32_t count)
{
    Disk *d = CONTAINING_RECORD(device, Disk, device);
    if (d->count && sector < d->first + d->count && d->first < sector + count && !disk_settle(d)) return EIO;
    return d->disk->read(d->disk, buffer, sector, count) ? EOK : EIO;
}

static int nothing(struct ext4_blockdev *device)
{
    (void)device;
    return EOK;
}

void disk_open(Disk *d, FSD_DISK *disk)
{
    d->disk = disk;
    d->calls = (struct ext4_blockdev_iface){ .open = nothing, .close = nothing, .bread = read, .bwrite = write,
                                             .ph_bsize = FSD_SECTOR, .ph_bcnt = disk->sectors, .ph_bbuf = d->part };
    d->device = (struct ext4_blockdev){ .bdif = &d->calls, .part_size = disk->sectors * FSD_SECTOR };
}

bool disk_gather(Disk *d, bool on)
{
    if (on) {
        if (!d->gathered) d->gathered = malloc(ROOM * FSD_SECTOR);  // without it all goes to the disk one by one
        return true;
    }
    bool good = disk_settle(d);
    free(d->gathered);
    d->gathered = NULL;
    return good;
}

bool disk_bytes(Disk *d, u64 at, Byte *to, unsigned count)
{
    while (count) {
        u64 sector = at / FSD_SECTOR;
        unsigned skip = (unsigned)at % FSD_SECTOR, n = count & ~(FSD_SECTOR - 1);
        if (skip || !n) {
            n = FSD_SECTOR - skip < count ? FSD_SECTOR - skip : count;
            if (read(&d->device, d->own_part, sector, 1) != EOK) return false;
            fsd_copy_to_reader(to, d->own_part + skip, n);
        } else if (read(&d->device, to, sector, n / FSD_SECTOR) != EOK) {
            return false;
        }
        at += n, to += n, count -= n;
    }
    return true;
}
