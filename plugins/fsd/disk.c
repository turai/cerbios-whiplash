// fsd: see fsd.h. The disk below a file system: transfers as requests to the
// partition's (or stick's) own driver, and a small cache.
#include "fsd.h"

#define TRANSFER_MOST 65536u  // bytes in one request
#define BLOCK 4096u
#define PER_BLOCK (BLOCK / SECTOR)
#define BLOCKS 16  // the cache: folders, file tables and the ends of files
#define PAGES ((BLOCKS + 1) * BLOCK)

static u8 *pages;  // BLOCKS blocks, then one for buffers no disk can use
/* Small writes to a block that is here wait in it until the request is done
 * (disk_finish): a file system writes the same few places again and again, a
 * new file on NTFS 19 times in 6 blocks. Between requests nothing waits. */
static struct {
    Volume *volume;
    u64 number;
    u32 used, since;  // since: when the first of what waits was written
    u8 waits;         // one bit a sector
} blocks[BLOCKS];
static u32 uses;
_Static_assert(PER_BLOCK == 8, "a bit of `waits` for each sector");

bool disk_start(void)
{
    if (!pages) pages = MmAllocateSystemMemory(PAGES, PAGE_READWRITE);
    return pages != NULL;
}

void disk_stop(void)
{
    if (pages) MmFreeSystemMemory(pages, PAGES);
    pages = NULL;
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
            v->disk.trouble = status;
            return false;
        }
        if (odd && !write) fsd_copy_to_reader(buffer, through, bytes);
        buffer += bytes, sector += n, count -= n;
    }
    return true;
}

static bool settle(u32 i)
{
    if (!blocks[i].waits) return true;
    u32 from = (u32)__builtin_ctz(blocks[i].waits), to = 32 - (u32)__builtin_clz(blocks[i].waits);
    blocks[i].waits = 0;
    bool good = disk_transfer(blocks[i].volume, pages + i * BLOCK + from * SECTOR, blocks[i].number * PER_BLOCK + from, to - from, true);
    if (!good) blocks[i].volume = NULL;  // who knows what is there now
    return good;
}

bool disk_finish(const Volume *v)
{
    bool good = true;
    for (;;) {  // in the order they were first written
        u32 first = BLOCKS;
        for (u32 i = 0; i < BLOCKS; i++)
            if (blocks[i].waits && blocks[i].volume == v && (first == BLOCKS || blocks[i].since < blocks[first].since)) first = i;
        if (first == BLOCKS) return good;
        good &= settle(first);
    }
}

static u32 find(const Volume *v, u64 number)  // BLOCKS: not there
{
    u32 i = 0;
    while (i < BLOCKS && (blocks[i].volume != v || blocks[i].number != number)) i++;
    if (i < BLOCKS) blocks[i].used = ++uses;
    return i;
}

// The block, read if need be; NULL: v->disk.trouble. fresh: it is about to be written as a whole
static u8 *cached(Volume *v, u64 number, bool fresh)
{
    u32 i = find(v, number);
    if (i < BLOCKS) return pages + i * BLOCK;
    i = 0;
    for (u32 k = 0; k < BLOCKS; k++) {
        if (!blocks[k].volume) blocks[k].used = 0;
        if (blocks[k].used < blocks[i].used) i = k;
    }
    if (!settle(i)) return NULL;
    u64 first = number * PER_BLOCK, left = v->all - first;
    blocks[i].volume = NULL;
    if (!fresh && !disk_transfer(v, pages + i * BLOCK, first, left < PER_BLOCK ? (u32)left : PER_BLOCK, false)) return NULL;
    blocks[i].volume = v;
    blocks[i].number = number;
    blocks[i].used = ++uses;
    return pages + i * BLOCK;
}

void disk_forget(const Volume *v)
{
    for (u32 i = 0; i < BLOCKS; i++)
        if (blocks[i].volume == v) blocks[i].volume = NULL, blocks[i].waits = 0;
}

static bool there_is(const FSD_DISK *disk, u64 sector, u32 count) { return sector < disk->sectors && count <= disk->sectors - sector; }
static bool is_small(u64 sector, u32 count) { return count < PER_BLOCK || (count == PER_BLOCK && !((u32)sector % PER_BLOCK)); }
static bool overlaps(u32 i, const Volume *v, u64 sector, u32 count)
{
    u64 first = blocks[i].number * PER_BLOCK;
    return blocks[i].volume == v && first + PER_BLOCK > sector && first < sector + count;
}

