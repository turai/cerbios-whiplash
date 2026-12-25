# Cerbios module loader stub. Appended to the overlay (runs from the overlay's
# last page) and called instead of the overlay init. Position independent:
# every kernel address comes from the data block, which `cerbios-pack` fills.
#
# 1. run the original overlay init
# 2. MmAllocateContiguousMemory(image_size): any physical address
# 3. kernel LZX decompressor (dest, rom_src, comp_size), the one the overlay uses
# 4. apply IMAGE_REL_BASED_HIGHLOW relocations (delta = base - link_base)
# 5. call entry(base) (stdcall)
        .text
        .globl stub
stub:
        call    1f
1:      pop     %eax
        lea     (data - 1b)(%eax), %eax
        pushal
        mov     %eax, %ebp                  # ebp = data block
        call    *D_OVL_INIT(%ebp)           # original overlay init (no args)
        mov     %eax, 28(%esp)              # keep its return value in eax

        cmpl    $0, D_COMP(%ebp)
        je      done                         # no module packed
        pushl   D_SIZE(%ebp)
        call    *D_ALLOC(%ebp)               # MmAllocateContiguousMemory
        test    %eax, %eax
        je      done
        mov     %eax, %ebx                   # ebx = base
        pushl   D_COMP(%ebp)
        pushl   D_ROM(%ebp)
        push    %ebx
        call    *D_LZX(%ebp)                 # stdcall (dest, src, size) -> al
        test    %al, %al
        je      done

        mov     D_ENTRY(%ebp), %eax
        add     %ebx, %eax
        push    %eax                         # entry address
        mov     %ebx, %edx
        sub     D_BASE(%ebp), %edx           # edx = delta
        mov     D_RELOC(%ebp), %esi
        add     %ebx, %esi                   # esi = cursor
        mov     D_RELOCSZ(%ebp), %edi
        add     %esi, %edi                   # edi = end
block:
        cmp     %edi, %esi
        jae     relocated
        mov     4(%esi), %ecx                # block size
        cmp     $8, %ecx
        jb      relocated
        add     %esi, %ecx
        push    %ecx                         # block end
        mov     (%esi), %eax
        add     %ebx, %eax                   # page address
        add     $8, %esi
entry:
        cmp     (%esp), %esi
        jae     block_end
        movzwl  (%esi), %ecx
        add     $2, %esi
        mov     %ecx, %ebp
        shr     $12, %ebp
        and     $0xfff, %ecx
        cmp     $3, %ebp
        jne     entry
        add     %edx, (%eax,%ecx)
        jmp     entry
block_end:
        pop     %esi
        jmp     block
relocated:
        pop     %eax
        push    %ebx
        call    *%eax                        # entry(base)
done:
        popal
        ret

        .set D_OVL_INIT, 0
        .set D_ALLOC, 4
        .set D_LZX, 8
        .set D_ROM, 12
        .set D_COMP, 16
        .set D_SIZE, 20
        .set D_ENTRY, 24
        .set D_RELOC, 28
        .set D_RELOCSZ, 32
        .set D_BASE, 36
        .balign 4
data:
        .ascii  "XVLD"                       # magic, overwritten by D_OVL_INIT
        .fill   9, 4, 0
