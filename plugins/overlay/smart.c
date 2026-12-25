// smart.c: what the hard disk or SSD records about itself (SMART), for the
// SYSTEM tab. Read while the menu runs without holding it up: a command goes
// out, a later poll finds its answer.
//
// Only ever these commands: EC (identify) and B0 with D0 (read data), D8
// (enable) and DA (return status). The same door also passes on commands that
// write, lock or erase the disk.
//
// Which field is which is smartmontools' drivedb.h. How long an SSD lasts and
// how much was written to it, every maker tells in its own way; the rules here
// were checked against the 38,500 reports of github.com/linuxhw/SMART that
// have attributes.
#include "overlay.h"

#define SECTOR 512
#define NAME 56  // "model|firmware"

// --- the values out of the disk's two sectors ---------------------------------

static u32 word(const u8 *identify, u32 n) { return identify[2 * n] | identify[2 * n + 1] << 8; }

// Attributes: 12 bytes each: id, flags (2), value (100 or so when new, falls),
// worst value, raw (6), reserved.
#define VALUE_AT 3
#define RAW_AT 5
static const u8 *attribute(const u8 *data, u32 id)
{
    for (const u8 *a = data + 2; id && a < data + 2 + 30 * 12; a += 12)  // (0: an empty place)
        if (*a == id) return a;
    return NULL;
}

static u32 raw16(const u8 *a, u32 at) { return a[RAW_AT + at] | a[RAW_AT + at + 1] << 8; }
static u32 raw32(const u8 *a) { return raw16(a, 0) | raw16(a, 2) << 16; }

// The words' text, two letters swapped, without the spaces around it.
static u32 text(char *to, const u8 *identify, u32 first, u32 last)
{
    u32 n = 0, end = 0;
    for (u32 i = 2 * first; i < 2 * last + 2; i++) {
        char c = (char)identify[i ^ 1];
        if (c <= ' ' && !n) continue;
        to[n++] = c < ' ' ? ' ' : c;
        if (c > ' ') end = n;
    }
    return end;
}

static void disk_name(const u8 *identify, char name[NAME])
{
    u32 n = text(name, identify, 27, 46);
    name[n++] = '|';
    n += text(name + n, identify, 23, 26);
    name[n] = 0;
}

// Patterns: ? any character, * any number of them, [A-CX] one of these.
static bool like(const char *s, const char *p)
{
    for (; *p; p++, s++) {
        if (*p == '*') {
            do
                if (like(s, p + 1)) return true;
            while (*s++);
            return false;
        }
        if (!*s) return false;
        if (*p == '[') {
            bool found = false;
            for (p++; *p != ']'; p++) {
                if (p[1] == '-') found |= *s >= p[0] && *s <= p[2], p += 2;
                else found |= *s == *p;
            }
            if (!found) return false;
        } else if (*p != '?' && *p != *s) {
            return false;
        }
    }
    return !*s;
}

// Hard disks that count their hours in something else; the first match counts.
enum { HOURS, MINUTES, HALF_MINUTES, SECONDS, MAXTOR, TOSHIBA };
static const struct { const char *disk; u8 unit; } clocks[] = {
    { "Maxtor 6[GHV]*", HOURS },
    { "Maxtor 7[HV]*", HOURS },
    { "Maxtor *", MAXTOR },
    { "TOSHIBA MK*", TOSHIBA },
    { "SAMSUNG SP*|UZ*", HOURS },
    { "SAMSUNG SP*|WA*", HOURS },
    { "SAMSUNG SP16?3*", HOURS },
    { "SAMSUNG SP2[05]?4*", HOURS },
    { "SAMSUNG SP*-3[5-9]", HOURS },
    { "SAMSUNG SP*-[45]?", HOURS },
    { "SAMSUNG S[PV]*", HALF_MINUTES },
    { "SAMSUNG MP0*", HALF_MINUTES },
    { "SAMSUNG HM0[468]0[HIJ]*", HALF_MINUTES },
    { "SAMSUNG HM1[026]0[IJ]*", HALF_MINUTES },
    { "FUJITSU MH[G-V]2*", SECONDS },
    { "FUJITSU MP[A-G]3*", SECONDS },
    { "FUJITSU MHZ2??0BJ*", MINUTES },
    { "HITACHI_DK*", MINUTES },
    { "DK[12]*", MINUTES },
    { "HT[AC]42*", MINUTES },
    { "HGST HEJ42*", SECONDS },
};
#define MOST_HOURS 200000  // 22 years: more is another unit

