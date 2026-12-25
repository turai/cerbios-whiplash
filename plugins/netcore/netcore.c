// netcore.dll: the shared network layer (see netcore.h). Owns the NIC, the
// title's virtual NIC and the KeConnectInterrupt hook; other plugins reach it
// through the table behind \Device\NetCore. The NIC is brought up only when a
// plugin asks (init), so with no user it changes nothing.
#include <xboxkrnl/xboxkrnl.h>
#include "../plugin.h"
#include "nic.h"

#define FILE_DEVICE_UNKNOWN_ 0x22
#define DO_DEVICE_INITIALIZING_ 0x10

static DRIVER_OBJECT driver;
static HAL_SHUTDOWN_REGISTRATION shutdown;
#define STATUS_INVALID_DEVICE_REQUEST_ ((NTSTATUS)0xC0000010L)
#define MAJOR_COUNT 0xE

// The device only carries the table: every request to it fails.
static NTSTATUS NTAPI dispatch(PDEVICE_OBJECT device, PIRP irp)
{
    (void)device;
    *(volatile NTSTATUS *)((u8 *)irp + 0x10) = STATUS_INVALID_DEVICE_REQUEST_;  // IoStatus, as netiso writes it
    *(volatile ULONG *)((u8 *)irp + 0x14) = 0;
    IofCompleteRequest(irp, 0);
    return STATUS_INVALID_DEVICE_REQUEST_;
}

static void write_trace(void) { }  // an older netiso.dll still calls it

static const NETCORE table = {
    .version = NETCORE_VERSION,
    .init = nic_init,
    .up = nic_up,
    .link = nic_link,
    .mac = nic_mac,
    .send = nic_send,
    .claim_udp = nic_claim_udp,
    .ip_up = address_up,
    .ip = &ip_config,
    .ip_service = address_service,
    .resolve = address_resolve,
    .udp_send = nic_udp_send,
    .udp_recv = nic_udp_recv,
    .reading = nic_reading,
    .wait_for_frames = wait_for_frames,
    .restart_if_starved = nic_restart_if_starved,
    .frame_pending = nic_frame_pending,
    .now_us = now_us,
    .write_trace = write_trace,
    .nic = &nic_stats,
    .vnic = &vnic,
    .share = nic_share,
    .listen = nic_listen,
    .udp_send_from = nic_udp_send_from,
};

// KeConnectInterrupt hook. Titles' network stacks (the XDK's XNet, linked into
// every title) connect the NIC interrupt themselves; while netcore drives the
// NIC, or will once there is a link, it owns that interrupt, so a title's connect is recorded and answered
// with success instead. The recorded handler is what the virtual NIC raises.
// Other interrupts go to the kernel through a trampoline.
#define KE_CONNECT_INTERRUPT 98
static const u8 connect_prologue[5] = { 0x55, 0x8B, 0xEC, 0x51, 0x53 };  // push ebp; mov ebp,esp; push ecx; push ebx
static u8 connect_trampoline[10];
static u8 *connect_entry;
static void (NTAPI *patch_kernel)(void *destination, const void *source, unsigned long length);

typedef BOOLEAN(NTAPI *ConnectInterrupt)(PKINTERRUPT);

static BOOLEAN NTAPI hooked_connect(PKINTERRUPT interrupt)
{
    if (interrupt->BusInterruptLevel == NIC_BUS_LEVEL && (nic_up() || vnic_present())) {
        vnic_title_interrupt = interrupt;  // the virtual NIC raises it
        return TRUE;
    }
    return ((ConnectInterrupt)(void *)connect_trampoline)(interrupt);
}

// Writes into out a 5-byte jmp to target, for the jmp to run at address at.
static void put_jump(u8 *out, const void *at, const void *target)
{
    u32 displacement = (u32)target - ((u32)at + 5);
    out[0] = 0xE9;
    for (int i = 0; i < 4; i++) out[1 + i] = (u8)(displacement >> (8 * i));
}

static void hook_connect_interrupt(const PLUGIN_INFO *info)
{
    u8 *entry = info->kexport(KE_CONNECT_INTERRUPT);
    patch_kernel = info->patch_bytes;
    if (!entry) return;
    // A jump here was left in an earlier title: quick reboots keep kernel
    // code but not plugin memory.
    if (entry[0] == 0xE9) patch_kernel(entry, connect_prologue, sizeof connect_prologue);
    for (ULONG i = 0; i < sizeof connect_prologue; i++) {
        if (entry[i] != connect_prologue[i]) {
            DbgPrint("netcore: KeConnectInterrupt is not the known build; titles keep their NIC interrupt\n");
            nic_use_interrupt((ConnectInterrupt)(void *)entry);
            return;
        }
    }
    for (ULONG i = 0; i < sizeof connect_prologue; i++) connect_trampoline[i] = connect_prologue[i];
    put_jump(connect_trampoline + 5, connect_trampoline + 5, entry + 5);
    u8 jump[5];
    put_jump(jump, entry, (void *)hooked_connect);
    patch_kernel(entry, jump, sizeof jump);
    connect_entry = entry;
    nic_use_interrupt((ConnectInterrupt)(void *)connect_trampoline);
    nic_stats.interrupt_hooked = 1;
}

static void unhook_connect_interrupt(void)
{
    if (connect_entry) patch_kernel(connect_entry, connect_prologue, sizeof connect_prologue);
    connect_entry = NULL;
}

static VOID NTAPI on_shutdown(PHAL_SHUTDOWN_REGISTRATION registration)
{
    (void)registration;
    nic_stop();
    unhook_connect_interrupt();
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    nic_timer_init();
    for (int i = 0; i < MAJOR_COUNT; i++) driver.MajorFunction[i] = dispatch;

    ANSI_STRING name;
    PDEVICE_OBJECT device;
    RtlInitAnsiString(&name, NETCORE_DEVICE);
    NTSTATUS status = IoCreateDevice(&driver, sizeof(const NETCORE *), &name, FILE_DEVICE_UNKNOWN_, FALSE, &device);
    if (!NT_SUCCESS(status)) {
        DbgPrint("netcore: IoCreateDevice failed (%08x)\n", status);
        return status;
    }
    *(const NETCORE **)device->DeviceExtension = &table;
    device->Flags &= ~DO_DEVICE_INITIALIZING_;

    hook_connect_interrupt(info);
    shutdown.NotificationRoutine = on_shutdown;
    HalRegisterShutdownNotification(&shutdown, TRUE);
    DbgPrint("netcore at %08x\n", (ULONG)info->base);
    return STATUS_SUCCESS;
}
