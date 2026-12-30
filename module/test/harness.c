/* Host test for the plugin loader: runs loader.c under qemu-i386 (user mode)
 * against a fake kernel. A fake xboxkrnl export table is built at
 * 0x80010000; its exports are the mock functions below, and file APIs map
 * \Device\Harddisk0\Partition1 to the directory given as argv[1].
 *
 * Usage: qemu-i386 harness <E: dir> [tray]   (tray: SMC tray state value) */
#define HOSTTEST
#include "../loader.c"

/* ---------------------------------------------------------- syscalls */
static int sys(int n, int a, int b, int c, int d, int e, int f)
{
    int r;
    __asm__ volatile("push %%ebp; mov %7, %%ebp; int $0x80; pop %%ebp"
                     : "=a"(r) : "a"(n), "b"(a), "c"(b), "d"(c), "S"(d), "D"(e), "g"(f) : "memory");
    return r;
}
#define S_EXIT 1
#define S_WRITE 4
#define S_OPEN 5
#define S_CLOSE 6
#define S_UNLINK 10
#define S_LSEEK 19
#define S_RENAME 38
#define S_READ 3
#define S_MMAP2 192
#define S_GETDENTS64 220

static void out(const char *s) { sys(S_WRITE, 1, (int)s, length_of(s), 0, 0, 0); }
static void outx(u32 v)
{
    char b[11] = "0x";
    for (int i = 0; i < 8; i++) b[2 + i] = "0123456789abcdef"[(v >> (28 - 4 * i)) & 15];
    b[10] = 0;
    out(b);
}
static void *map(u32 addr, u32 size)
{
    int fl = 0x22 | (addr ? 0x10 : 0); /* MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED */
    int r = sys(S_MMAP2, addr, size, 7, fl, -1, 0);
    return (u32)r > 0xFFFFF000u ? 0 : (void *)r;
}
static void die(const char *m) { out("FAIL: "); out(m); out("\n"); sys(S_EXIT, 1, 0, 0, 0, 0, 0); }

/* Plugins write protected code the way the kernel allows (cli, clear CR0.WP,
 * write, restore). User mode faults on those; this SIGSEGV handler steps over
 * cli/sti and keeps a fake CR0 for mov to/from cr0. Anything else is a real
 * crash and is reported. */
#define S_RT_SIGRETURN 173
#define S_RT_SIGACTION 174
static u32 fake_cr0 = 0x80010033;
static u32 privileged_steps;
static void on_segv(int sig, void *info, void *context)
{
    (void)sig; (void)info;
    u32 *gregs = (u32 *)((u8 *)context + 20);  /* ucontext: flags, link, stack, then mcontext gregs */
    static const int gpr[8] = {11, 10, 9, 8, 7, 6, 5, 4};  /* eax ecx edx ebx esp ebp esi edi */
    u8 *ip = (u8 *)gregs[14];
    if (ip[0] == 0xFA || ip[0] == 0xFB) { gregs[14] += 1; privileged_steps++; return; }
    if (ip[0] == 0x0F && (ip[1] == 0x20 || ip[1] == 0x22) && (ip[2] & 0xF8) == 0xC0) {
        u32 *reg = &gregs[gpr[ip[2] & 7]];
        if (ip[1] == 0x20) *reg = fake_cr0; else fake_cr0 = *reg;
        gregs[14] += 3;
        privileged_steps++;
        return;
    }
    out("FAIL: crash at "); outx((u32)ip); out("\n");
    sys(S_EXIT, 1, 0, 0, 0, 0, 0);
}
__attribute__((naked)) static void signal_return(void) { __asm__ volatile("mov $173, %eax; int $0x80"); }
static void trap_privileged(void)
{
    struct { void *handler; u32 flags; void *restorer; u32 mask[2]; } action = {
        (void *)on_segv, 0x04000004 /* SA_SIGINFO | SA_RESTORER */, (void *)signal_return, {0, 0}};
    if (sys(S_RT_SIGACTION, 11, (int)&action, 0, 8, 0, 0) != 0) die("rt_sigaction");
}