static u32 power_on_hours(const char *name, const u8 *a, bool ssd)
{
    u32 raw = raw32(a), hours = raw & 0xFFFFFF, value = a[VALUE_AT];
    if (ssd) {
        if (hours >= 894794 && like(name, "INTEL*")) hours -= 894794;  // the 330, 335 and 520 start there
        return hours > MOST_HOURS ? SMART_NONE : hours;
    }
    u32 unit = HOURS, about;
    for (u32 i = 0; i < sizeof clocks / sizeof *clocks; i++)
        if (like(name, clocks[i].disk)) {
            unit = clocks[i].unit;
            break;
        }
    switch (unit) {
    case MINUTES: hours = raw / 60; break;
    case HALF_MINUTES: hours = raw / 120; break;
    case SECONDS: hours = raw / 3600; break;
    case MAXTOR:
        // The minutes start over after 65,535. The value falls from 253 to 0
        // in ten years (10387 minutes: half a step), which tells how often.
        about = value > 253 ? 0 : (2 * (253 - value) + 1) * 10387 + 32768;
        if (raw < 65536 && about > raw) raw += (about - raw) & ~65535u;
        hours = raw / 60;
        break;
    case TOSHIBA:
        // Hours, minutes or seconds, by firmware. The value tells: it falls by
        // one every 400 hours or so, down to 1.
        about = value > 100 ? 500 : value < 2 ? MOST_HOURS : (101 - value) * 500;
        hours = raw > about * 60 ? raw / 3600 : raw > about ? raw / 60 : raw;
        break;
    }
    if (hours > MOST_HOURS) hours /= like(name, "SAMSUNG*") ? 120 : 60;
    return hours > MOST_HOURS ? SMART_NONE : hours;
}

static u32 temperature(const char *name, const u8 *data)
{
    static const u8 ids[] = { 194, 190 };
    if (like(name, "Maxtor 2B0*") || like(name, "Maxtor 4[DG]*")) return SMART_NONE;
    for (u32 i = 0; i < 2; i++) {
        const u8 *a = attribute(data, ids[i]);
        if (!a) continue;
        u32 celsius = like(name, "SAMSUNG SV[01][24]0[24]H*") ? (raw16(a, 0) + 5) / 10 : a[RAW_AT];
        if (celsius > 0 && celsius < 128) return celsius;
    }
    return SMART_NONE;
}

