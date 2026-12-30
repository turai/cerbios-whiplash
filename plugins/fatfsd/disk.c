// fatfsd: see fatfsd.h. What FatFs calls: the disk, the clock.
#include "fatfsd.h"
#include "diskio.h"

Volume *volumes[FF_VOLUMES];

DSTATUS disk_initialize(BYTE number) { return volumes[number] ? 0 : STA_NOINIT; }
DSTATUS disk_status(BYTE number) { return volumes[number] ? 0 : STA_NOINIT; }
DRESULT disk_ioctl(BYTE number, BYTE command, void *data)  // CTRL_SYNC: nothing is kept back here
{
    (void)number, (void)command, (void)data;
    return RES_OK;
}

/* FatFs ends every transfer with the cluster, and a cluster can be as small as
 * a sector. So while a file is read or written (disk_gather to disk_settle),
 * what it asks for is only noted, and goes in one request as long as the next
 * part continues it, on the disk and in the caller's buffer. FatFs does not
 * look at a file's data; all it does look at goes through its one-sector
 * window, at once. */
static struct { Volume *volume; u8 *buffer; u64 sector; u32 count; bool write; } waiting;

void disk_gather(Volume *v) { waiting.volume = v; }

static bool carry_out(void)
{
    Volume *v = waiting.volume;
    u32 count = waiting.count;
    waiting.count = 0;
    if (!count) return true;
    if (waiting.write) return v->disk->write(v->disk, waiting.buffer, waiting.sector, count);
    if (!v->disk->read(v->disk, waiting.buffer, waiting.sector, count)) return false;
    // A sector that is changed in the window and not written yet. FatFs has copied it already: too early.
    u64 at = v->fs.winsect - waiting.sector;
    if (v->fs.wflag && at < count) fsd_copy_to_reader(waiting.buffer + (u32)at * SECTOR, v->fs.win, SECTOR);
    return true;
}

bool disk_settle(void)
{
    bool good = carry_out();
    waiting.volume = NULL;
    return good;
}

static DRESULT request(BYTE number, u8 *buffer, u64 sector, u32 count, bool write)
{
    Volume *v = volumes[number];
    FSD_DISK *disk = v->disk;
    if (sector >= disk->sectors || count > disk->sectors - sector) return RES_PARERR;
    bool later = waiting.volume == v && buffer != v->fs.win;
    bool goes_on = later && write == waiting.write && sector == waiting.sector + waiting.count && buffer == waiting.buffer + waiting.count * SECTOR;
    bool apart = sector >= waiting.sector + waiting.count || sector + count <= waiting.sector;
    if (waiting.count && (later ? !goes_on : !apart) && !carry_out()) return RES_ERROR;
    if (!later) return (write ? disk->write(disk, buffer, sector, count) : disk->read(disk, buffer, sector, count)) ? RES_OK : RES_ERROR;
    if (!waiting.count) waiting.buffer = buffer, waiting.sector = sector, waiting.write = write;
    waiting.count += count;
    return RES_OK;
}

DRESULT disk_read(BYTE number, BYTE *buffer, LBA_t sector, UINT count) { return request(number, buffer, sector, count, false); }
DRESULT disk_write(BYTE number, const BYTE *buffer, LBA_t sector, UINT count) { return request(number, (u8 *)buffer, sector, count, true); }

// The console's clock as it is (no time zone), as FATX stores it.
DWORD get_fattime(void)
{
    LARGE_INTEGER now;
    TIME_FIELDS t;
    KeQuerySystemTime(&now);
    RtlTimeToTimeFields(&now, &t);
    if (t.Year < 1980) return 1 << 21 | 1 << 16;
    return (DWORD)(t.Year - 1980) << 25 | (DWORD)t.Month << 21 | (DWORD)t.Day << 16 | (DWORD)t.Hour << 11 | (DWORD)t.Minute << 5 |
           (DWORD)t.Second / 2;
}
