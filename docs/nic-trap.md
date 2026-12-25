# Trapping the NIC registers (0xFEF00000) in the Cerbios kernel

Goal: make the title's NIC driver (XDK `nicx.obj`) fault on every access to the
NIC registers, emulate the access in a page-fault hook, and keep the real chip
for the kernel (AoE/netiso). Addresses are for the Cerbios v3.1.0 Beta kernel
(`krnl.img`, base 0x80010000). See also `xdk-nic-driver.md`, `cerbios-vdisk.md`.

## Current mapping

- Titles and the kernel both run in ring 0 with one address space, so "not
  present for the title" means not present for everyone. Kernel code that
  needs the real chip must use a second mapping (alias, below).
- MM init `0x80023DAA` (called from `0x800215D8`, on every kernel init,
  including the quick reboot at each title launch) clears PDEs 0..0x1FF and
  rebuilds 0xF0000000..0xFFFFFFFF as 4 MB large pages:
  - PDE 0xC0300F00..F7C = 0xF00000EB + n*4MB
  - PDE 0xC0300F80..FF8 = same | 0x18 (PCD|PWT, uncached)
  - So 0xFEF00000 lives in large page PDE 0xC0300FEC = 0xFEC000FB
    (0xFEC00000..0xFEFFFFFF, which also holds the other MCPX MMIO).
- The same function then loads the overlay (call `0x80023C96` at
  `0x80023EC9`). The overlay's init therefore runs after the PD rebuild on
  every boot, which makes it the place to split the page and hook #PF.

## Page-fault path

- IDT: static in .data at 0x80042750, 0x40 vectors (limit 0x1FF). The image
  stores each gate with words +2/+6 swapped; `0x800215ED` swaps them at init,
  then `lidt` (0x8001DFDF cold boot, 0x80058841 other path). .data is restored
  from a pristine copy on each init (`0x8001DFB3`), so a runtime IDT patch has
  to be redone each boot (the overlay init does this).
- Vector 14 → `0x80020DEC`: builds a KTRAP_FRAME, reads CR2, calls
  MmAccessFault `0x800253A7(store, va, frame)`, on failure raises
  STATUS_ACCESS_VIOLATION / bugcheck.

## Kernel users of 0xFEF00000

| Address | What | Action |
|---|---|---|
| 0x8003471A (ord 253) | PhyInitialize | rebase to alias |
| 0x800348C1 (ord 252) | PhyGetLinkState | rebase to alias |
| 0x80058506 | PCI resource descriptor (BAR value, not an access) | none |

## Implementation (netcore `vnic.c`)

Done by netcore (`plugins/netcore`, the NIC layer netiso uses), not the
overlay: the first time a plugin brings the NIC up in a boot (the first disc read, before any title code), so only when an image is
mounted. Without one the title keeps the real NIC. Differences from the
original plan below: the page table comes from MmAllocateContiguousMemoryEx;
kernel code is not patched to use the alias. Instead the fault handler passes
every access made from EIP >= 0x80000000 (the kernel's PhyInitialize and
PhyGetLinkState) through to the chip, and MII and PHY registers 0x180..0x197 from
anyone. The kernel's PHY code (0x80034567..) also uses `test` (85 /r,
F7 /0) on 0x190, so those are decoded too; that was the first hardware
crash (bugcheck 0x1E at 0x800345A7). Halo 2's XNET (its own driver build, not
one of the surveyed libraries) adds `testb` (F6 /0, byte access), `and`/`or`
with immediates (83 /4, 83 /1, 81 /1) and polls 0x144 for the idle bit
(0x08): the second crash (0x1E at 0x003D5E7A, `testb $1, 0xfef00098`). Its interrupt DPC
(0x3D66FF) loops while IRQ_STATUS is nonzero and kicks the transmitter on
every pass, so a kick must raise TX_OK only when a frame actually went (a
hang at DISPATCH otherwise, the third run). Title packet buffers are ordinary memory, not
mapped at 0x80000000 | physical: copying through that faulted inside the page
fault handler (the fourth hang; found in xemu with gdb: KD stuck on the serial
port after a fault at 0x80313046). Rings and buffers are now reached through
a window in the top pages of the split page table (0xFEFFC000..). The title's interrupt is delivered from a DPC at its own IRQL by
calling its service routine. All ring and model state changes with
interrupts off (one CPU). Counters (netcore's VNIC_STATS) go to the netiso stats snapshot
("virtual NIC ...").

The page table, the window pages, the `#PF` hook and the instruction decoder
are now shared in `plugins/mmiotrap.h`, which `usbpad` uses as well to trap
the USB controller (0xFED00000, alias 0xFED01000). The first plugin to need
it splits the large page; the table maps itself at the block's last page
(0xFEFFF000), so a later plugin finds and reuses it. Each trapped page gets its
own `#PF` stub, chained: a stub handles faults on its page and passes the rest
on. Window pages: usbpad 0xFEFF4000..0xFEFF7FFF, netcore 0xFEFFC000..0xFEFFEFFF.

## Original plan

Done from the overlay init, every boot (after `0x80023DAA`):

1. Page table: one 4 KB page inside the grown overlay. The overlay is
   physically contiguous at 0x67000, so phys = va - 0x80000000. Fill PTE i =
   (0xFEC00000 + i*0x1000) | 0x7B (P RW PWT PCD A D), except:
   - PTE for 0xFEF00000 = 0 (not present) → the title traps
   - PTE for 0xFEF01000 = 0xFEF00000 | 0x7B → the alias used by the kernel
     (nothing lives at 0xFEF01000; the NIC BAR is 1 KB).
2. PDE 0xC0300FEC = page_table_phys | 0x63; reload CR3 (flushes the
   global-less large-page TLB entry).
3. IDT[14] → stub in the overlay:
   - if CR2 is not in 0xFEF00000..0xFEF00FFF: `jmp 0x80020DEC` (stack
     untouched, error code still on it).
   - otherwise decode the instruction at the faulting EIP, emulate it
     against the virtual NIC model, set EIP past it, drop the error code,
     `iretd`.
4. Patch PhyInitialize / PhyGetLinkState to use 0xFEF01000.

The instruction decoder only needs 32-bit memory moves. Survey of all 96
`nicx.obj` builds: every NIC register access is `mov` r32/imm32 <-> m32 in
one of these encodings: `8B /r`, `89 /r`, `C7 /0`, `A1`, `A3` (absolute,
`[reg]`, `[reg+disp]`). No read-modify-write, no byte/word accesses, no
string ops. Anything else at the NIC page -> fall through to the kernel
handler (crash with a clear signature, not silent corruption).

Cost: one trap per register access, about a microsecond. Drivers touch
registers a few times per packet (kick 0x144, IRQ ack 0x000), so this is fine.

## Open items

- Confirm that the overlay init runs before any title code on the quick-reboot
  path (it should: same MM init function).
- Check that nothing else maps 0xFEC00000..0xFEFFFFFF with MmMapIoSpace
  expecting a large page (titles use fixed addresses; the PT keeps every other
  page identity-mapped).