/* ------------------------------------------------------- mock kernel */
static char root[256];
static u32 tray;
static u8 drive_setup;
static u32 boot_flags;
static int allocs, frees;

#define PREFIX "\\Device\\Harddisk0\\Partition1"
static int host_path(const ANSI_STRING *n, char *dst)
{
    u32 pl = length_of(PREFIX);
    if (n->Length < pl) return 0;
    for (u32 i = 0; i < pl; i++)
        if (lower(n->Buffer[i]) != lower(PREFIX[i])) return 0;
    u32 r = length_of(root);
    copy(dst, root, r);
    u32 k = r;
    for (u32 i = pl; i < n->Length; i++) dst[k++] = n->Buffer[i] == '\\' ? '/' : n->Buffer[i];
    dst[k] = 0;
    return 1;
}

typedef struct { int fd; int dir; int del; char path[256]; } H;

static NTSTATUS NTAPI m_NtOpenFile(HANDLE *h, u32 acc, OBJECT_ATTRIBUTES *oa, IO_STATUS_BLOCK *io, u32 share, u32 opt)
{
    (void)acc; (void)share;
    H *x = map(0, 4096);
    if (!host_path(oa->ObjectName, x->path)) return (NTSTATUS)0xC0000033;
    x->dir = (opt & FILE_DIRECTORY_FILE) != 0;
    x->fd = sys(S_OPEN, (int)x->path, x->dir ? 0x10000 /* O_DIRECTORY */ : 0, 0, 0, 0, 0);
    if (x->fd < 0) return (NTSTATUS)0xC0000034; /* OBJECT_NAME_NOT_FOUND */
    x->del = (opt & FILE_DELETE_ON_CLOSE) != 0;
    *h = x;
    io->Status = 0;
    return 0;
}
static NTSTATUS NTAPI m_NtCreateFile(HANDLE *h, u32 acc, OBJECT_ATTRIBUTES *oa, IO_STATUS_BLOCK *io, s64 *al,
                                      u32 attrs, u32 share, u32 disp, u32 opt)
{
    (void)acc; (void)al; (void)attrs; (void)share; (void)opt;
    H *x = map(0, 4096);
    if (!host_path(oa->ObjectName, x->path)) return (NTSTATUS)0xC0000033;
    if (disp != FILE_OVERWRITE_IF && disp != FILE_OPEN_IF) die("unexpected create disposition");
    x->fd = sys(S_OPEN, (int)x->path, 02 | 0100 | (disp == FILE_OVERWRITE_IF ? 01000 : 0), 0644, 0, 0, 0);
    if (x->fd < 0) return (NTSTATUS)0xC0000034;
    *h = x;
    io->Status = 0;
    out("  [mock] created "); out(x->path); out("\n");
    return 0;
}
static NTSTATUS NTAPI m_NtClose(HANDLE h)
{
    H *x = h;
    sys(S_CLOSE, x->fd, 0, 0, 0, 0, 0);
    if (x->del) { sys(S_UNLINK, (int)x->path, 0, 0, 0, 0, 0); out("  [mock] deleted "); out(x->path); out("\n"); }
    return 0;
}
static NTSTATUS NTAPI m_NtQueryInformationFile(HANDLE h, IO_STATUS_BLOCK *io, void *info, u32 len, u32 cls)
{
    H *x = h;
    if (cls == 5) return (NTSTATUS)0xC000000D;
    if (cls != 0x22 || len < 0x38) { out("query class "); outx(cls); out(" length "); outx(len); out("\n"); die("unexpected query class"); }
    int size = sys(S_LSEEK, x->fd, 0, 2, 0, 0, 0);
    sys(S_LSEEK, x->fd, 0, 0, 0, 0, 0);
    fill(info, 0, len);
    *(s64 *)((u8 *)info + 0x28) = size;
    io->Status = 0;
    return 0;
}
static NTSTATUS NTAPI m_NtSetInformationFile(HANDLE h, IO_STATUS_BLOCK *io, const void *info, u32 len, u32 cls)
{
    H *x = h;
    const struct { u32 replace; HANDLE root; ANSI_STRING name; } *rename = info;
    char to[256];
    if (cls != 10 || len != sizeof *rename || rename->replace || rename->root || !host_path(&rename->name, to)) die("unexpected rename");
    if (sys(S_RENAME, (int)x->path, (int)to, 0, 0, 0, 0) < 0) return (NTSTATUS)0xC0000034;
    out("  [mock] renamed to "); out(to); out("\n");
    io->Status = 0;
    return 0;
}
static u8 irql;
static u8 NTAPI m_KeGetCurrentIrql(void) { return irql; }
static NTSTATUS NTAPI m_NtReadFile(HANDLE h, HANDLE ev, void *apc, void *ctx, IO_STATUS_BLOCK *io, void *buf, u32 len, s64 *off)
{
    (void)ev; (void)apc; (void)ctx;
    H *x = h;
    sys(S_LSEEK, x->fd, (int)*off, 0, 0, 0, 0);
    u32 got = 0;
    while (got < len) {
        int r = sys(S_READ, x->fd, (int)buf + got, len - got, 0, 0, 0);
        if (r <= 0) break;
        got += r;
    }
    io->Status = 0;
    io->Information = got;
    return 0;
}
static NTSTATUS NTAPI m_NtQueryDirectoryFile(HANDLE h, HANDLE ev, void *apc, void *ctx, IO_STATUS_BLOCK *io, void *info,
                                             u32 len, u32 cls, ANSI_STRING *mask, u8 restart)
{
    (void)ev; (void)apc; (void)ctx; (void)mask;
    H *x = h;
    if (cls != 1) die("unexpected dir class");
    if (restart) sys(S_LSEEK, x->fd, 0, 0, 0, 0, 0);
    for (;;) {
        /* one linux_dirent64 at a time: small buffer */
        static u8 d[300];
        int r = sys(S_GETDENTS64, x->fd, (int)d, 280, 0, 0, 0);
        if (r <= 0) return (NTSTATUS)0x80000006; /* NO_MORE_FILES */
        /* d_ino 8, d_off 8, d_reclen 2, d_type 1, name */
        u16 reclen = *(u16 *)(d + 16);
        u8 type = d[18];
        char *name = (char *)d + 19;
        sys(S_LSEEK, x->fd, (int)*(s64 *)(d + 8), 0, 0, 0, 0); /* consume only this entry */
        (void)reclen;
        if (name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]))) continue;
        u32 n = length_of(name);
        if (64 + n > len) die("dir buffer too small");
        fill(info, 0, 64);
        u8 *e = info;
        *(u32 *)(e + 56) = type == 4 ? FILE_ATTRIBUTE_DIRECTORY : 0x80;
        *(u32 *)(e + 60) = n;
        copy(e + 64, name, n);
        io->Status = 0;
        return 0;
    }
}
static void *NTAPI m_ExAllocatePool(u32 n) { allocs++; return map(0, (n + 4095) & ~4095u); }
static void NTAPI m_ExFreePool(void *p) { (void)p; frees++; }
static void *NTAPI m_MmAllocateContiguousMemory(u32 n)
{
    /* hand out odd addresses so relocation is exercised */
    static u32 next = 0x40000000;
    void *p = map(next, (n + 4095) & ~4095u);
    next += ((n + 4095) & ~4095u) + 0x5000;
    out("  [mock] MmAllocateContiguousMemory("); outx(n); out(") = "); outx((u32)p); out("\n");
    return p;
}
static u32 room_pages, room_freed;
static void *NTAPI m_MmAllocateContiguousMemoryEx(u32 n, u32 low, u32 high, u32 align, u32 protect)
{
    (void)align; (void)protect;
    if (high - low != 4095) return m_MmAllocateContiguousMemory(n);
    if (n != 4096 || low & 4095) die("not one page"); /* the loader takes a row again, page by page */
    room_pages++;
    return map(0x40000000 | low, 4096);
}
static void NTAPI m_MmFreeContiguousMemory(void *p) { room_freed++; out("  [mock] MmFreeContiguousMemory "); outx((u32)p); out("\n"); }
static void *NTAPI m_MmAllocateSystemMemory(u32 n, u32 protect) { (void)protect; return m_MmAllocateContiguousMemory(n); }
static u32 NTAPI m_MmFreeSystemMemory(void *p, u32 n) { (void)p; return n; }
static void NTAPI m_MmPersistContiguousMemory(void *p, u32 n, u8 persist) { (void)n; out("  [mock] MmPersistContiguousMemory "); outx((u32)p); out(persist ? " on\n" : " off\n"); }
static NTSTATUS NTAPI m_HalReadSMBusValue(u8 a, u8 c, u8 w, u32 *v)
{
    if (a == 0x21 && !w) {  /* fanquiet reads the SMC: CPU 45 C, fan at 20% */
        *v = c == 0x09 ? 45 : c == 0x10 ? 10 : 0;
        return 0;
    }
    if (a != 0x20 || c != 0x03 || w) die("unexpected SMBus read");
    *v = tray;
    return 0;
}
static int smb_writes;
static NTSTATUS NTAPI m_HalWriteSMBusValue(u8 a, u8 c, u8 w, u32 v)
{
    (void)a; (void)w;
    smb_writes++;
    out("  [mock] SMC write cmd "); outx(c); out(" = "); outx(v); out("\n");
    return 0;
}
static void NTAPI m_KeStallExecutionProcessor(u32 us) { (void)us; }
static NTSTATUS NTAPI m_NtFlushBuffersFile(HANDLE h, IO_STATUS_BLOCK *io) { (void)h; io->Status = 0; return 0; }
static NTSTATUS NTAPI m_NtWriteFile(HANDLE h, HANDLE ev, void *apc, void *ctx, IO_STATUS_BLOCK *io, const void *buf, u32 n,
                                    s64 *offset)
{
    (void)ev; (void)apc; (void)ctx;
    H *x = h;
    if (*offset == -1) sys(S_LSEEK, x->fd, 0, 2, 0, 0, 0);
    int w = sys(S_WRITE, x->fd, (int)buf, (int)n, 0, 0, 0);
    if (w < 0) return (NTSTATUS)0xC0000001;
    io->Status = 0;
    io->Information = (u32)w;
    return 0;
}
static NTSTATUS NTAPI m_KeDelayExecutionThread(u8 m, u8 al, s64 *t) { (void)m; (void)al; (void)t; return 0; }
static void *thread_start, *thread_ctx;
static NTSTATUS NTAPI m_PsCreateSystemThreadEx(HANDLE *h, u32 a, u32 b, u32 c, HANDLE *d, void (NTAPI *start)(void *),
                                               void *ctx, u8 s, u8 dbg, void *sr)
{
    (void)a; (void)b; (void)c; (void)d; (void)s; (void)dbg;
    if (!sr) die("PsCreateSystemThreadEx with a NULL SystemRoutine: the real kernel jumps to 0");
    thread_start = (void *)start;
    thread_ctx = ctx;
    static H dummy = {-1, 0, 0, {0}};
    *h = &dummy;
    out("  [mock] PsCreateSystemThreadEx start="); outx((u32)start); out("\n");
    return 0;
}
static NTSTATUS NTAPI m_PsCreateSystemThread(HANDLE *h, HANDLE *id, void (NTAPI *start)(void *), void *ctx, u8 dbg)
{
    return m_PsCreateSystemThreadEx(h, 0, 0x3000, 0, id, start, ctx, 0, dbg, (void *)1);
}
static u32 thread_esp;
static void NTAPI m_PsTerminateSystemThread(NTSTATUS st)
{
    (void)st;
    out("  [mock] thread terminated\n");
    /* unwind back into run_thread */
    __asm__ volatile("mov %0, %%esp; popal; ret" ::"r"(thread_esp));
}
static __attribute__((noinline)) void run_thread(void)
{
    __asm__ volatile(
        "pushal\n"
        "mov %%esp, %0\n"
        "push %2\n"
        "call *%1\n"
        : "=m"(thread_esp) : "r"(thread_start), "r"(thread_ctx) : "memory");
}
static void NTAPI m_RtlInitAnsiString(ANSI_STRING *a, const char *s) { ansi_string(a, (char *)s); }
static u8 NTAPI m_MmIsAddressValid(void *p) { u32 a = (u32)p; return (a >= 0x10000 && a < 0x13000) || (a >= 0x80010000 && a < 0x80070000); }
static u32 total_pages = 0x8000;  /* 128 MB */
static NTSTATUS NTAPI m_MmQueryStatistics(u32 *statistics) { statistics[1] = total_pages; return 0; }
static u32 dbg_calls;
static u32 m_DbgPrint(const char *s, ...)
{
    dbg_calls++;
    __builtin_va_list args;
    __builtin_va_start(args, s);
    out("  [dbg] ");
    out(!compare_names(s, "%s") ? __builtin_va_arg(args, const char *) : s);
    __builtin_va_end(args);
    return 0;
}

