// fatfsd: see fatfsd.h. The disk below FatFs: transfers as requests to the
// partition's (or stick's) own driver, a small cache, the clock.
#include "fatfsd.h"
#include "diskio.h"

Volume *volumes[FF_VOLUMES];

#define TRANSFER_MOST 65536u  // bytes in one request
#define BLOCK 4096u
#define PER_BLOCK (BLOCK / SECTOR)
#define BLOCKS 16  // the cache: folders, file tables and the ends of files; written through

static u8 *pages;  // BLOCKS blocks, then one for buffers no disk can use
static struct { const Volume *volume; u64 number; u32 used; } blocks[BLOCKS];
static u32 uses;

bool disk_start(void)
{
    if (!pages) pages = MmAllocateSystemMemory((BLOCKS + 1) * BLOCK, PAGE_READWRITE);
    return pages != NULL;
}

/* A reader's page may be mapped read-only (the disc file system's cache, when an
 * ISO lies on the volume), which disks fill by DMA: a copy needs write
 * protection lifted, with interrupts off meanwhile (as netiso's copy_to_reader). */
static void copy_to_reader(u8 *to, const u8 *from, u32 bytes)
{
    u32 flags, cr0;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(flags));
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0 & ~0x10000u));
    __asm__ volatile("cld; rep movsb" : "+D"(to), "+S"(from), "+c"(bytes)::"memory");
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0));
    __asm__ volatile("push %0; popf" ::"r"(flags) : "cc");
}

static void copy(u8 *to, const u8 *from, u32 bytes)
{
    __asm__ volatile("cld; rep movsb" : "+D"(to), "+S"(from), "+c"(bytes)::"memory");
}

bool disk_transfer(Volume *v, u8 *buffer, u64 sector, u32 count, bool write)
{
    while (count) {
        bool odd = (u32)buffer & 1;  // the IDE driver refuses it
        u32 most = (odd ? BLOCK : TRANSFER_MOST) / SECTOR, n = count < most ? count : most, bytes = n * SECTOR;
        u8 *through = odd ? pages + BLOCKS * BLOCK : buffer;
        LARGE_INTEGER offset = { .QuadPart = (LONGLONG)(sector * SECTOR) };
        if (odd && write) copy(through, buffer, bytes);
        NTSTATUS status = IoSynchronousFsdRequest(write ? MAJOR_WRITE : MAJOR_READ, v->target, through, bytes, &offset);
        if (!NT_SUCCESS(status)) {
            v->trouble = status;
            return false;
        }
        if (odd && !write) copy_to_reader(buffer, through, bytes);
        buffer += bytes, sector += n, count -= n;
    }
    return true;
}

static u8 *cached(Volume *v, u64 number)
{
    u32 oldest = 0;
    for (u32 i = 0; i < BLOCKS; i++) {
        if (blocks[i].volume == v && blocks[i].number == number) {
            blocks[i].used = ++uses;
            return pages + i * BLOCK;
        }
        if (!blocks[i].volume) blocks[i].used = 0;
        if (blocks[i].used < blocks[oldest].used) oldest = i;
    }
    u64 first = number * PER_BLOCK, left = v->sectors - first;
    blocks[oldest].volume = NULL;
    if (!disk_transfer(v, pages + oldest * BLOCK, first, left < PER_BLOCK ? (u32)left : PER_BLOCK, false)) return NULL;
    blocks[oldest].volume = v;
    blocks[oldest].number = number;
    blocks[oldest].used = ++uses;
    return pages + oldest * BLOCK;
}

void disk_forget(const Volume *v)
{
    for (u32 i = 0; i < BLOCKS; i++)
        if (blocks[i].volume == v) blocks[i].volume = NULL;
}

// --- what FatFs calls -----------------------------------------------------------

DSTATUS disk_initialize(BYTE number) { return volumes[number] ? 0 : STA_NOINIT; }
DSTATUS disk_status(BYTE number) { return volumes[number] ? 0 : STA_NOINIT; }
DRESULT disk_ioctl(BYTE number, BYTE command, void *data)  // CTRL_SYNC: nothing is kept back here
{
    (void)number, (void)command, (void)data;
    return RES_OK;
}

static bool read_now(Volume *v, u8 *buffer, u64 sector, u32 count)
{
    if (count >= PER_BLOCK) return disk_transfer(v, buffer, sector, count, false);
    while (count) {
        u32 skip = (u32)sector % PER_BLOCK, n = PER_BLOCK - skip < count ? PER_BLOCK - skip : count;
        const u8 *block = cached(v, sector / PER_BLOCK);
        if (!block) return false;
        copy_to_reader(buffer, block + skip * SECTOR, n * SECTOR);
        buffer += n * SECTOR, sector += n, count -= n;
    }
    return true;
}

static bool write_now(Volume *v, const u8 *buffer, u64 sector, u32 count)
{
    bool good = disk_transfer(v, (u8 *)buffer, sector, count, true);
    for (u32 i = 0; i < BLOCKS; i++) {
        u64 first = blocks[i].number * PER_BLOCK;
        if (blocks[i].volume != v || first + PER_BLOCK <= sector || first >= sector + count) continue;
        if (!good) {  // who knows what is there now
            blocks[i].volume = NULL;
            continue;
        }
        u64 from = first > sector ? first : sector, to = first + PER_BLOCK < sector + count ? first + PER_BLOCK : sector + count;
        copy(pages + i * BLOCK + (u32)(from - first) * SECTOR, buffer + (u32)(from - sector) * SECTOR, (u32)(to - from) * SECTOR);
    }
    return good;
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
    if (waiting.write) return write_now(v, waiting.buffer, waiting.sector, count);
    if (!read_now(v, waiting.buffer, waiting.sector, count)) return false;
    // A sector that is changed in the window and not written yet. FatFs has copied it already: too early.
    u64 at = v->fs.winsect - waiting.sector;
    if (v->fs.wflag && at < count) copy_to_reader(waiting.buffer + (u32)at * SECTOR, v->fs.win, SECTOR);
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
    if (sector >= v->sectors || count > v->sectors - sector) return RES_PARERR;
    bool later = waiting.volume == v && buffer != v->fs.win;
    bool goes_on = later && write == waiting.write && sector == waiting.sector + waiting.count && buffer == waiting.buffer + waiting.count * SECTOR;
    bool apart = sector >= waiting.sector + waiting.count || sector + count <= waiting.sector;
    if (waiting.count && (later ? !goes_on : !apart) && !carry_out()) return RES_ERROR;
    if (!later) return (write ? write_now(v, buffer, sector, count) : read_now(v, buffer, sector, count)) ? RES_OK : RES_ERROR;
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
