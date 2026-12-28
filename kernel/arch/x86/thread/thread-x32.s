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
; MollenOS x86-32 Descriptor Assembly Functions
;
bits 32
segment .text

;Functions in this asm
global _save_fpu
global _save_fpu_extended
global _load_fpu
global _load_fpu_extended
global __rdtsc
global __rdmsr
global __wrmsr
global __yield

; void _yield(void)
; Yields
__yield:
	int 0x61
	ret 

; void save_fpu(uintptr_t *buffer)
; Save FPU, MMX and SSE registers
_save_fpu:
	mov eax, [esp + 4]
	fxsave [eax]
	ret

; void save_fpu_extended(uintptr_t *buffer, uint32_t groups)
; Save the register groups with XSAVE, which takes them as a bit mask in edx:eax. The
; buffer must be a multiple of 64. XSAVE writes no byte of the 64 byte header at offset 512
; but the first eight, so the others stay zero as X86ExtendedStateCreateArea left them
_save_fpu_extended:
	mov ecx, [esp + 4]
	mov eax, [esp + 8]
	xor edx, edx
	xsave [ecx]
	ret

; void load_fpu(uintptr_t *buffer)
; Load FPU, MMX and SSE registers
_load_fpu:
	mov eax, [esp + 4]
	fxrstor [eax]
	ret

; void load_fpu_extended(uintptr_t *buffer, uint32_t groups)
; Load the register groups with XRSTOR, which takes them as a bit mask in edx:eax. A group
; whose bit is clear in the header of the buffer gets its start values
_load_fpu_extended:
	mov ecx, [esp + 4]
	mov eax, [esp + 8]
	xor edx, edx
	xrstor [ecx]
	ret

; void _rdtsc(uint64_t *value)
; Gets the CPU time-stamp counter
__rdtsc:
	mov ecx, [esp + 4]
	rdtsc
	mov [ecx], eax
	mov [ecx + 4], edx
	ret

; void _rdmsr(size_t Register, uint64_t *value)
; Gets the CPU model specific register
__rdmsr:
    mov ecx, [esp + 4]
	rdmsr
	mov ecx, [esp + 8]
	mov [ecx], eax
	mov [ecx + 4], edx
	ret

; void _wrmsr(size_t Register, uint64_t *value)
; Gets the CPU model specific register
__wrmsr:
    push ebx
    mov ecx, [esp + 4]
    mov ebx, [esp + 8]
	mov eax, [ebx]
	mov edx, [ebx + 4]
	wrmsr
	pop ebx
	ret