/* ------------------------------------------------------ fake kernel */
static void build_kernel(void)
{
    u8 *k = map(KERNEL_BASE, 0x60000);
    if (k != (u8 *)KERNEL_BASE) die("cannot map 0x80010000");
    *(u32 *)(k + 0x3C) = 0x80;
    *(u16 *)(k + 0x80 + 6) = 1;             /* one section, named INIT */
    *(u16 *)(k + 0x80 + 20) = 0xE0;
    copy(k + 0x80 + 24 + 0xE0, "INIT", 5);
    u32 *ed = (u32 *)(k + 0x1000);
    *(u32 *)(k + 0x80 + 24 + 96) = 0x1000; /* export directory RVA */
    ed[4] = 1;                              /* ordinal base */
    ed[5] = 378;
    ed[7] = 0x1100;
    u32 *fns = (u32 *)(k + 0x1100);
    struct { u32 ord; void *fn; } t[] = {
        {8, m_DbgPrint}, {14, m_ExAllocatePool}, {17, m_ExFreePool}, {45, m_HalReadSMBusValue},
        {50, m_HalWriteSMBusValue}, {99, m_KeDelayExecutionThread}, {103, m_KeGetCurrentIrql}, {226, m_NtSetInformationFile}, {151, m_KeStallExecutionProcessor}, {198, m_NtFlushBuffersFile}, {236, m_NtWriteFile}, {165, m_MmAllocateContiguousMemory}, {166, m_MmAllocateContiguousMemoryEx}, {167, m_MmAllocateSystemMemory}, {172, m_MmFreeSystemMemory},
        {171, m_MmFreeContiguousMemory}, {178, m_MmPersistContiguousMemory}, {187, m_NtClose}, {190, m_NtCreateFile}, {202, m_NtOpenFile},
        {207, m_NtQueryDirectoryFile}, {211, m_NtQueryInformationFile}, {219, m_NtReadFile},
        {174, m_MmIsAddressValid}, {181, m_MmQueryStatistics},
        {289, m_RtlInitAnsiString},
        {254, m_PsCreateSystemThread},         {255, m_PsCreateSystemThreadEx}, {258, m_PsTerminateSystemThread},
    };
    for (u32 i = 0; i < sizeof t / sizeof *t; i++) fns[t[i].ord - 1] = (u32)t[i].fn - KERNEL_BASE;
    /* Everything below is placed at the supported build's addresses. */
    const CERBIOS_BUILD *b = &cerbios_builds[0];
    /* the hooked call site: e8 -> title_start_setup, which is a plain ret */
    u8 *site = (u8 *)b->title_start_call, *orig = (u8 *)b->title_start_setup;
    site[0] = 0xE8;
    *(u32 *)(site + 1) = b->title_start_setup - (b->title_start_call + 5);
    site[5] = 0xC3;
    orig[0] = 0xC3;
    /* the kernel's contiguous memory limit: cmp esi, ecx; mov [ebp-0Ch], eax; here with a ret */
    static const u8 limit[] = {0x3B,0xF1,0x89,0x45,0xF4,0xC3};
    copy((void *)b->contiguous_limit, limit, sizeof limit);
    /* fake Cerbios SetFan (fanquiet): real first 16 bytes; the overclock
     * path stores 0xAA at FANRES, the normal path stores the percent */
    u8 head[] = {0x81,0x3D,0,0,0,0,0x80,0xF3,0xBF,0x2B,0x8A,0x4C,0x24,0x04,0x76,0x18}; /* cmp [cpu_hz], 734 MHz */
    *(u32 *)(head + 2) = b->cpu_hz;
    copy((void *)b->set_fan, head, sizeof head);
    static const u8 oc[] = {0xC6,0x05,0x00,0x00,0x06,0x80,0xAA,0xC2,0x04,0x00};
    copy((void *)(b->set_fan + 0x10), oc, sizeof oc);
    static const u8 normal[] = {0x88,0x0D,0x00,0x00,0x06,0x80,0xC2,0x04,0x00};
    copy((void *)(b->set_fan + 0x28), normal, sizeof normal);
    *(u32 *)b->cpu_hz = 0x30000000; /* CPU above 733 MHz */
    *(u8 *)0x80060000 = 0x55;        /* SetFan not called */
    /* titlepatch: Cerbios version string, title-start hook site, fake XBE */
    static const char welcome[] = "Welcome to Cerbios v";
    copy((void *)b->version_string, welcome, sizeof welcome - 1); /* then the version, a newline and NUL */
    copy((void *)(b->version_string + sizeof welcome - 1), b->version, length_of(b->version));
    copy((void *)(b->version_string + sizeof welcome - 1 + length_of(b->version)), "\n", 2);
    ((CERBIOS_CONFIG *)b->config)->drive_setup = drive_setup;
    *(u32 *)b->boot_flags = boot_flags;
    /* cmp [config.apply_title_patches], bl; je +5; call builtin_patches; ret */
    u8 tp[] = {0x38,0x1D,0,0,0,0,0x74,0x05,0xE8,0,0,0,0,0xC3};
    *(u32 *)(tp + 2) = b->config + __builtin_offsetof(CERBIOS_CONFIG, apply_title_patches);
    *(u32 *)(tp + 9) = b->builtin_patches - (b->title_patch_site + 13);
    copy((void *)b->title_patch_site, tp, sizeof tp);
    *(u8 *)b->builtin_patches = 0xCC;  /* built-in patches must not run (flag 0) */
    *(u32 *)b->title_id = 0x4D530064;  /* title id */
    u8 *x = map(0x10000, 0x3000);
    if (x != (u8 *)0x10000) die("cannot map XBE at 0x10000");
    *(u32 *)(x + 0x11C) = 1;           /* one section */
    *(u32 *)(x + 0x120) = 0x10400;     /* section headers */
    u32 *sh = (u32 *)(x + 0x400);
    sh[1] = 0x11000; sh[2] = 0x1000; sh[3] = 0x1000; sh[4] = 0x1000; /* va, vsize, raw, rawsize */
    static const u8 code[] = {0x75,0x0F,0x90,0x90, 0xB8,0xE0,0x01,0x00,0x00, 0x74,0x02};
    copy((void *)0x11000, code, sizeof code);
}

