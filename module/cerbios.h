/* Cerbios SDK for plugins: what is known about Cerbios internals.
 *
 * Reverse-engineered from Cerbios v3.0.0 (kernel built 2025-08-31) and
 * v3.1.0 Beta; only the latest release is supported (README). Cerbios exports no API of its own (kernel exports 374..378 are
 * the stock debug-kernel MmDbg* ordinals), so everything here is fixed
 * addresses, which move between builds. cerbios_build() finds the running
 * build in the table below; call it (or cerbios_supported()) first and do
 * nothing if there is none. Sources: docs/cerbios-sdk.md,
 * docs/cerbios-vdisk.md. A new build's addresses are found by matching the
 * code around the previous build's (relative branches and absolute addresses
 * masked); see docs/cerbios-sdk.md. */
#pragma once

#ifndef CERBIOS_STDCALL
#define CERBIOS_STDCALL __attribute__((stdcall))
#endif

/* ------------------------------------------------------------- builds */

typedef struct CERBIOS_BUILD {
    const char *version;              /* "3.1.0" */
    unsigned long version_string;     /* overlay: "Welcome to Cerbios v<version>" */
    unsigned long config;             /* CERBIOS_CONFIG, start of the kernel's .data */
    unsigned long boot_flags;         /* kernel boot flags */
    unsigned long cpu_hz;             /* measured CPU clock in Hz */
    unsigned long title_id;           /* title id of the XBE being started */
    unsigned long set_fan;            /* overlay: CerbiosSetFan */
    unsigned long overlay_init;       /* overlay init (phase 0: ini parsing etc.) */
    unsigned long cdrom_setup;        /* phase-1 CdRom/vdisk setup */
    unsigned long title_start_call;   /* overlay: "call title_start_setup" at title start */
    unsigned long title_start_setup;  /* mounts the title's disc on vdisk */
    unsigned long title_patch_site;   /* overlay: cmp ApplyTitlePatches; je; call builtin_patches */
    unsigned long builtin_patches;    /* Cerbios's own title patches */
    unsigned long vdisk_slots;        /* 3 slots x CERBIOS_VDISK_SLOT_SIZE */
    unsigned long vdisk_read_dispatch; /* IRP_MJ_READ, kernel */
    unsigned long vdisk_driver_object;
    unsigned long vdisk_completion;   /* completion routine of vdisk's part reads */
    unsigned long kernel_overlay_init_call; /* kernel: call overlay_init (the plugin loader stub chains it) */
    unsigned long kernel_lzx_call;    /* kernel: call to its LZX decoder */
    unsigned long gap, gap_size;      /* unused STICKY bytes, kept across a quick reboot. Word 0 is zeroed by the
                                         plugin loader at the start of every boot (crashlog: armed pointer) */
    unsigned long code_gap, code_gap_size; /* unused bytes at the end of KDCODE (kernel code), kept across a quick reboot */
    unsigned long fps;                /* kernel: frames presented in the last full second (Cerbios' D3D hook, installed only with
                                         INAPPLCDENABLE or ENABLESCREENSHOTS); its in-app LCD reads and clears it */
    unsigned long disk_setup_raise[2]; /* cold boot, after the plugins are loaded: "call KfRaiseIrql" before Cerbios talks to the
                                         hard disk (UDMA mode) and the DVD drive past the disk driver's queue (loader.c) */
    unsigned long contiguous_limit;   /* kernel, MmAllocateContiguousMemoryEx: just after "mov ecx, 0x3FDF" (64 MB), the 5 bytes
                                         that compare with it (loader.c: allow_high_memory) */
    unsigned long text_gap;           /* 16 unused bytes after the kernel's .text, taken by the loader for the above */
    unsigned long disk_partitions;    /* kernel: \Device\Harddisk0\PartitionN is a table: 20 device pointers (0: the whole
                                         disk), NULL until the partition is first opened; then 20 for Harddisk1 (usbdrive) */
    unsigned long mount_call;         /* kernel, IopMountVolume: "call fatx_mount", for every device that is no disc (fatfsd) */
    unsigned long fatx_mount;         /* kernel: NTSTATUS __stdcall FatxMountVolume(PDEVICE_OBJECT) */
} CERBIOS_BUILD;