// An SSD's controller shows in which attributes it has. Its rule: where the
// percentage left is and in which form, and what counts the data written.
enum {
    NO_LIFE,
    VALUE_LEFT,     // the value is the percentage left
    RAW_LEFT,       // the raw number is
    RAW_USED,       // the raw number is the percentage used
    OVER_100,       // the value is 100 more than the percentage left
    SANDISK_USED,   // the raw number is, in one of three ways
    PLANNED,        // the raw number is the percentage left, or stays at 0 or 100
};
enum { SECTORS = 0, MB = 11, MB16 = 15, MB32 = 16, GB = 21, GB1000 = 255 };  // sectors in a count: 2 to the power of
typedef struct Rule {
    u8 has[4], lacks;    // attributes (0: none)
    u8 life, form;
    u8 written, unit;
    u8 erased, smaller;  // average erase count; the unit if that is too low for the first one
    const char *disk;    // only these; NULL: any
} Rule;
static const Rule rules[] = {  // the first match counts
    { { 225, 233, 173, 194 }, 0, 233, VALUE_LEFT, 225, GB, 0, 0, "INTEL*L|*" },  // Intel made for Lenovo
    { { 225, 232, 233 }, 0, 233, VALUE_LEFT, 225, MB32 },            // Intel
    { { 177, 241 }, 238, 0, NO_LIFE, 241, MB32, 0, 0, "LITEON*" },   // (their 177 stays at 100)
    { { 178, 230, 241 }, 0, 0, NO_LIFE, 241, MB32, 0, 0, "LITEON*" },
    { { 177, 241 }, 238, 0, NO_LIFE, 241, MB32, 0, 0, "PLEXTOR*" },
    { { 160, 161, 169 }, 0, 169, PLANNED, 241, MB32 },               // Silicon Motion: most no-name SSDs
    { { 160, 161, 164 }, 0, 0, NO_LIFE, 241, MB32 },
    { { 218, 231 }, 0, 231, RAW_LEFT, 241, GB, 173, MB },            // Phison: Kingston A400, PNY, Patriot, Seagate
    { { 168, 173, 218 }, 0, 0, NO_LIFE, 241, GB, 173, MB },
    { { 201, 204, 231, 250 }, 0, 231, RAW_USED, 241, GB },           // LAMD: SK hynix SC300, HyperX Predator
    { { 100, 101, 231 }, 0, 231, VALUE_LEFT, 241, GB },              // Kingston UV400, UV500
    { { 163, 164, 231 }, 0, 231, RAW_LEFT, 241, SECTORS },           // Apacer
    { { 168, 169, 231 }, 230, 231, VALUE_LEFT, 241, GB, 173, SECTORS },  // Maxio: Netac, KingSpec, Lexar
    { { 174, 231, 241 }, 171, 231, VALUE_LEFT, 241, MB, 0, 0, "ADATA SP920*" },
    { { 231, 233, 234, 241 }, 0, 231, VALUE_LEFT, 241, GB },         // SandForce
    { { 177, 179, 230, 241 }, 0, 230, SANDISK_USED, 241, SECTORS },  // SanDisk X300 to X600 made for Dell
    { { 230, 232 }, 0, 0, NO_LIFE, 241, SECTORS, 0, 0, "SanDisk*SSD P4*" },
    { { 230, 232 }, 231, 230, SANDISK_USED, 241, GB },               // SanDisk, WD Green and Blue
    { { 230, 234 }, 231, 230, SANDISK_USED, 241, SECTORS, 0, 0, "SanDisk*" },
    { { 173, 176, 230, 243 }, 0, 173, VALUE_LEFT, 241, MB16 },       // SanDisk made for HP
    { { 173, 196, 230, 244 }, 0, 230, SANDISK_USED },
    { { 171, 177, 204, 212 }, 0, 177, VALUE_LEFT, 241, GB1000 },     // SK hynix
    { { 177, 204, 212 }, 0, 177, VALUE_LEFT, 241, SECTORS },
    { { 212, 233, 249 }, 0, 233, VALUE_LEFT, 241, GB1000 },
    { { 177, 179, 235 }, 0, 177, VALUE_LEFT, 241, SECTORS },         // Samsung
    { { 173, 175, 177, 238 }, 0, 238, VALUE_LEFT, 241, MB32 },       // made for Dell: Toshiba
    { { 177, 179, 238 }, 178, 238, VALUE_LEFT, 241, GB },            // SanDisk Z400s
    { { 177, 179, 238 }, 0, 238, VALUE_LEFT, 241, MB32, 177, SECTORS },
    { { 175, 177, 195, 241 }, 0, 177, RAW_USED, 241, SECTORS, 0, 0, "SanDisk*" },  // X110
    { { 175, 177, 195, 241 }, 0, 177, VALUE_LEFT, 241, SECTORS },    // Samsung PM830, PM851
    { { 202, 246 }, 0, 202, VALUE_LEFT, 246, SECTORS },              // Micron, Crucial
    { { 172, 202, 206 }, 0, 202, VALUE_LEFT },
    { { 173, 187, 233, 249 }, 0, 233, VALUE_LEFT, 241, GB },         // made for Lenovo
    { { 173, 176, 240, 243 }, 0, 173, VALUE_LEFT, 241, SECTORS },    // made for HP: Micron
    { { 173, 176, 181, 243 }, 0, 173, VALUE_LEFT, 241, MB16 },
    { { 173, 176, 184, 243 }, 0, 173, VALUE_LEFT, 241, MB32 },
    { { 173, 176, 183, 243 }, 0, 0, NO_LIFE, 241, GB, 173, MB16 },   // HP S700
    { { 161, 162, 164, 169 }, 0, 169, RAW_LEFT, 241, GB },           // Realtek: ADATA SU630 to SU655
    { { 168, 169, 173, 192 }, 171, 173, OVER_100, 241, MB32 },       // Toshiba: OCZ Trion, TR200, Kioxia Exceria
    { { 208, 210, 224, 233 }, 0, 233, VALUE_LEFT, 241, GB },         // OCZ Vector, ARC 100
    { { 3, 4, 232, 233 }, 0, 233, VALUE_LEFT, 232, SECTORS },        // OCZ Vertex 4
    { { 161, 164, 166, 177 }, 0, 0, NO_LIFE, 241, GB },
    { { 161, 163, 166, 172 }, 0, 0, NO_LIFE, 241, GB },              // KingFast
    { { 164, 165, 166, 167 }, 0, 0, NO_LIFE, 241, GB, 167, MB32 },   // Lexar NS100
    { { 206, 207, 208, 241 }, 0, 0, NO_LIFE, 241, GB },              // Fanxiang S101
};

