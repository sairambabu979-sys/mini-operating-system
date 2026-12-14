; SPDX-License-Identifier: MIT
;
; Startup code for the other CPUs (docs/design/smp.md).
;
; Never run where it is linked: smp.c copies ap_start..ap_start_end to a
; page below 1 MiB and sends the CPU a startup IPI naming that page. The
; CPU starts at the page's first byte in real mode, with CS = page * 256
; (the CS base is the page's address) and IP = 0.
;
; Everything here is addressed relative to ap_start, so the copy runs
; wherever it lands, and the blob needs no relocations: the code works out
; the two addresses that depend on the page from CS. What changes from CPU
; to CPU is in the data block at the end, which smp.c fills in.
;
; Like stage 2, it goes from real mode to long mode in one step: setting
; CR0.PE and CR0.PG together with EFER.LME activates long mode. The startup
; page tables map the low 2 MiB at their own address, for the instructions
; after paging comes on, and the kernel half as the kernel's tables do.
; Caching stays as INIT left it (CR0.CD set) until ap_entry() loads the
; boot CPU's CR0.

bits 16

%include "asm-offsets.inc"

CR0_PE   equ 1 << 0
CR0_PG   equ 1 << 31
CR4_PAE  equ 1 << 5
MSR_EFER equ 0xC0000080
EFER_LME equ 1 << 8
EFER_NXE equ 1 << 11            ; before paging: the kernel's tables set NX bits
SEL_CODE equ 0x08               ; in the GDT below
SEL_DATA equ 0x10

; In .rodata: it is copied, never run in place, and .text's checks
; (tools/check_kernel.py) would read 16-bit code as 64-bit.
section .rodata

global ap_start
global ap_start_data
global ap_start_end

align 16
ap_start:
    cli
    cld
    mov     ax, cs
    mov     ds, ax
    xor     ebx, ebx
    mov     bx, ax
    shl     ebx, 4                          ; EBX = this page's physical address
    lea     eax, [ebx + gdt - ap_start]
    mov     [gdtr - ap_start + 2], eax
    lea     eax, [ebx + long_mode - ap_start]
    mov     [far_jump - ap_start], eax
    o32 lgdt [gdtr - ap_start]              ; o32: a 32-bit base, not 24 bits
    mov     eax, CR4_PAE
    mov     cr4, eax
    mov     eax, [ap_start_data - ap_start + AP_DATA_CR3]
    mov     cr3, eax
    mov     ecx, MSR_EFER
    rdmsr
    or      eax, EFER_LME | EFER_NXE
    wrmsr
    mov     eax, cr0
    or      eax, CR0_PE | CR0_PG
    mov     cr0, eax
    jmp     dword far [far_jump - ap_start]

bits 64
long_mode:
    mov     ax, SEL_DATA
    mov     ds, ax
    mov     es, ax
    mov     ss, ax
    mov     rsp, [rel ap_start_data + AP_DATA_STACK]
    mov     edi, [rel ap_start_data + AP_DATA_CPU]
    xor     ebp, ebp                        ; ends backtraces
    call    [rel ap_start_data + AP_DATA_ENTRY] ; ap_entry(cpu) does not return
    ud2

align 8
gdt:
    dq      0                               ; null
    dq      0x00AF9A000000FFFF              ; SEL_CODE: 64-bit code, DPL 0
    dq      0x00CF92000000FFFF              ; SEL_DATA: flat data
gdt_end:
gdtr:
    dw      gdt_end - gdt - 1
    dd      0                               ; base: set above
far_jump:
    dd      0                               ; offset: set above
    dw      SEL_CODE

align 8
ap_start_data:                              ; struct ap_start_data, filled in by smp.c
    times   AP_DATA_SIZE db 0
ap_start_end:
