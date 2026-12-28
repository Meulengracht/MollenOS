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

bits 32
segment .text

; Copies of this many bytes and more use a string instruction, which starts slowly
%define STRING_LENGTH 256

%macro USER_COPY 1
global _%1
global _%1Begin
global _%1End
global _%1Exit

; int %1(void* destination, const void* source, size_t length)
; Returns 0 when everything was copied, and 1 when a page could not be used. What was copied
; until then stays. edi and esi belong to the caller, so the stack keeps them
_%1:
    push edi
    push esi
    mov edi, [esp + 12]
    mov esi, [esp + 16]
    mov edx, [esp + 20]
    mov ecx, edx
    shr ecx, 2
    jz %%tail

    ; The program can have set the direction flag before it called the kernel
    cld
    cmp edx, STRING_LENGTH
    jae %%string

_%1Begin:
%%words:
    mov eax, [esi]
    mov [edi], eax
    add esi, 4
    add edi, 4
    dec ecx
    jnz %%words
    jmp %%tail

%%string:
    rep movsd

%%tail:
    and edx, 3
    jz %%done

%%bytes:
    mov al, [esi]
    mov [edi], al
    inc esi
    inc edi
    dec edx
    jnz %%bytes
_%1End:

%%done:
    xor eax, eax
    pop esi
    pop edi
    ret

_%1Exit:
    mov eax, 1
    pop esi
    pop edi
    ret
%endmacro

    USER_COPY CopyUserMayFill
    USER_COPY CopyUserMustNotFill
