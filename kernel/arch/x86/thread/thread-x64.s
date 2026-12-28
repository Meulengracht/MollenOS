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
; MollenOS x86-64 Thread Assembly Functions
;
bits 64
segment .text

;Functions in this asm
global save_fpu
global save_fpu_extended
global load_fpu
global load_fpu_extended
global _rdtsc
global _rdmsr
global _wrmsr
global _yield

; void _yield(void)
; Yields
_yield:
    int 0x61
    ret 

; void save_fpu(uintptr_t *buffer)
; Save FPU, MMX and SSE registers
save_fpu:
    fxsave [rcx]
    ret

; void save_fpu_extended(uintptr_t *buffer (rcx), uint32_t groups (rdx))
; Save the register groups with XSAVE, which takes them as a bit mask in edx:eax. The
; buffer must be a multiple of 64. XSAVE writes no byte of the 64 byte header at offset 512
; but the first eight, so the others stay zero as X86ExtendedStateCreateArea left them
save_fpu_extended:
    mov eax, edx
    xor edx, edx
    xsave64 [rcx]
    ret

; void load_fpu(uintptr_t *buffer)
; Load FPU, MMX and SSE registers
load_fpu:
    fxrstor [rcx]
    ret

; void load_fpu_extended(uintptr_t *buffer (rcx), uint32_t groups (rdx))
; Load the register groups with XRSTOR, which takes them as a bit mask in edx:eax. A group
; whose bit is clear in the header of the buffer gets its start values
load_fpu_extended:
    mov eax, edx
    xor edx, edx
    xrstor64 [rcx]
    ret

; void _rdtsc(uint64_t *value)
; Gets the CPU time-stamp counter
_rdtsc:
    rdtsc
    shl rdx, 32
    or rax, rdx
    mov qword [rcx], rax
    ret

; Assembly routine to read msr
; rcx => index
; rdx => pointer to 64 bit value
_rdmsr:
    mov r8, rdx
    rdmsr ; reads into edx:eax
    mov dword [r8], eax
    mov dword [r8 + 4], edx
	ret

; Assembly routine to read msr
; rcx => index
; rdx => pointer to 64 bit value
_wrmsr:
    mov r8, rdx
    mov eax, dword [r8]
    mov edx, dword [r8 + 4]
    wrmsr ; writes edx:eax
	ret