static bool fits(const Rule *rule, const char *name, const u8 *data)
{
    for (u32 i = 0; i < 4; i++)
        if (rule->has[i] && !attribute(data, rule->has[i])) return false;
    if (rule->lacks && attribute(data, rule->lacks)) return false;
    return !rule->disk || like(name, rule->disk);
}

static u32 life_left(const char *name, const u8 *data, const u8 *a, u32 form)
{
    u32 value = a[VALUE_AT], raw = a[RAW_AT], left = SMART_NONE;
    u32 low = raw16(a, 0), middle = raw16(a, 2), high = raw16(a, 4);
    const u8 *erased, *planned;
    switch (form) {
    case VALUE_LEFT: return value <= 100 ? value : SMART_NONE;
    case RAW_LEFT: return raw <= 100 ? raw : SMART_NONE;
    case RAW_USED: left = 100 - raw; break;
    case OVER_100: return value >= 100 && value <= 200 ? value - 100 : SMART_NONE;
    case SANDISK_USED:
        // The oldest count hundredths, the next ones whole percents in byte 1,
        // the newest have two percentages: the one in byte 3 is it.
        if (!middle && !high && attribute(data, 234)) left = 100 - low / 100;
        else left = 100 - ((!middle && !high) || middle == high ? low : middle) / 256;
        break;
    case PLANNED:
        // At 0 or 100 the erase counts have to tell: average and planned.
        if (raw % 100) return raw < 100 ? raw : SMART_NONE;
        erased = attribute(data, 167), planned = attribute(data, 168);
        if (!erased || raw32(erased) > 65535) return SMART_NONE;
        low = raw32(erased);
        high = planned ? raw32(planned) : like(name, "ADATA S[UX]9*") ? 3000 : 1500;
        if (high >= 500 && high <= 20000) left = 100 - 100 * low / high;
        else if (high || low < 50) return raw ? raw : SMART_NONE;  // (Realtek has the highest count there)
        else return SMART_NONE;
        break;
    default: return SMART_NONE;
    }
    return (int)left < 0 ? 0 : left;  // more than planned
}

