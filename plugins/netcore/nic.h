#pragma once
// netcore internals: the MCPX driver (nic_mcpx.c), the virtual NIC (vnic.c)
// and the console's address (address.c, on ip.c).
#include "netcore.h"

int nic_init(void);
int nic_up(void);
void nic_stop(void);
u32 nic_link(void);
void nic_mac(u8 mac[6]);
int nic_send(const void *frame, u32 length);
int nic_udp_send(const NET_PEER *to, const void *data, u32 length);
int nic_udp_recv(NET_PEER *from, void *data, u32 capacity);
void nic_claim_udp(u16 port);
void nic_listen(u16 port, UDP_HEARD heard);
int nic_udp_send_from(u16 port, const NET_PEER *to, const void *data, u32 length);
void nic_drain(void);  // looks through the ring: ARP, DHCP, the title's frames

int address_up(void);
int address_resolve(NET_PEER *peer);
void address_service(void);
void nic_reading(int busy);
void wait_for_frames(void);
void nic_restart_if_starved(void);
int nic_frame_pending(u32 sequence);
void nic_timer_init(void);
u32 now_us(void);
extern NIC_STATS nic_stats;

// NIC interrupt ownership. connect is the kernel's KeConnectInterrupt (or a
// trampoline to it when netcore hooks that export).
void nic_use_interrupt(BOOLEAN (NTAPI *connect)(PKINTERRUPT));
int nic_owns_interrupt(void);
#define NIC_BUS_LEVEL 4  // the NIC's IRQ

// Interrupts off/on around anything that touches the rings or the virtual NIC.
static inline u32 interrupts_off(void)
{
    u32 flags;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(flags)::"memory");
    return flags;
}
static inline void interrupts_restore(u32 flags) { __asm__ volatile("push %0; popf" ::"r"(flags) : "memory", "cc"); }

// Real NIC side, for the virtual NIC (nic_mcpx.c).
void nic_use_registers(volatile u8 *base);  // where the chip's registers are mapped
// nic_send_locked (ip.h): nic_send with interrupts already off
void nic_arm_frames(void);  // keep the receive interrupt on: frames arrive for the title

// Virtual NIC for the title's own network stack (vnic.c).
extern VNIC_STATS vnic;
extern PKINTERRUPT volatile vnic_title_interrupt;
int vnic_install(void);
int vnic_receiving(void);
void vnic_receive(const u8 *frame, u32 flags, int by_reader);
void nic_share(void);     // the title gets the virtual NIC, whether the real one is up yet or not
int vnic_present(void);
void vnic_link_up(void);  // the real NIC came up: the title is told as its own would, by an interrupt
extern volatile u32 nic_interrupt_us;  // now_us() at the last real NIC interrupt
