# XDK network driver survey (for the virtual-NIC plan)

Source: `xnet*.lib` / `xonline*.lib` from 14 XDK builds (3223.1 .. 5849.17),
extracted to `~/Development/xdk-xnet/` (objects grouped in `_objs/`, see
`_objs/index.txt`). No `xeth*.lib` exists in any of these SDKs.

## Where the driver lives

`xnet.lib` members (5849): `nicx.obj` (Xbox NIC driver), `halx.obj` (HAL glue:
time, IRQL, stats), `enet.obj` (Ethernet layer), plus the IP/TCP/UDP/DNS
stack. `xonline*.lib` embeds the same objects. 3223.1 and 3521.1 have no
`nicx.obj` (driver lives elsewhere; not yet examined).

96 distinct `nicx.obj` builds exist (debug/release/secure/n/online variants
per SDK); 15 distinct `halx.obj`.

## Kernel imports of nicx.obj (identical across all 96 builds)

| Import | Purpose (inferred) |
|---|---|
| HalGetInterruptVector, KeInitializeInterrupt, KeConnectInterrupt, KeDisconnectInterrupt | NIC IRQ hookup |
| KeInitializeDpc, KeInsertQueueDpc, KeRemoveQueueDpc, KeRaiseIrqlToDpcLevel | ISR -> DPC |
| PhyInitialize, PhyGetLinkState | PHY reset / link (implemented in the kernel) |
| MmAllocateContiguousMemoryEx, MmFreeContiguousMemory, MmGetPhysicalAddress, MmLockUnlockBufferPages | DMA descriptor rings and packet buffers |
| HalRegisterShutdownNotification | stop NIC on reboot |
| KeStallExecutionProcessor | register polling delays |

Every one of these is a kernel export, so IRQ delivery, PHY reset and DMA
memory can be intercepted generically, without patching titles.

## MMIO register accesses (base 0xFEF00000)

Production titles use XDK 4034..5960; surveyed production builds: 4361, 4627,
5344, 5558, 5558.2, 5659, 5788, 5849, 5849.6x, 5933 (pre-launch 3xxx ignored).

Accesses are absolute (`mov %eax, 0xfef00110`), via a register loaded with
0xFEF00000 (release), or via a stack local holding 0xFEF00000 that is reloaded
before each access (debug). The scanner follows all three.

Union over production builds, 26 registers (plus 08C 090 0A0 0B0 0B8 18C,
written with `movl $imm, abs` which the first scan missed; 32 in total) (r = read, w = write):

`000rw 004w 008w 080rw 084w 088rw 094w 098rw 09cw 0a4w 0a8w 0acw 0b4w 0bcw
100w 104w 108w 10cw 110w 13cw 140w 144rw 180rw 184w 188rw 200w`

| Builds | Registers | Lacks |
|---|---|---|
| 4361, 4627 debug | 22 | 0b4 0bc 13c 140 |
| 4361, 4627, 5344 release | 13 | 008 080 088 098 0a4 100 104 108 10c 144 180 184 200 |
| 5344 debug | 12 | as release + 004 |
| 5558 .. 5933 release | 16 | 008 080 088 098 0a4 10c 144 180 184 200 |
| 5558 .. 5933 debug | 15 | as release + 004 |

Notes:
- The MII/PHY block (180, 184, 188) and 080/088/098/144/200 are only
  touched by the 4361/4627 debug drivers (NicMiiInterrupt etc.); release and
  later drivers leave PHY management to the kernel (PhyInitialize /
  PhyGetLinkState). Verified for 5849: no access at those offsets in any form.
- 100/104/108 appear from 5558 on (release and debug); 0b4/0bc/13c/140 in
  release builds.
- Reads are rare: 000 (interrupt status), 080/088/098/144/180/188 (debug only).
- Register meanings still to be established per driver function (symbols are
  present: NicIsr, NicProcessIsr, NicRecvInterrupt, NicXmitInterrupt,
  NicMiiInterrupt, NicStartXmitRecv, NicStopXmitRecv, ...).

## Register map

The register values the XDK driver writes match the publicly documented
register layout of the NVIDIA nForce Ethernet controller (Linux `forcedeth`
driver, register names below follow it). The MCPX NIC is that controller; the
constants in the XDK code (1518 buffer size, filter flags, deferral defaults,
PHY address/valid, MII clock) confirm the match independently of the names.

