#pragma once
/* mmiotrap: make one 4 KB page of MCPX registers fault for everyone, and
 * emulate the accesses in a page-fault hook. Used by netcore's virtual NIC
 * (the NIC at 0xFEF00000) and by usbpad (USB0 at 0xFED00000); header-only,
 * like titlehook.h, so each plugin has its own copy and they cooperate
 * through the page tables:
 *
 * - The kernel maps 0xFEC00000..0xFEFFFFFF as one 4 MB page. The first
 *   plugin to call mmio_table() replaces it with a page table of 4 KB pages
 *   (same flags) and maps that table at MMIO_TABLE (the block's last page,
 *   which nothing decodes), so a later plugin finds it there and only edits
 *   its own entries. Every kernel init rebuilds the page directory, so this
 *   lasts until the next quick reboot.
 * - Each plugin hooks the page fault with MMIO_PAGE_FAULT_STUB: a fault on
 *   its page goes to its handler, any other to whatever was hooked before.
 * - mmio_emulate() decodes the instruction (the forms the XDK's drivers, Halo
 *   2's XNET and the kernel's PHY code use) and does the access through the
 *   plugin's read/write callbacks.
 *
 * Addresses used in the block, so plugins do not collide:
 *   0xFED00000 USB0 (trapped by usbpad), 0xFED01000 its alias,
 *   0xFEF00000 NIC (trapped by netcore), 0xFEF01000 its alias,
 *   0xFEFF4000..0xFEFF7FFF usbpad's windows, 0xFEFFC000..0xFEFFEFFF netcore's,
 *   0xFEFFF000 the table itself.
 *
 * All of it with interrupts off: one CPU, and the page fault arrives through
 * an interrupt gate. */
#include <xboxkrnl/xboxkrnl.h>

#ifndef NETCORE_TYPES
#define NETCORE_TYPES
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
#endif

#define MMIO_LARGE_PAGE 0xFEC00000u
#define MMIO_TABLE 0xFEFFF000u
#define MMIO_PDE ((volatile u32 *)0xC0300000u + (MMIO_LARGE_PAGE >> 22))
#define MMIO_PTE(va) ((volatile u32 *)MMIO_TABLE + (((va) - MMIO_LARGE_PAGE) >> 12))
#define MMIO_RAM_FLAGS 0x63u  // present, writable, accessed, dirty; cached

// The faulting context, as pushal leaves it under the CPU's frame.
typedef struct {
    u32 r[8];  // edi esi ebp esp ebx edx ecx eax
    u32 error, eip, cs, eflags;
} MmioFrame;