static bool disk_read(FSD_DISK *disk, void *buffer, u64 sector, unsigned long count)
{
    Volume *v = CONTAINING_RECORD(disk, Volume, disk);
    u8 *to = buffer;
    if (!there_is(disk, sector, count)) return false;
    sector += v->first;
    if (!is_small(sector, count)) {
        for (u32 i = 0; i < BLOCKS; i++)
            if (overlaps(i, v, sector, count) && !settle(i)) return false;
        return disk_transfer(v, to, sector, count, false);
    }
    while (count) {
        u32 skip = (u32)sector % PER_BLOCK, n = PER_BLOCK - skip < count ? PER_BLOCK - skip : count;
        const u8 *block = cached(v, sector / PER_BLOCK, false);
        if (!block) return false;
        fsd_copy_to_reader(to, block + skip * SECTOR, n * SECTOR);
        to += n * SECTOR, sector += n, count -= n;
    }
    return true;
}

// Whether a small write can wait: all its blocks are here, or it is a whole one.
static bool wait_with(Volume *v, const u8 *from, u64 sector, u32 count)
{
    u64 first = sector / PER_BLOCK, last = (sector + count - 1) / PER_BLOCK;
    if (count == PER_BLOCK && !cached(v, first, true)) return false;
    if (find(v, first) == BLOCKS || find(v, last) == BLOCKS) return false;
    while (count) {
        u32 skip = (u32)sector % PER_BLOCK, n = PER_BLOCK - skip < count ? PER_BLOCK - skip : count, i = find(v, sector / PER_BLOCK);
        copy(pages + i * BLOCK + skip * SECTOR, from, n * SECTOR);
        if (!blocks[i].waits) blocks[i].since = uses;
        blocks[i].waits |= (u8)(((1u << n) - 1) << skip);
        from += n * SECTOR, sector += n, count -= n;
    }
    return true;
}

static bool disk_write(FSD_DISK *disk, const void *buffer, u64 sector, unsigned long count)
{
    Volume *v = CONTAINING_RECORD(disk, Volume, disk);
    if (!there_is(disk, sector, count)) return false;
    sector += v->first;
    v->written = KeQueryInterruptTime();
    if (!disk->in_order && is_small(sector, count) && wait_with(v, buffer, sector, count)) return true;
    bool good = disk_transfer(v, (u8 *)buffer, sector, count, true);
    for (u32 i = 0; i < BLOCKS; i++) {
        if (!overlaps(i, v, sector, count)) continue;
        if (!good) {  // who knows what is there now
            if (settle(i)) blocks[i].volume = NULL;
            continue;
        }
        u64 first = blocks[i].number * PER_BLOCK, from = first > sector ? first : sector, to = first + PER_BLOCK < sector + count ? first + PER_BLOCK : sector + count;
        copy(pages + i * BLOCK + (u32)(from - first) * SECTOR, (const u8 *)buffer + (u32)(from - sector) * SECTOR, (u32)(to - from) * SECTOR);
        blocks[i].waits &= (u8)~(((1u << (u32)(to - from)) - 1) << (u32)(from - first));
    }
    return good;
}

static u32 u32_at(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static u64 u64_at(const u8 *p) { return (u64)u32_at(p + 4) << 32 | u32_at(p); }

bool disk_part(Volume *v, u32 number)
{
    v->disk.read = disk_read;
    v->disk.write = disk_write;
    v->disk.in_order = false;
    v->first = 0;
    v->disk.sectors = v->all;
    if (!number) return true;
    const u8 *block = cached(v, 0, false), *entry = block + 446 + 16 * (number - 1);
    if (!block || block[510] != 0x55 || block[511] != 0xAA) return false;
    u64 first, count;
    if (block[446 + 4] == 0xEE) {  // GPT: the table is another one
        static const char magic[8] = "EFI PART";
        const u8 *header = block + SECTOR;
        for (u32 i = 0; i < 8; i++) if (header[i] != (u8)magic[i]) return false;
        u32 size = u32_at(header + 84);
        if (number > u32_at(header + 80) || size < 128 || size > 1024) return false;
        u64 at = u64_at(header + 72) * SECTOR + (number - 1) * size;
        if (at / SECTOR >= v->all || (u32)at % BLOCK + size > BLOCK || !(block = cached(v, at / BLOCK, false))) return false;
        entry = block + (u32)at % BLOCK;
        if (!u64_at(entry) && !u64_at(entry + 8)) return false;
        first = u64_at(entry + 32), count = u64_at(entry + 40) + 1 - first;
    } else {
        if (number > 4 || entry[0] & 0x7F || !entry[4]) return false;
        first = u32_at(entry + 8), count = u32_at(entry + 12);
    }
    if (!first || !count || first >= v->all || count > v->all - first) return false;
    v->first = first;
    v->disk.sectors = count;
    return true;
}
