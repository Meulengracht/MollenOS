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
segment .text

; The size of the area that FXSAVE writes
%define FXSAVE_SIZE     512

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

; void __signalentry(context_t* context (eax), size_t flags (ebx), void* argument0 (ecx), void* argument1 (edx))
; The kernel starts a signal handler here, between two instructions of a thread.
; The stack pointer is equal to eax. The context holds the general registers and
; the cpu flags of the interrupted code. The x87 and SSE registers are not in it.
; They still hold the values of the interrupted code here, so they must be saved
; before any C code runs. All of them, as the interrupted code expected no call.
; When the handler does not return, the saved registers are left on the stack.
___signalentry:
    ; Keep the address of the context in a register that a function preserves
    mov ebp, esp

    ; FXSAVE writes the x87 registers, the xmm registers and their control values
    ; to memory. The address must be a multiple of 16
    sub esp, FXSAVE_SIZE
    and esp, -16
    fxsave [esp]

    ; Start the handler with the normal control values. FNINIT sets the x87 control
    ; word to 0x37F. The direction flag must be clear for C code
    sub esp, ARGUMENTS_SIZE
    fninit
    mov dword [esp], MXCSR_DEFAULT
    ldmxcsr [esp]
    cld

    ; A C function takes its arguments from the stack, the first one lowest
    mov [esp], eax
    mov [esp + 4], ebx
    mov [esp + 8], ecx
    mov [esp + 12], edx
    call _StdInvokeSignal ; (context_t*, size_t, void*, void*)

    ; Load everything FXSAVE has stored
    fxrstor [esp + ARGUMENTS_SIZE]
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
