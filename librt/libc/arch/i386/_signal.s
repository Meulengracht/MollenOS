; MollenOS
;
; Copyright 2011, Philip Meulengracht
;
; This program is free software: you can redistribute it and/or modify
; it under the terms of the GNU General Public License as published by
; the Free Software Foundation?, either version 3 of the License, or
; (at your option) any later version.
;
; This program is distributed in the hope that it will be useful,
; but WITHOUT ANY WARRANTY; without even the implied warranty of
; MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
; GNU General Public License for more details.
;
; You should have received a copy of the GNU General Public License
; along with this program.  If not, see <http://www.gnu.org/licenses/>.
;
;
; x86-32 Signal Code
;

bits 32

; The size of the area that FXSAVE writes. An XSAVE area starts with the same 512 bytes,
; and a header of 64 bytes follows
%define FXSAVE_SIZE     512
%define XSAVE_HEADER    64

; The largest alignment that a save needs. XSAVE faults when the address of the area is
; not a multiple of 64, and FXSAVE when it is not one of 16
%define AREA_ALIGNMENT  64

; CPUID leaf 1 shows in bit 27 of ecx whether the kernel has turned XSAVE on. Leaf 0xD
; gives the size of the area in ebx, for the register groups that the kernel has turned on
%define CPUID_FEATURES  1
%define CPUID_OSXSAVE   27
%define CPUID_XSAVE     0xD

; XGETBV reads XCR0, whose bits are the register groups that the kernel has turned on.
; This one is AVX, the upper halves of the YMM registers
%define XCR0_AVX        0x4

; The space for the four arguments of the C function
%define ARGUMENTS_SIZE  16

; The MXCSR value of a new thread: round to nearest, hide every SSE error
%define MXCSR_DEFAULT   0x1F80

; Offsets from the stack pointer once the general registers have been popped.
; They must match Context_t in os/context.h
%define CONTEXT_EFLAGS  32
%define CONTEXT_USERESP 36

global ___signalentry
extern _StdInvokeSignal

segment .data

; The size of the area for the extended registers, or 0 before the first signal. A size of
; FXSAVE_SIZE means that FXSAVE is used, and a larger one that XSAVE is used. The first
; signal asks CPUID and keeps the answer here, as each CPUID ends in the hypervisor when the
; system runs in a virtual machine. The answer never changes. Two threads that ask at the
; same time store the same value
signal_area_size: dd 0

segment .text

; void __signalentry(context_t* context (eax), size_t flags (ebx), void* argument0 (ecx), void* argument1 (edx))
; The kernel starts a signal handler here, between two instructions of a thread.
; The stack pointer is equal to eax. The context holds the general registers and
; the cpu flags of the interrupted code. The x87, SSE and AVX registers are not in it.
; They still hold the values of the interrupted code here, so they must be saved
; before any C code runs. All of them, as the interrupted code expected no call.
; When the handler does not return, the saved registers are left on the stack.
___signalentry:
    ; Keep the address of the context in a register that a function preserves
    mov ebp, esp

    ; CPUID and XGETBV overwrite eax, ebx, ecx and edx. The context has the values of the
    ; program, so esi and edi are free. The address in eax is also in ebp, and the last
    ; argument goes on the stack
    mov esi, ebx
    mov edi, ecx
    push edx

    mov eax, [signal_area_size]
    test eax, eax
    jnz .size_known

    mov eax, CPUID_FEATURES
    cpuid
    mov eax, FXSAVE_SIZE
    bt ecx, CPUID_OSXSAVE
    jnc .store_size
    mov eax, CPUID_XSAVE
    xor ecx, ecx
    cpuid
    mov eax, ebx
.store_size:
    mov [signal_area_size], eax

.size_known:
    sub esp, eax
    and esp, -AREA_ALIGNMENT
    cmp eax, FXSAVE_SIZE
    je .save_with_fxsave

    ; XSAVE writes only the first 8 bytes of the header, and keeps the bits of groups that
    ; are off there. XRSTOR faults on such a bit, and when bytes 8 to 23 are not zero. The
    ; stack can hold anything, so the header is cleared first
%assign offset 0
%rep XSAVE_HEADER / 4
    mov dword [esp + FXSAVE_SIZE + offset], 0
%assign offset offset + 4
%endrep

    ; Save every group that is on. XSAVE takes the groups in edx:eax, where XGETBV leaves
    ; the value of XCR0. The control values are saved too
    xor ecx, ecx
    xgetbv
    xsave [esp]

    ; Clear the upper halves of the ymm registers. SSE code can be slow while they are in
    ; use, and the handler has no use for the values of the program
    test al, XCR0_AVX
    jz .saved
    vzeroupper
    jmp .saved

.save_with_fxsave:
    ; FXSAVE writes the x87 registers, the xmm registers and their control values
    ; to memory
    fxsave [esp]

.saved:
    ; Start the handler with the normal control values. FNINIT sets the x87 control
    ; word to 0x37F. The direction flag must be clear for C code
    sub esp, ARGUMENTS_SIZE
    fninit
    mov dword [esp], MXCSR_DEFAULT
    ldmxcsr [esp]
    cld

    ; A C function takes its arguments from the stack, the first one lowest
    mov edx, [ebp - 4]
    mov [esp], ebp
    mov [esp + 4], esi
    mov [esp + 8], edi
    mov [esp + 12], edx
    call _StdInvokeSignal ; (context_t*, size_t, void*, void*)

    ; Load everything that was stored, with the instruction that fits the save
    cmp dword [signal_area_size], FXSAVE_SIZE
    je .load_with_fxrstor
    xor ecx, ecx
    xgetbv
    xrstor [esp + ARGUMENTS_SIZE]
    jmp .loaded
.load_with_fxrstor:
    fxrstor [esp + ARGUMENTS_SIZE]
.loaded:
    mov esp, ebp

    ; Restore the general registers from the context
    popad

    ; Restore the cpu flags. Only instructions that leave them alone may follow
    push dword [esp + CONTEXT_EFLAGS]
    popfd

    ; Switch to the stack of the interrupted code. The kernel has pushed the
    ; address of the next instruction there, so ret continues with it
    mov esp, [esp + CONTEXT_USERESP]
    ret