static const CERBIOS_BUILD cerbios_builds[] = {
    { "3.1.0", 0x8006B710u, 0x800420C0u, 0x80047FC4u, 0x80047FC8u, 0x80047FE0u, 0x80067636u, 0x80069A7Au,
      0x8006A3C7u, 0x8006796Cu, 0x8006A6D4u, 0x80067AF6u, 0x800689F7u, 0x80048340u, 0x8002D20Bu, 0x800126D0u,
      0x8002CED3u, 0x80023ECEu, 0x80023CEBu, 0x80048DC4u, 0x3Cu, 0x800420A4u, 0x1Cu, 0x8004316Cu,
      { 0x8005928Fu, 0x800593A7u }, 0x80022563u, 0x8003E930u, 0x80047C20u, 0x8001D8E6u,
      0x8002DD9Au },
};

/* The running build, or 0. The version string is in the overlay, which is
 * mapped while plugins run and spans both builds' string addresses. */
static inline const CERBIOS_BUILD *cerbios_build(void)
{
    static const CERBIOS_BUILD *found;
    static int looked;
    if (looked) return found;
    for (unsigned b = 0; b < sizeof cerbios_builds / sizeof cerbios_builds[0]; b++) {
        static const char welcome[] = "Welcome to Cerbios v";
        const char *s = (const char *)cerbios_builds[b].version_string, *v = cerbios_builds[b].version;
        unsigned i = 0;
        while (i < sizeof welcome - 1 && s[i] == welcome[i]) i++;
        if (i < sizeof welcome - 1) continue;
        for (s += i; *v && *s == *v; s++, v++) {}
        if (!*v && *s == '\n') { /* followed by "\n", not NUL */
            found = &cerbios_builds[b];
            break;
        }
    }
    looked = 1;
    return found;
}

static inline int cerbios_supported(void) { return cerbios_build() != 0; }

#define CERBIOS_VA(field) (cerbios_build()->field)

/* ------------------------------------------------------- configuration
 * cerbios.ini (E:\Cerbios\cerbios.ini) is parsed by the overlay into this
 * block, which the 2BL first fills with the defaults from the ROM's CERB
 * config. It lives at the start of the kernel's .data. Values are the parsed
 * ini values (booleans 0/1). Changing a field affects only code that reads
 * it later; most are consumed during boot. */

/* Boot flags (seen on hardware, 2026-12-14): a cold boot 0x208, a warm reboot
 * or IGR 0x210, Cerbios recovery 0xA00. 0x10 is the kernel's "short
 * animation", set on every warm reboot, not an eject. */
#define CERBIOS_BOOT_RECOVERY 0x800u    /* Cerbios recovery: an eject power-on, or PrometheOS's safe mode boot */
#define CERBIOS_BOOT_TRAY_EJECT 0x40u   /* the kernel's XBOX_BOOTFLAG_TRAYEJECT */
#define CerbiosBootFlags (*(volatile unsigned long *)CERBIOS_VA(boot_flags))

#define CERBIOS_DASHBOARD_TITLE_ID 0xFFFE0000u
#define CerbiosTitleId (*(volatile unsigned long *)CERBIOS_VA(title_id))