/* The last page MmAllocateContiguousMemoryEx may use for a request from this page up. */
static u32 last_page(u32 lowest)
{
    u32 stored = lowest, last = 0x3FDF;
    __asm__ volatile("push %%ebp; mov %%esp, %%ebp; sub $16, %%esp; call *%%edx; mov -12(%%ebp), %%eax; mov %%ebp, %%esp; pop %%ebp"
                     : "+a"(stored), "+c"(last) : "d"(cerbios_builds[0].contiguous_limit) : "memory", "cc");
    if (stored != lowest) die("the lowest page is not stored");
    return last;
}

int main(int argc, char **argv)
{
    if (argc < 2) die("usage: harness <E: dir> [tray]");
    copy(root, argv[1], length_of(argv[1]) + 1);
    if (argc > 2) for (char *p = argv[2]; *p; p++) tray = tray * 16 + (*p <= '9' ? *p - '0' : (*p | 32) - 'a' + 10);
    if (argc > 3) drive_setup = (u8)(argv[3][0] - '0');
    if (argc > 4) for (char *p = argv[4]; *p; p++) boot_flags = boot_flags * 16 + (*p <= '9' ? *p - '0' : (*p | 32) - 'a' + 10);
    if (argc > 5) total_pages = (u32)(argv[5][0] - '0') * 0x4000;  /* in 64 MB */
    trap_privileged();
    build_kernel();
    out("ModuleEntry\n");
    ModuleEntry((void *)0);
    const CERBIOS_BUILD *b = &cerbios_builds[0];
    u32 tgt = b->title_start_call + 5 + *(u32 *)(b->title_start_call + 1);
    if (tgt != (u32)title_start) die("hook site not redirected to title_start");
    u32 high = total_pages > 0x4000 ? 0x7FDF : 0x3FDF;
    out("last contiguous page, from 0: "); outx(last_page(0)); out(", from 64 MB: "); outx(last_page(0x4010)); out("\n");
    if (last_page(0) != 0x3FDF || last_page(0x3FFF) != 0x3FDF || last_page(0x4000) != high || last_page(0x4010) != high) die("contiguous memory limit");
    out("phase 1 (via hooked call site)\n");
    ((void (*)(void))b->title_start_call)();
    if (*(u8 *)b->title_patch_site == 0xE8 && *(u8 *)(b->title_patch_site + 8) == 0x90) {
        out("title start (via patched site)\n");
        ((void (*)(void))b->title_patch_site)();
        out("game code after:");
        for (int i = 0; i < 11; i++) { out(" "); outx(((u8 *)0x11000)[i]); }
        out("\n");
    }
    if (thread_start) { out("running plugin thread\n"); run_thread(); }
    u32 last = 0;
    for (Plugin *p = plugins; p; p = p->next) {
        out("plugin "); out(p->path + sizeof PLUGIN_DIRECTORY); out(" "); outx(p->start); out(" to "); outx(p->end); out("\n");
        if (last && last != p->start) die("the plugins are not back to back");
        last = p->end;
    }
    out("room pages "); outx(room_pages); out(" freed with the row itself "); outx(room_freed); out("\n");
    out("kernel last section "); out((const char *)(KERNEL_BASE + 0x80 + 24 + 0xE0)); out("\n");
    out("fan result "); outx(*(u8 *)0x80060000); out(" (55 = SetFan not called, aa = boosted, else percent)\n");
    out("privileged instructions emulated "); outx(privileged_steps); out("\n");
    out("allocs "); outx(allocs); out(" frees "); outx(frees); out(" smc writes "); outx(smb_writes); out("\nOK\n");
    return 0;
}

__attribute__((naked)) void _start(void)
{
    __asm__ volatile(
        "mov (%esp), %eax\n"
        "lea 4(%esp), %ecx\n"
        "and $-16, %esp\n"
        "push %ecx\n"
        "push %eax\n"
        "call main\n"
        "mov %eax, %ebx\n"
        "mov $1, %eax\n"
        "int $0x80\n");
}
