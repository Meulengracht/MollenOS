; MollenOS
;
; Copyright 2011-2014, Philip Meulengracht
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
; MollenOS x86-32 Kernel Entry Code
;
bits 32
segment .text

; Extern main function in C-code
extern _InitializeMachine

; Publics in this file
global _kentry

; No matter what, this is booted by vboot, and thus
; We can assume the state when this point is reached.
; EBX - Contains address of the vboot structure.

_kentry:
	;We disable interrupts, we have no IDT installed
	cli

	; Push the vboot header onto the stack as first argument
	push ebx

	;Now call the init function
	call _InitializeMachine
	mov eax, 0x0000DEAD

	.idle:
		hlt
		jmp .idle