#pragma pack(push, 1)
typedef struct CERBIOS_CONFIG {
    char magic[4];                 /* 0x000 "CERB" */
    unsigned char unk_004[2];      /* 0x004 (01 01 in v3.0.0, 02 01 in v3.1.0) */
    unsigned char av_check;        /* 0x006 AVCHECK */
    unsigned char debug;           /* 0x007 DEBUG */
    unsigned char drive_setup;     /* 0x008 DRIVESETUP */
    char dash_path[100];           /* 0x009 DASHPATH / DASHPATH1 */
    char bootanim_path[100];       /* 0x06D BOOTANIMPATH */
    char front_led[4];             /* 0x0D1 FRONTLED, e.g. "GGGG" (G/R/A/O per step) */
    unsigned char unk_0d5;         /* 0x0D5 */
    unsigned char override_fan;    /* 0x0D6 OVERRIDEFAN */
    unsigned char fan_speed;       /* 0x0D7 FANSPEED (percent, 0 = automatic) */
    unsigned char udma_master;     /* 0x0D8 UDMAMODEMASTER */
    unsigned char udma_slave;      /* 0x0D9 UDMAMODESLAVE */
    unsigned char force_480p;      /* 0x0DA FORCE480P */
    unsigned char force_vga;       /* 0x0DB FORCEVGA */
    unsigned char force_ffilter;   /* 0x0DC FORCEFFILTER */
    unsigned char inapp_lcd;       /* 0x0DD INAPPLCDENABLE */
    unsigned char lcd_i2c_addr;    /* 0x0DE LCDI2CADDR */
    unsigned char lcd_proto;       /* 0x0DF LCDPROTO */
    unsigned char lcd_bus;         /* 0x0E0 LCDBUS */
    unsigned char rtc_enable;      /* 0x0E1 RTCENABLE */
    unsigned char block_dash_update; /* 0x0E2 BLOCKDASHUPDATE */
    unsigned char xonline_dash_redir; /* 0x0E3 XONLINEDASHREDIR */
    unsigned char reset_on_eject;  /* 0x0E4 RESETONEJECT */
    unsigned char adv_cpu_support; /* 0x0E5 ADVCPUSUPPORT */
    unsigned char disable_limit_mem; /* 0x0E6 DISABLELIMITMEM */
    unsigned char apply_title_patches; /* 0x0E7 APPLYTITLEPATCHES */
    unsigned char read_only_c;     /* 0x0E8 READONLYC */
    unsigned char screenshots;     /* 0x0E9 ENABLESCREENSHOTS */
    unsigned char screenshot_hdd;  /* 0x0EA SCREENSHOTHDD */
    unsigned char screenshot_part; /* 0x0EB SCREENSHOTPART */
    unsigned char overclocking;    /* 0x0EC OVERCLOCKING */
    unsigned int cpu_mpll_coeff;   /* 0x0ED CPUMPLLCOEFF */
    unsigned int nv_pll_coeff;     /* 0x0F1 NVPLLCOEFF */
    unsigned char tu_data_redir;   /* 0x0F5 TUDATAREDIR */
    unsigned char tu_data_redir_hdd; /* 0x0F6 TUDATAREDIRHDD */
    unsigned char tu_data_redir_part; /* 0x0F7 TUDATAREDIRPART */
    unsigned char igr_master_port; /* 0x0F8 IGRMASTERPORT */
    unsigned short igr_dash;       /* 0x0F9 IGRDASH (button combo) */
    unsigned short igr_game;       /* 0x0FB IGRGAME */
    unsigned short igr_full;       /* 0x0FD IGRFULL */
    unsigned short igr_shutdown;   /* 0x0FF IGRSHUTDOWN */
    unsigned short igr_cycle;      /* 0x101 IGRCYCLE */
    unsigned short igr_screen;     /* 0x103 IGRSCREEN */
    unsigned char unk_105[5];      /* 0x105 */
    unsigned char xtal_freq;       /* 0x10A XTALFREQ (3.1.0 and later only) */
} CERBIOS_CONFIG;
#pragma pack(pop)

#define CERBIOS_OFFSET_CHECK(f, o) _Static_assert(__builtin_offsetof(CERBIOS_CONFIG, f) == (o), #f)
CERBIOS_OFFSET_CHECK(dash_path, 0x09);
CERBIOS_OFFSET_CHECK(bootanim_path, 0x6D);
CERBIOS_OFFSET_CHECK(front_led, 0xD1);
CERBIOS_OFFSET_CHECK(fan_speed, 0xD7);
CERBIOS_OFFSET_CHECK(overclocking, 0xEC);
CERBIOS_OFFSET_CHECK(nv_pll_coeff, 0xF1);
CERBIOS_OFFSET_CHECK(igr_screen, 0x103);
CERBIOS_OFFSET_CHECK(xtal_freq, 0x10A);