// Data written in GB (10^9 bytes, 1953125 sectors), from a count of 2^unit sectors.
static u32 gigabytes(const u8 *a, u32 unit)
{
    u32 high = raw16(a, 4), low = raw32(a);
    if (unit == GB1000) return high ? SMART_NONE : low;
    if (unit) high = high ? ~0u : low >> (32 - unit), low <<= unit;
    if (high >= 1953125) return SMART_NONE;  // (the quotient has to fit)
    u32 rest;
    __asm__("divl %4" : "=a"(low), "=d"(rest) : "a"(low), "d"(high), "rm"(1953125u));
    (void)rest;
    return low;
}

// An SSD's percentage left and data written, SMART_NONE where not known.
static void ssd_values(const char *name, const u8 *identify, const u8 *data, Smart *s)
{
    const Rule *rule = rules, *end = rules + sizeof rules / sizeof *rules;
    while (rule < end && !fits(rule, name, data)) rule++;
    if (rule == end) return;
    const u8 *life = attribute(data, rule->life), *written = attribute(data, rule->written);
    if (life) s->life = life_left(name, data, life, rule->form);
    if (!written) return;
    // The size in GB, rounded up; small disks may have it in the old field only.
    u32 size = (word(identify, 101) >> 5 | word(identify, 102) << 11) + 1;
    if (size == 1) size += word(identify, 61) >> 5;
    // Flash cannot take in much more than it was erased for: three times is
    // rare, 16 times impossible. That tells the unit.
    const u8 *erased = attribute(data, rule->erased);
    u32 most = 30000, times = rule->unit - rule->smaller < 8 ? 3 : 16;
    if (erased) most = raw16(erased, 0) ? (raw16(erased, 0) + 1) * times : 1500;  // (0: new, or not counted)
    s->written = gigabytes(written, rule->unit);
    if (s->written > size * most) s->written = gigabytes(written, rule->smaller);
    if (s->written > size * most) s->written = SMART_NONE;
}

static const Smart nothing = { false,      SMART_NONE, SMART_NONE, SMART_NONE, SMART_NONE,
                               SMART_NONE, SMART_NONE, SMART_NONE, SMART_NONE };

static void decode(const u8 *identify, const u8 *data, Smart *s)
{
    char name[NAME];
    disk_name(identify, name);
    *s = nothing;
    s->ssd = word(identify, 217) == 1 || like(name, "*SSD*");
    s->celsius = temperature(name, data);
    const u8 *a = attribute(data, 9);
    if (a) s->hours = power_on_hours(name, a, s->ssd);
    a = attribute(data, 12);
    if (a && raw32(a) <= 0xFFFFFF) s->cycles = raw32(a);
    a = attribute(data, 5);
    // (some SSDs have a percentage there, 100 when new, or no count at all)
    if (a && !s->ssd) s->bad = raw16(a, 0);
    else if (a && raw32(a) < 10000000 && !(raw32(a) == 100 && a[VALUE_AT] == 100)) s->bad = raw32(a);
    // Phison has 170 instead: the ones found later, and below them the factory's.
    if (!a && attribute(data, 218) && (a = attribute(data, 170))) s->bad = raw16(a, 4);
    a = attribute(data, 197);
    if (a && !s->ssd && raw32(a) < 65536) s->pending = raw32(a);  // SSDs keep other things there
    if (s->ssd) ssd_values(name, identify, data, s);
}

// --- reading them -------------------------------------------------------------

#define IOCTL_IDE_PASS_THROUGH 0x4D028  // one command, at most one sector of data
typedef struct Registers {  // the disk's: for the command, then its answer
    u8 feature, count, number, low, high, drive, command, out;  // command: afterwards the status
    u32 length;
    void *data;
} Registers;
#define FAILED 0x81  // status bits: error, busy
#define DATA 0x08

enum { REST, IDENTIFY, READ, ENABLE, READ_AGAIN, HEALTH, NEVER };
static u32 step;
// The disk writes to these even if the menu closed in the meantime.
static volatile IO_STATUS_BLOCK io;
static Registers registers;
static u8 identity[SECTOR], attributes[SECTOR];
static HANDLE disk;
static Smart values;
static bool known;
static u32 read_at;
#define AGAIN 572  // a minute, in 2^20 * 100 ns

