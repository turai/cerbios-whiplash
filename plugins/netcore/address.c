// The console's IPv4 address: settings, the address kept from the last boot,
// and waiting for DHCP. The protocols are in ip.c.
#include <xboxkrnl/xboxkrnl.h>
#include "../ini.h"
#include "nic.h"

// The last address DHCP gave, for the next boot to ask for: one question and
// answer instead of two, and no wait for a server that checks the address is free.
#define SAVED_FILE "\\Device\\Harddisk0\\Partition1\\Cerbios\\netcore.ip"
#define ANSWER_WAIT_MS 5000  // for DHCP: a server may first check for 3 s that the address is free
#define ARP_TRIES 5
#define ARP_WAIT_MS 200

typedef struct { u8 address[4], mask[4], router[4]; } SavedAddress;
static SavedAddress saved;
static u32 saved_changes;  // ip_config.changes when last saved
static bool settings_read;

static bool is_zero(const u8 *ip) { return !(ip[0] | ip[1] | ip[2] | ip[3]); }

static NTSTATUS saved_file(HANDLE *file, ACCESS_MASK access, ULONG disposition)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    RtlInitAnsiString(&name, SAVED_FILE);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    return NtCreateFile(file, access | SYNCHRONIZE, &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, disposition,
                        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
}

static void read_settings(void)
{
    settings_read = true;
    char *ini = ini_load();
    u8 address[4], mask[4] = { 255, 255, 255, 0 }, router[4] = { 0 };
    bool fixed = ini_ip(ini_value(ini, "NETCORE_IP"), address);
    ini_ip(ini_value(ini, "NETCORE_MASK"), mask);
    ini_ip(ini_value(ini, "NETCORE_GATEWAY"), router);
    ini_free(ini);
    if (fixed) {
        u32 flags = interrupts_off();
        ip_set(address, mask, router, IP_FIXED);
        interrupts_restore(flags);
        return;
    }

    HANDLE file;
    IO_STATUS_BLOCK io;
    LARGE_INTEGER offset = { .QuadPart = 0 };
    if (!NT_SUCCESS(saved_file(&file, GENERIC_READ, 1 /* FILE_OPEN */))) return;
    if (!NT_SUCCESS(NtReadFile(file, NULL, NULL, NULL, &io, &saved, sizeof saved, &offset)) || io.Information != sizeof saved)
        saved = (SavedAddress){ 0 };
    NtClose(file);
}

static void save_address(void)
{
    u32 flags = interrupts_off();
    IP_CONFIG now = ip_config;
    interrupts_restore(flags);
    if (now.changes == saved_changes || (now.source != IP_DHCP && now.source != IP_TITLE)) return;
    saved_changes = now.changes;

    SavedAddress next;
    bool changed = false;
    for (int i = 0; i < 4; i++) {
        next.address[i] = now.address[i], next.mask[i] = now.mask[i], next.router[i] = now.router[i];
        changed |= next.address[i] != saved.address[i] || next.mask[i] != saved.mask[i] || next.router[i] != saved.router[i];
    }
    if (!changed) return;
    saved = next;
    HANDLE file;
    IO_STATUS_BLOCK io;
    if (!NT_SUCCESS(saved_file(&file, GENERIC_WRITE, 5 /* FILE_OVERWRITE_IF */))) return;
    NtWriteFile(file, NULL, NULL, NULL, &io, &saved, sizeof saved, NULL);
    NtClose(file);
}

// Takes in what has arrived, and lets others run for a moment. The caller
// waits for no datagram yet, so any there is is a late one.
static void receive_a_little(void)
{
    nic_udp_recv(NULL, NULL, 0);
    wait_for_frames();
}

int address_resolve(NET_PEER *peer)
{
    for (int i = 0; i < ARP_TRIES; i++) {
        nic_restart_if_starved();
        u32 start = now_ms(), flags = interrupts_off();
        int result = ip_resolve(peer);
        interrupts_restore(flags);
        if (!result) return 0;
        while (now_ms() - start < ARP_WAIT_MS) {
            receive_a_little();
            flags = interrupts_off();
            // Asking again sends another question, so look without: known now?
            bool known = ip_resolved();
            interrupts_restore(flags);
            if (known) break;
        }
    }
    u32 flags = interrupts_off();
    int result = ip_resolve(peer);
    interrupts_restore(flags);
    return result;
}

static void tick(void)
{
    u32 flags = interrupts_off();
    ip_tick();
    interrupts_restore(flags);
}

static void use(const u8 *address, const u8 *mask, const u8 *router, IP_SOURCE source)
{
    u32 flags = interrupts_off();
    ip_set(address, mask, router, source);
    interrupts_restore(flags);
}

int address_up(void)
{
    if (!nic_up()) return -1;
    bool passive = KeGetCurrentIrql() == PASSIVE_LEVEL;
    if (!settings_read && passive) read_settings();
    if (ip_config.source != IP_NONE) return 0;  // also one the title got meanwhile

    // Frames that came in while nobody looked (a full ring stops the receiver).
    nic_udp_recv(NULL, NULL, 0);
    nic_restart_if_starved();
    if (ip_config.source != IP_NONE) return 0;

    u32 flags = interrupts_off();
    ip_ask(is_zero(saved.address) ? NULL : saved.address);
    interrupts_restore(flags);
    for (u32 start = now_ms(); now_ms() - start < ANSWER_WAIT_MS && ip_config.source == IP_NONE;) {
        receive_a_little();
        tick();
    }
    if (ip_config.source != IP_NONE) {
        if (passive) save_address();
        return 0;
    }

    // No DHCP server. If the last network's router is there, it is the same
    // network: go on with the last address. Else take a link-local one, as a
    // PC on the other end of a direct cable does. DHCP is asked on, ever more
    // rarely (ip_tick from address_service).
    if (!is_zero(saved.address) && !is_zero(saved.router)) {
        use(saved.address, saved.mask, saved.router, IP_SAVED);
        NET_PEER router = { .port = 0 };
        for (int i = 0; i < 4; i++) router.ip[i] = saved.router[i];
        if (!address_resolve(&router)) return 0;
    }
    static const u8 mask[4] = { 255, 255, 0, 0 }, no_router[4];
    u8 address[4];
    ip_link_local(address);
    use(address, mask, no_router, IP_LINK_LOCAL);
    return 0;
}

void address_service(void)
{
    if (!nic_up() || ip_config.source == IP_NONE) return;
    // An answer may have come while nobody was reading; a full ring stops the receiver.
    nic_drain();
    nic_restart_if_starved();
    tick();
    save_address();
}
