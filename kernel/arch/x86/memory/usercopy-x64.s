; MollenOS
;
; Copyright 2026, Philip Meulengracht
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
; Copies between kernel memory and the memory of a program. Only the instructions in this
; file may touch a program's page, as the page fault handler looks at the address of the
; instruction (components/usercopy.c):
; - A fault between NameBegin and NameEnd is one of a copy. When the page cannot be used, the
;   handler continues at NameExit, which ends the copy with an error.
; - The name says whether the handler may fill a missing page. Filling can sleep.
;
; Nothing but the copy may stand between the two labels. Every access must be one that can be
; repeated: a fault leaves the registers as they are, and the same instruction runs again.

bits 64
segment .text

; Copies of this many bytes and more use a string instruction, which starts slowly
%define STRING_LENGTH 256

%macro USER_COPY 1
global %1
global %1Begin
global %1End
global %1Exit

; int %1(void* destination, const void* source, size_t length)
; Returns 0 when everything was copied, and 1 when a page could not be used. What was copied
; until then stays. rdi and rsi belong to the caller, so r10 and r11 keep them
%1:
    mov r10, rdi
    mov r11, rsi
    mov rdi, rcx
    mov rsi, rdx
    mov rcx, r8
    shr rcx, 3
    jz %%tail

    ; The program can have set the direction flag before it called the kernel
    cld
    cmp r8, STRING_LENGTH
    jae %%string

%1Begin:
%%words:
    mov rax, [rsi]
    mov [rdi], rax
    add rsi, 8
    add rdi, 8
    dec rcx
    jnz %%words
    jmp %%tail

%%string:
    rep movsq

%%tail:
    and r8d, 7
    jz %%done

%%bytes:
    mov al, [rsi]
    mov [rdi], al
    inc rsi
    inc rdi
    dec r8d
    jnz %%bytes
%1End:

%%done:
    xor eax, eax
    mov rdi, r10
    mov rsi, r11
    ret

%1Exit:
    mov eax, 1
    mov rdi, r10
    mov rsi, r11
    ret
%endmacro

    USER_COPY CopyUserMayFill
    USER_COPY CopyUserMustNotFill
