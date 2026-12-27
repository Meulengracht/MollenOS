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
; x86-64 Signal Code
;

bits 64
segment .text

; The size of the area that FXSAVE writes
%define FXSAVE_SIZE     512

; The space a function may use above its return address in the ms abi
%define HOME_SPACE      32

; The MXCSR value of a new thread: round to nearest, hide every SSE error
%define MXCSR_DEFAULT   0x1F80

; Offsets from the stack pointer once the general registers have been popped.
; They must match Context_t in os/context.h
%define CONTEXT_RFLAGS  32
%define CONTEXT_USERRSP 40

global __signalentry
extern StdInvokeSignal

; void __signalentry(context_t* context (rcx), size_t flags (rdx), void* argument0 (r8), void* argument1 (r9))
; The kernel starts a signal handler here, between two instructions of a thread.
; The stack pointer is equal to rcx. The context holds the general registers and
; the cpu flags of the interrupted code. The x87 and SSE registers are not in it.
; They still hold the values of the interrupted code here, so they must be saved
; before any C code runs. All of them, as the interrupted code expected no call.
; When the handler does not return, the saved registers are left on the stack.
__signalentry:
    ; Keep the address of the context in a register that a function preserves
    mov rbx, rsp

    ; FXSAVE writes the x87 registers, the xmm registers and their control values
    ; to memory. The address must be a multiple of 16
    sub rsp, FXSAVE_SIZE
    and rsp, -16
    fxsave64 [rsp]

    ; Start the handler with the normal control values. FNINIT sets the x87 control
    ; word to 0x37F. The direction flag must be clear for C code
    sub rsp, HOME_SPACE
    fninit
    mov dword [rsp], MXCSR_DEFAULT
    ldmxcsr [rsp]
    cld

    ; The stack is aligned to 16 bytes here, and the arguments are still in place
    call StdInvokeSignal ; (context_t*, size_t, void*, void*)

    ; Load everything FXSAVE has stored
    fxrstor64 [rsp + HOME_SPACE]
    mov rsp, rbx

    ; Restore the general registers from the context
    pop rdi
    pop rsi
    pop rbp
    add rsp, 8 ; skip rsp
    pop rbx
    pop rdx
    pop rcx
    pop rax
    
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    
    ; Restore the cpu flags. Only instructions that leave them alone may follow
    push qword [rsp + CONTEXT_RFLAGS]
    popfq

    ; Switch to the stack of the interrupted code. The kernel has pushed the
    ; address of the next instruction there, so ret continues with it
    mov rsp, [rsp + CONTEXT_USERRSP]
    ret