static const char whole_disk[] = "\\Device\\Harddisk0\\Partition0";

static bool open_disk(void)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES a;
    IO_STATUS_BLOCK opened;
    RtlInitAnsiString(&name, whole_disk);
    InitializeObjectAttributes(&a, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    // Neither to read nor to write it: in nobody's way. Not synchronous: calls do not wait.
    return NT_SUCCESS(NtOpenFile(&disk, SYNCHRONIZE, &a, &opened, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_NON_DIRECTORY_FILE));
}

static bool send(u32 to, u8 command, u8 feature, void *data)
{
    registers = (Registers){ feature, 1, 0, 0x4F, 0xC2, 0xA0, command, 0, data ? SECTOR : 0, data };
    step = to;
    io.Status = STATUS_PENDING;
    NTSTATUS status = NtDeviceIoControlFile(disk, NULL, NULL, NULL, (PIO_STATUS_BLOCK)&io, IOCTL_IDE_PASS_THROUGH, &registers,
                                            sizeof registers, &registers, sizeof registers);
    if (!NT_SUCCESS(status)) io.Status = status;  // not sent, so no answer comes
    return false;
}

static bool done(bool again)
{
    if (!known) {
        char name[NAME];
        disk_name(identity, name);
        if (again) note("disk %s: %s", name, values.ssd ? "SSD" : "hard disk");
        else note("disk %s: no SMART (%u: %x, %x %x)", name, step, io.Status, registers.command, registers.feature);
        for (const u8 *a = attributes + 2; log_timing && a < attributes + 2 + 30 * 12; a += 36)
            note("%u:%u/%x %u:%u/%x %u:%u/%x", a[0], a[VALUE_AT], raw32(a), a[12], a[12 + VALUE_AT], raw32(a + 12), a[24],
                 a[24 + VALUE_AT], raw32(a + 24));
    }
    if (disk) NtClose(disk);
    disk = NULL;
    step = again ? REST : NEVER;
    read_at = (u32)(KeQueryInterruptTime() >> 20);
    return known = true;
}

bool smart_poll(void)
{
    if (step == NEVER) return false;
    if (step == REST) {
        if (known && (u32)(KeQueryInterruptTime() >> 20) - read_at < AGAIN) return false;
        if (partition_state(whole_disk) != MOUNTED && disk_mounting()) return false;  // opening it would wait
        if (!known) values = nothing;
        if (!open_disk()) return done(false);
        return known ? send(READ, 0xB0, 0xD0, attributes) : send(IDENTIFY, 0xEC, 0, identity);
    }
    if (io.Status == STATUS_PENDING) return false;
    bool answered = NT_SUCCESS(io.Status);  // else it hung: not again until the next title
    bool good = answered && (registers.command & (FAILED | DATA)) == (registers.length ? DATA : 0);
    switch (step) {
    case IDENTIFY:
        // Whether it has SMART: bit 0 of word 82, if word 83 says that counts.
        if (good && (word(identity, 83) >> 14 != 1 || word(identity, 82) & 1)) return send(READ, 0xB0, 0xD0, attributes);
        break;
    case READ:
        if (answered && !good) return send(ENABLE, 0xB0, 0xD8, NULL);  // refused: it may be switched off
        // fall through
    case READ_AGAIN:
        if (good) return send(HEALTH, 0xB0, 0xDA, NULL);
        break;
    case ENABLE:
        if (answered) return send(READ_AGAIN, 0xB0, 0xD0, attributes);
        break;
    case HEALTH:
        decode(identity, attributes, &values);
        // Its two bytes come back as they were, or turned round.
        if (good && registers.low == 0x4F && registers.high == 0xC2) values.failing = 0;
        if (good && registers.low == 0xF4 && registers.high == 0x2C) values.failing = 1;
        return done(answered);
    }
    return done(false);
}

const Smart *smart_values(void) { return known ? &values : NULL; }