#define CerbiosConfig ((volatile CERBIOS_CONFIG *)CERBIOS_VA(config))

/* ------------------------------------------------------------- globals */

#define CerbiosCpuHz (*(volatile unsigned long *)CERBIOS_VA(cpu_hz)) /* measured CPU clock in Hz */
#define CerbiosFps (*(volatile unsigned long *)CERBIOS_VA(fps)) /* see CERBIOS_BUILD.fps */

/* --------------------------------------------------------- functions
 * Overlay functions (stdcall unless noted). The overlay is reloaded from ROM
 * on every kernel init, so patches to it last until the next title launch
 * (plugins are reloaded then too). */

/* Set the fan: percent 0..100, 0 = automatic. Above 733 MHz CPU clock an
 * automatic request becomes 40% or 60% (see plugins/fanquiet). */
typedef void(CERBIOS_STDCALL *CerbiosSetFan_t)(unsigned char percent);
#define CerbiosSetFan ((CerbiosSetFan_t)CERBIOS_VA(set_fan))

/* Not for plugins: overlay_init is called by the kernel at
 * kernel_overlay_init_call (the plugin loader's stub chains it);
 * cdrom_setup creates \Device\Virtual0\Image0 and swaps CdRom0.
 *
 * ini parser helpers (overlay, 3.1.0):
 *   0x80067B4C  in-place upper-case/trim of a value string (stdcall, 1 arg)
 *   0x80067C9D  parse boolean "TRUE"/"FALSE" (stdcall: str, default) -> u8
 *   0x80067B97  parse a button combo -> u16 (stdcall: str)
 * The parser compares keys with repz cmpsb against the key strings and
 * stores at the key's config offset. */

/* ------------------------------------------------- virtual disc (vdisk)
 * \Device\Virtual0\Image0 (also \??\CdRom1:) takes these IOCTLs
 * (NtDeviceIoControlFile / IoDeviceControl). See docs/cerbios-vdisk.md. */

#define CERBIOS_VDISK_DEVICE "\\Device\\Virtual0\\Image0"
#define CERBIOS_IOCTL_VDISK_PROBE   0x0CE52B00u
#define CERBIOS_IOCTL_VDISK_MOUNT   0x0CE52B01u /* unmounts first */
#define CERBIOS_IOCTL_VDISK_UNMOUNT 0x0CE52B02u

#define CERBIOS_MEDIA_DVD        'D' /* 2048-byte sectors (also the default for 0) */
#define CERBIOS_MEDIA_DVD_CSO    'd' /* compressed image */
#define CERBIOS_MEDIA_4K         'M' /* 4096-byte sectors */
#define CERBIOS_MEDIA_HDD        'H' /* 512-byte sectors (any other value) */

typedef struct CERBIOS_ANSI_STRING {
    unsigned short Length, MaximumLength;
    char *Buffer;
} CERBIOS_ANSI_STRING;

typedef struct CERBIOS_VDISK_MOUNT {
    unsigned char parts;              /* +0x00 number of image parts, 1..8 */
    unsigned char media;              /* +0x01 CERBIOS_MEDIA_* */
    unsigned char pad[2];
    CERBIOS_ANSI_STRING part[8];      /* +0x04 NT paths of the parts, in order */
    CERBIOS_ANSI_STRING link;         /* +0x44 drive link name (0 length = default) */
} CERBIOS_VDISK_MOUNT;
#if __SIZEOF_POINTER__ == 4 /* the console; host tools include this header for the build table */
_Static_assert(sizeof(CERBIOS_VDISK_MOUNT) == 0x4C, "mount buffer");
#endif

/* vdisk slot table (3 slots x 0x370 bytes, CERBIOS_VA(vdisk_slots)),
 * read-only for plugins. */
#define CERBIOS_VDISK_SLOT_SIZE 0x370u