Usage is from the 4361 debug driver (`nicx.obj`, functions named), checked
against 5849 release.

| Off | Name (forcedeth) | XDK usage |
|---|---|---|
| 000 | IrqStatus | read in DPC, written back to acknowledge (write-1-to-clear) |
| 004 | IrqMask | 0 at init/ISR entry, 0x5F to enable (DPC, end of init) |
| 008 | UnknownSetupReg6 | 0 at init |
| 080 | Misc1 | 0x3B0F3E at init; read-modify-write in NicMiiInterrupt (duplex) |
| 084 | TransmitterControl | 1 = start, 0 = stop |
| 088 | TransmitterStatus | read (busy) when stopping; written back at init |
| 08C | PacketFilterFlags | 0x7F0020 (always + my MAC) |
| 090 | OffloadConfig | 0x5EE (1518 byte rx buffers) |
| 094 | ReceiverControl | 1 = start, 0 = stop |
| 098 | ReceiverStatus | read (busy) when stopping; written back at init |
| 09C | RandomSeed | random value at init |
| 0A0 | TxDeferral | 0x16070F |
| 0A4 | RxDeferral | 0x16 |
| 0A8/0AC | MacAddrA/B | station MAC |
| 0B0/0B4 | MulticastAddrA/B | 0xFFFFFFFF / 0xFFFF |
| 0B8/0BC | MulticastMaskA/B | 0xFFFFFFFF / 0xFFFF |
| 100 | TxRingPhysAddr | physical address of tx descriptor ring |
| 104 | RxRingPhysAddr | physical address of rx descriptor ring |
| 108 | RingSizes | (rx-1)<<16 \| (tx-1) |
| 10C | (unknown) | 0 at init |
| 110 | LinkSpeed | 0 at init/stop; set with 0x10000 (force) on start |
| 13C/140 | UnknownSetupReg3/? | 0x300010 |
| 144 | TxRxControl | 0x10 reset, 0 clear, 1 kick (NicXmit, NicTimer, NicFlush), 2/3/4 start/stop/idle states, polled when stopping |
| 180 | MIIStatus | read + write-back (ack) in DPC and init |
| 184 | MIIMask | 0 at init, 8 to enable link interrupts |
| 188 | AdapterControl | 0x1040000 (PHY addr 1, PHY valid); read-modify-write |
| 18C | MIISpeed | 0x105 |
| 200 | WakeUpFlags | 0 at init |

Descriptors (forcedeth "v1" format, 8 bytes, confirmed):

| Off | Field |
|---|---|
| +0 | u32 buffer physical address |
| +4 | u32 flaglen: bits 0..15 = length - 1, bits 16..31 = flags; bit 31 = owned by NIC |

NicRecvInterrupt re-arms rx descriptors with flaglen = 0x800007FD (owned,
2046-byte buffer); NicXmitInterrupt reads tx status from the upper 16 bits
(+6) and the length from +4.

### Functions touching the chip (4361 debug)

- NicInit: reset (144=0x10), clear irq/mask, program MAC, filters, offload,
  deferral, ring addresses and sizes, PHY setup, enable irqs (004=0x5F).
- NicStartXmitRecv / NicStopXmitRecv: link speed, tx/rx control, poll busy.
- NicProcessDpc: ack MII status and irq status, re-enable irqs.
- NicMiiInterrupt: read adapter control, update Misc1 duplex bits.
- NicXmit / NicTimer / NicFlush: kick (144=1).

## Implications for trap-and-emulate

- One NIC model (same MCPX silicon on all boards); differences between XDKs
  are which registers each driver version programs, not hardware variants.
- The register set is small: 26 registers across all production drivers,
  12-22 per driver build.
- IRQ delivery can go through the hooked KeConnectInterrupt instead of the real
  vector; PHY reset through the kernel's own PhyInitialize.
- DMA: drivers hand physical ring addresses to the chip (100/104/108), so the
  virtual NIC must walk the title's descriptor rings in RAM: on a kick
  (144=1) consume tx descriptors and send them via the real NIC; deliver
  received frames into the title's rx descriptors and raise IrqStatus bits.
- The register semantics are documented publicly (forcedeth), so the virtual
  NIC can model the controller rather than just the observed accesses.
