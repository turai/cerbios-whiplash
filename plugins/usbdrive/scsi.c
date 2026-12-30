// The stick's side: SCSI commands in USB mass storage's bulk-only wrappers.
#include "usbdrive.h"

#define CBW_SIZE 31
#define CSW_SIZE 13
#define TIMEOUT_MS 5000

static void sleep_ms(u32 ms)
{
    LARGE_INTEGER t = { .QuadPart = -(LONGLONG)ms * 10000 };
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

static u32 big32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static u32 little32(const u8 *p) { return p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static void put_big32(u8 *p, u32 v) { p[0] = (u8)(v >> 24), p[1] = (u8)(v >> 16), p[2] = (u8)(v >> 8), p[3] = (u8)v; }
static void put_little32(u8 *p, u32 v) { p[0] = (u8)v, p[1] = (u8)(v >> 8), p[2] = (u8)(v >> 16), p[3] = (u8)(v >> 24); }

static void clear_halt(Scsi *s, u8 endpoint) { s->usb->usb_control(s->device.id, 0x02, 1, 0, endpoint, 0, NULL); }

// The drive forgets the command it is in (bulk-only transport, 5.3.4).
static void reset_recovery(Scsi *s)
{
    s->usb->usb_control(s->device.id, 0x21, 0xFF, 0, s->device.interface, 0, NULL);
    clear_halt(s, s->device.bulk_in);
    clear_halt(s, s->device.bulk_out);
}

// One command with length bytes of s->buffer. Returns the bytes moved, or -1: it
// failed (with sense when the drive said why).
static int command(Scsi *s, const u8 *cdb, u32 cdb_length, u32 length, bool in, u32 timeout_ms)
{
    if (s->gone) return -1;
    u8 *cbw = s->wrappers, *csw = s->wrappers + 64;
    u32 tag = ++s->tag;
    for (u32 i = 0; i < CBW_SIZE; i++) cbw[i] = 0;
    put_little32(cbw, 0x43425355);  // USBC
    put_little32(cbw + 4, tag);
    put_little32(cbw + 8, length);
    cbw[12] = in ? 0x80 : 0;
    cbw[14] = (u8)cdb_length;
    for (u32 i = 0; i < cdb_length; i++) cbw[15 + i] = cdb[i];
    for (u32 i = 0; i < CSW_SIZE; i++) csw[i] = 0;

    // The command and its data in one go, the status after them: asked for together with
    // the data, xemu's stick never sends it (real ones: not tried; it would save 1 ms).
    USBPAD_BULK pieces[2] = { { cbw, CBW_SIZE, 0, false }, { s->buffer, length, 0, in } }, status = { csw, CSW_SIZE, 0, true };
    int result = USBPAD_USB_OK;
    if (s->apart) {
        result = s->usb->usb_bulk(s->device.id, pieces, 1, timeout_ms);
        if (result == USBPAD_USB_OK && length) result = s->usb->usb_bulk(s->device.id, pieces + 1, 1, timeout_ms);
    } else {
        result = s->usb->usb_bulk(s->device.id, pieces, 2, timeout_ms);
    }
    bool taken = pieces[0].moved == CBW_SIZE;
    if (!taken && result == USBPAD_USB_STALL && !s->apart) {
        note("the drive refused a command: from now on its data is asked for after it");
        s->apart = true;
    }
    // Less data than asked for, or none: the status still comes
    for (int t = 0; t < 2 && taken && !status.moved && result != USBPAD_USB_GONE && result != USBPAD_USB_TIMEOUT; t++) {
        if (result == USBPAD_USB_STALL) clear_halt(s, s->device.bulk_in), clear_halt(s, s->device.bulk_out);
        result = s->usb->usb_bulk(s->device.id, &status, 1, timeout_ms);
    }
    if (result == USBPAD_USB_GONE) {
        s->gone = true;
        return -1;
    }
    if (result != USBPAD_USB_OK || status.moved != CSW_SIZE || little32(csw) != 0x53425355 || little32(csw + 4) != tag || csw[12] > 1) {
        note("command %02x: no status (%u, %u of %u bytes): drive reset", (ULONG)cdb[0], (ULONG)-result, pieces[1].moved, (ULONG)length);
        reset_recovery(s);
        s->sense = s->sense_code = 0;
        return -1;
    }
    if (csw[12] == 0) return (int)pieces[1].moved;
    if (cdb[0] == 0x03) return -1;
    u8 request_sense[6] = { 0x03, 0, 0, 0, 18, 0 };
    s->sense = s->sense_code = 0;
    if (command(s, request_sense, 6, 18, true, timeout_ms) >= 13) s->sense = s->buffer[2] & 0xF, s->sense_code = s->buffer[12];
    return -1;
}

bool scsi_transfer(Scsi *s, u64 sector, u32 count, bool write)
{
    u8 cdb[16] = { 0 };
    u32 length = 10;
    if (sector + count > 0xFFFFFFFFu) {
        cdb[0] = write ? 0x8A : 0x88;
        put_big32(cdb + 2, (u32)(sector >> 32));
        put_big32(cdb + 6, (u32)sector);
        put_big32(cdb + 10, count);
        length = 16;
    } else {
        cdb[0] = write ? 0x2A : 0x28;
        put_big32(cdb + 2, (u32)sector);
        cdb[7] = (u8)(count >> 8), cdb[8] = (u8)count;
    }
    // Asking for the sense takes the buffer, so what was to be written is gone after an
    // error the drive explained: the caller tries again, not this.
    int moved = command(s, cdb, length, count * SECTOR, !write, TIMEOUT_MS);
    if (moved == (int)(count * SECTOR)) return true;
    if (!s->gone) note("%s of %u sectors at %u failed: sense %x/%02x", write ? "write" : "read", (ULONG)count, (ULONG)sector, (ULONG)s->sense, (ULONG)s->sense_code);
    return false;
}

static void trimmed(char *to, const u8 *from, u32 length)
{
    u32 end = 0;
    for (u32 i = 0; i < length; i++) {
        to[i] = from[i] >= ' ' && from[i] < 127 ? (char)from[i] : ' ';
        if (to[i] != ' ') end = i + 1;
    }
    to[end] = 0;
}

bool scsi_start(Scsi *s)
{
    s->gone = false;
    s->tag = 0;
    u8 inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };
    if (command(s, inquiry, 6, 36, true, TIMEOUT_MS) < 32 && command(s, inquiry, 6, 36, true, TIMEOUT_MS) < 32) return false;
    char vendor[9], product[17];
    trimmed(vendor, s->buffer + 8, 8);
    trimmed(product, s->buffer + 16, 16);
    u8 type = s->buffer[0] & 0x1F;
    if (type != 0) {
        note("%s %s: not a disk (type %x)", vendor, product, (ULONG)type);
        return false;
    }
    // Ready? A stick at once or after telling that it is new; a hard disk after spinning up.
    static const u8 test_ready[6] = { 0 };
    bool ready = false;
    u64 start = KeQueryInterruptTime();
    while (!ready && !s->gone && KeQueryInterruptTime() - start < 100000000ull) {
        ready = command(s, test_ready, 6, 0, false, TIMEOUT_MS) >= 0;
        if (!ready && s->sense_code == 0x3A) break;  // a card reader without a card
        if (!ready) sleep_ms(50);
    }
    if (!ready) {
        note("%s %s: not ready (sense %x/%02x)", vendor, product, (ULONG)s->sense, (ULONG)s->sense_code);
        return false;
    }
    static const u8 capacity[10] = { 0x25 };
    if (command(s, capacity, 10, 8, true, TIMEOUT_MS) != 8) return false;
    s->sectors = (u64)big32(s->buffer) + 1;
    u32 size = big32(s->buffer + 4);
    if (s->sectors > 0xFFFFFFFFu) {
        static const u8 capacity16[16] = { 0x9E, 0x10, [13] = 32 };
        if (command(s, capacity16, 16, 32, true, TIMEOUT_MS) < 12) return false;
        s->sectors = ((u64)big32(s->buffer) << 32 | big32(s->buffer + 4)) + 1;
        size = big32(s->buffer + 8);
    }
    note("%s %s: %u MB, sectors of %u, on front port %u", vendor, product, (ULONG)(s->sectors >> 11), (ULONG)size, (ULONG)s->device.front);
    if (size != SECTOR) {
        note("only drives with sectors of 512 bytes work");
        return false;
    }
    return true;
}