static inline u32 mmio_interrupts_off(void)
{
    u32 flags;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(flags)::"memory");
    return flags;
}
static inline void mmio_interrupts_restore(u32 flags) { __asm__ volatile("push %0; popf" ::"r"(flags) : "memory", "cc"); }
static inline void mmio_flush(u32 va) { __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory"); }

/* The block as 4 KB pages: splits the kernel's large page the first time.
 * Returns 0, or why not (1: the PDE is neither the large page measured on
 * Cerbios 3.1.0 nor a table made here, 2: no memory). */
static inline int mmio_table(void)
{
    volatile u32 *pde = MMIO_PDE;
    u32 large = *pde;
    if (!(large & 0x80)) {
        // A table already: made by mmio_table() if it maps itself.
        if ((large & 1) && (*MMIO_PTE(MMIO_TABLE) & ~0xFFFu) == (large & ~0xFFFu)) return 0;
        return 1;
    }
    if ((large & 0xFFC00081u) != (MMIO_LARGE_PAGE | 0x81)) return 1;
    u32 *table = MmAllocateContiguousMemoryEx(4096, 0, 0x03FFFFFF, 4096, PAGE_READWRITE);
    if (!table) return 2;
    u32 flags = large & 0x7F;  // the large page's (present, writable, uncached, ...), minus its size bit
    for (u32 i = 0; i < 1024; i++) table[i] = (MMIO_LARGE_PAGE + i * 4096) | flags;
    u32 physical = (u32)MmGetPhysicalAddress(table);
    table[1023] = physical | MMIO_RAM_FLAGS;
    u32 saved = mmio_interrupts_off();
    *pde = physical | MMIO_RAM_FLAGS;
    __asm__ volatile("mov %%cr3, %%eax; mov %%eax, %%cr3" ::: "eax", "memory");
    mmio_interrupts_restore(saved);
    return 0;
}

/* Makes page (a register page in the block) fault, and maps the registers at
 * alias instead. */
static inline void mmio_trap_page(u32 page, u32 alias)
{
    u32 saved = mmio_interrupts_off();
    u32 flags = *MMIO_PTE(page) & 0xFFF;
    *MMIO_PTE(alias) = page | flags;
    *MMIO_PTE(page) = 0;
    mmio_flush(page);
    mmio_flush(alias);
    mmio_interrupts_restore(saved);
}

/* Undoes mmio_trap_page (the table stays). */
static inline void mmio_untrap_page(u32 page, u32 alias)
{
    u32 saved = mmio_interrupts_off();
    *MMIO_PTE(page) = *MMIO_PTE(alias);
    *MMIO_PTE(alias) = alias | (*MMIO_PTE(page) & 0xFFF);
    mmio_flush(page);
    mmio_flush(alias);
    mmio_interrupts_restore(saved);
}

/* Maps the RAM page holding physical address at window (a page in the block
 * reserved for the caller) and returns the address's place there. Interrupts
 * off: the mapping is shared by whoever runs next. */
static inline void *mmio_window(u32 window, u32 address)
{
    *MMIO_PTE(window) = (address & ~0xFFFu) | MMIO_RAM_FLAGS;
    mmio_flush(window);
    return (void *)(window + (address & 0xFFF));
}

/* Hooks the page fault: *old gets the handler before. Returns 0, or 1 if the
 * IDT is not what was measured. */
static inline int mmio_hook_page_fault(void (*handler)(void), void **old)
{
    struct __attribute__((packed)) { u16 limit; u8 *base; } idt;
    __asm__ volatile("sidt %0" : "=m"(idt));
    u8 *gate = idt.base + 14 * 8;
    if (idt.limit < 14 * 8 + 7 || gate[5] != 0x8E) return 1;  // a present ring-0 interrupt gate
    u32 address = (u32)handler;
    u32 saved = mmio_interrupts_off();
    *old = (void *)(gate[0] | gate[1] << 8 | gate[6] << 16 | (u32)gate[7] << 24);
    gate[0] = (u8)address;
    gate[1] = (u8)(address >> 8);
    gate[6] = (u8)(address >> 16);
    gate[7] = (u8)(address >> 24);
    mmio_interrupts_restore(saved);
    return 0;
}

/* The page-fault hook: a fault inside page calls fault(MmioFrame *), which
 * returns nonzero when it handled it (and moved eip on); anything else goes
 * to old. */
#define MMIO_PAGE_FAULT_STUB(name, page, fault, old)                \
    __attribute__((naked)) static void name(void)                   \
    {                                                               \
        __asm__ volatile("pushl %%eax\n"                            \
                         "movl %%cr2, %%eax\n"                      \
                         "andl $0xFFFFF000, %%eax\n"                \
                         "cmpl %[pg], %%eax\n"                      \
                         "popl %%eax\n"                             \
                         "jne 1f\n"                                 \
                         "pushal\n"                                 \
                         "pushl %%esp\n"                            \
                         "call %P[fn]\n"                            \
                         "addl $4, %%esp\n"                         \
                         "testl %%eax, %%eax\n"                     \
                         "popal\n"                                  \
                         "jz 1f\n"                                  \
                         "addl $4, %%esp\n" /* the error code */    \
                         "iretl\n"                                  \
                         "1:\n"                                     \
                         "jmp *%[prev]\n"                           \
                         :                                          \
                         : [pg] "i"(page), [fn] "i"(fault), [prev] "m"(old)); \
    }

/* Emulates the access that faulted at offset in a trapped page. The forms:
 *   mov  8B /r, 89 /r, C7 /0, A1, A3
 *   test 85 /r, F7 /0, F6 /0 (byte)
 *   and  83 /4; or 83 /1, 81 /1
 *   and  23 /r, or 0B /r (into a register: RXDK's OHCI driver, netbrowse)
 * read/write see aligned 32-bit words; a byte access reads (and for a write
 * rewrites) the word around it. Returns 1 when done (eip moved on), 0 when
 * not (the access goes to the kernel's handler), -1 for an instruction it
 * does not decode. */
typedef u32 (*MmioRead)(MmioFrame *f, u32 word);
typedef void (*MmioWrite)(MmioFrame *f, u32 word, u32 value);

static inline u32 *mmio_register_operand(MmioFrame *f, u8 modrm)
{
    u32 r = modrm >> 3 & 7;
    return r == 4 ? NULL : &f->r[7 - r];  // never esp
}

// Length of a 32-bit ModRM memory operand (ModRM, SIB, displacement); 0 for a register operand.
static inline u32 mmio_operand_length(const u8 *p)
{
    u8 mod = p[0] >> 6, rm = p[0] & 7;
    if (mod == 3) return 0;
    u32 length = 1;
    if (rm == 4) {
        length++;
        if (mod == 0 && (p[1] & 7) == 5) length += 4;
    }
    if (mod == 0 && rm == 5) length += 4;
    if (mod == 1) length += 1;
    if (mod == 2) length += 4;
    return length;
}

static inline u32 mmio_parity_flag(u32 value)
{
    u32 bits = value & 0xFF;
    bits ^= bits >> 4;
    bits ^= bits >> 2;
    bits ^= bits >> 1;
    return bits & 1 ? 0 : 0x04;
}

static inline int mmio_emulate(MmioFrame *f, u32 offset, MmioRead read, MmioWrite write)
{
    enum { LOAD, STORE, TEST, AND, OR, REG_AND, REG_OR };
    const u8 *p = (const u8 *)f->eip;
    u32 length = 0, *operand = NULL, value = 0, size = 4;
    int op;
    u8 group = p[1] >> 3 & 7;  // the ModRM reg field, for the forms that use it as an opcode extension
    switch (p[0]) {
    case 0x8B: op = LOAD; break;
    case 0x89: op = STORE; break;
    case 0x85: op = TEST; break;
    case 0x23: op = REG_AND; break;
    case 0x0B: op = REG_OR; break;
    case 0xC7: op = STORE; if (group) return -1; break;
    case 0xF7: op = TEST; if (group) return -1; break;
    case 0xF6: op = TEST; size = 1; if (group) return -1; break;
    case 0x81:
    case 0x83: op = group == 1 ? OR : group == 4 ? AND : -1; if (op < 0) return -1; break;
    case 0xA1: op = LOAD; break;
    case 0xA3: op = STORE; break;
    default: return -1;
    }
    if (p[0] == 0xA1 || p[0] == 0xA3) {
        length = 5;
        operand = &f->r[7];  // eax
        value = *operand;
    } else {
        length = mmio_operand_length(p + 1);
        if (!length) return -1;
        length += 1;
        switch (p[0]) {
        case 0x8B: case 0x89: case 0x85: case 0x23: case 0x0B:
            operand = mmio_register_operand(f, p[1]);
            if (!operand) return -1;
            value = *operand;
            break;
        case 0xC7: case 0xF7: case 0x81: value = *(const u32 *)(p + length); length += 4; break;
        case 0xF6: value = p[length]; length += 1; break;
        case 0x83: value = (u32)(int)(signed char)p[length]; length += 1; break;
        }
    }
    if (size == 4 && offset & 3) return 0;

    u32 word = offset & ~3u, shift = (offset & 3) * 8, mask = size == 4 ? ~0u : 0xFFu << shift;
    u32 current = op != STORE || size != 4 ? read(f, word) : 0;
    u32 result;  // in the accessed width, at bit 0
    u32 data = (current & mask) >> shift;
    switch (op) {
    case LOAD: *operand = data; result = data; break;
    case STORE: result = value; break;
    case TEST: result = data & value; break;
    case AND: case REG_AND: result = data & value; break;
    default: result = data | value; break;  // OR, REG_OR
    }
    if (op == REG_AND || op == REG_OR) *operand = result;
    if (size == 1) result &= 0xFF;
    if (op == STORE || op == AND || op == OR) write(f, word, (current & ~mask) | (result << shift & mask));
    if (op == TEST || op == AND || op == OR || op == REG_AND || op == REG_OR) {
        u32 top = size == 4 ? 0x80000000u : 0x80u;
        u32 flags = mmio_parity_flag(result) | (result ? 0 : 0x40) | (result & top ? 0x80 : 0);  // PF ZF SF; CF OF cleared
        f->eflags = (f->eflags & ~0x8D5u) | flags;
    }
    f->eip += length;
    return 1;
}
