// launch.c: leaving the title for a game, a disc image or the dashboard.
// How Cerbios picks what a quick reboot starts: docs/cerbios-vdisk.md.
#include "overlay.h"
#include "../vdisk.h"

_Static_assert(LAUNCH_IMAGE_PATH == VDISK_PATH, "the longest path of a part");
#define LAUNCH_PATH 359  // characters Cerbios keeps

// Finds the Cerbios build. At plugin start: UIX overwrites the string it is
// known by, and the result is kept per file (so only this file asks for it).
void launch_init(void) { cerbios_supported(); }

bool launch_in_dashboard(void) { return CerbiosTitleId == CERBIOS_DASHBOARD_TITLE_ID; }

const char *launch_mounted(void) { return vdisk_mounted(); }

static bool leaving;

bool launch_leaving(void) { return leaving; }

// Once the menu has closed (it gives its memory and the GPU back).
void launch_go(void) { HalReturnToFirmware(HalQuickRebootRoutine); }

// The next start is an XBE, "<folder>;<file>" (the folder becomes D:), or the
// dashboard with "" (a plain quick reboot starts the disc again): the menu
// closes, and launch_go() follows. Returns what is wrong, or NULL.
const char *launch_path(const char *path)
{
    u32 length = 0;
    while (path[length]) length++;
    if (length > LAUNCH_PATH) return "The path is too long";
    PLAUNCH_DATA_PAGE page = LaunchDataPage;
    if (!page && !(page = MmAllocateContiguousMemory(PAGE_SIZE))) return "Not enough memory";
    MmPersistContiguousMemory(page, PAGE_SIZE, TRUE);
    for (u32 i = 0; i < PAGE_SIZE / 4; i++) ((u32 *)page)[i] = 0;
    page->Header.dwLaunchDataType = LDT_NONE;  // nothing for the title to read
    for (u32 i = 0; i < length; i++) page->Header.szLaunchPath[i] = path[i];
    LaunchDataPage = page;
    note("starting %s", *path ? path : "the dashboard");
    leaving = true;
    return NULL;
}

const char *launch_disc(void)
{
    if (!file_exists("\\Device\\CdRom0\\default.xbe")) return "No game on this disc";
    return launch_path("\\Device\\CdRom0;default.xbe");
}

// What the mount would refuse (it would keep its slot), and an ISO of something else.
static bool image_good(const char *path, bool cci)
{
    static const char magic[] = "MICROSOFT*XBOX*MEDIA";
    static const u32 places[] = { 0x10000, 0x18310000 };  // an XISO's, a full (redump) image's
    HANDLE file = file_open(path);
    if (!file) return false;
    bool good = false;
    if (cci) {  // "CCIM", header size, sizes, block size, version, alignment
        u32 h[8];
        good = file_read(file, 0, h, sizeof h) && h[0] == 0x4D494343 && h[1] == sizeof h && h[6] == 0x800 &&
               (h[7] & 0xFFFF) == 0x0201;
    }
    for (u32 p = 0; !cci && !good && p < 2; p++) {
        char found[sizeof magic - 1];
        good = file_read(file, places[p], found, sizeof found);
        for (u32 i = 0; good && i < sizeof found; i++) good = found[i] == magic[i];
    }
    file_close(file);
    return good;
}

// Read, and not an Xbox image. One that cannot be read may be good: a netiso
// from before 2026-12-23 refuses this read, and still serves the game. (netiso
// shows a full image's game part, and a cci unpacked.)
static bool network_image_bad(const char *path)
{
    u8 byte;
    HANDLE file = file_open(path);
    bool read = file && file_read(file, 0x10000, &byte, 1);
    file_close(file);
    if (!read) note("%s: not checked, it cannot be read here", path);
    return read && !image_good(path, false);
}

// Mounts an image as the DVD drive and starts it. second: a split image's
// other part, or NULL. Returns what is wrong, or NULL: it starts (launch_path).
const char *launch_image(const char *path, const char *second, int kind)
{
    const char *parts[VDISK_PARTS] = { path, second };
    bool cci = kind == IMAGE_CCI;
    if (kind == IMAGE_NETWORK) {
        if (!file_exists(path)) return "The server does not answer";
        if (network_image_bad(path)) return "Not a good Xbox image";
    } else if (!image_good(path, cci) || (second && !(cci ? image_good(second, true) : file_exists(second)))) {
        return "Not a good Xbox image";
    }
    for (int p = 0; p < VDISK_PARTS && parts[p]; p++) {
        u32 length = 0;
        while (parts[p][length]) length++;
        if (length > VDISK_PATH) return "The path is too long";
    }
    if (!vdisk_room()) return "Reboot the console first";
    NTSTATUS status = vdisk_mount(parts, second ? 2 : 1, cci ? CERBIOS_MEDIA_DVD_CSO : CERBIOS_MEDIA_DVD);
    if (NT_SUCCESS(status)) return launch_path("\\Device\\CdRom0;default.xbe");
    note("mount of %s failed: %x", path, status);
    // A game that ran from the image unmounted for this one cannot go on.
    return launch_in_dashboard() ? "Cerbios cannot mount it" : launch_path("");
}
