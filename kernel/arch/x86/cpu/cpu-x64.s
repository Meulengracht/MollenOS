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
; MollenOS x86-64 CPU Control Register Routines
;
bits 64
segment .text

; Publics in this file
global CpuReadControlRegister4
global CpuWriteControlRegister4
global CpuWriteExtendedControlRegister0
global CpuReadExtendedStateSize
global CpuEnableSse
global CpuEnableFpu
global CpuEnableGpe
global CpuEnableWriteProtect

; size_t CpuReadControlRegister4(void)
; Reads CR4, the control register that turns CPU features on
CpuReadControlRegister4:
	mov rax, cr4
	ret

; void CpuWriteControlRegister4(size_t value)
; Writes CR4. The CPU faults when a bit is set that it does not support
CpuWriteControlRegister4:
	mov cr4, rcx
	ret

; void CpuWriteExtendedControlRegister0(uint32_t groups)
; Writes XCR0, which says which register groups XSAVE handles and programs may use. The
; CPU faults when CR4.OSXSAVE is clear or when it does not support a group. XSETBV takes
; the number of the register in ecx and the value in edx:eax
CpuWriteExtendedControlRegister0:
	mov eax, ecx
	xor edx, edx
	xor ecx, ecx
	xsetbv
	ret

; uint32_t CpuReadExtendedStateSize(void)
; Returns the size of an XSAVE area for the groups that are in XCR0 now. CPUID gives it in
; ebx for leaf 0xD (eax) and subleaf 0 (ecx). It also overwrites eax, ecx and edx. The
; caller expects rbx unchanged.
CpuReadExtendedStateSize:
	push rbx
	mov eax, 0xD
	xor ecx, ecx
	cpuid
	mov eax, ebx
	pop rbx
	ret

; Assembly routine to enable sse support
CpuEnableSse:
	mov rax, cr4
	bts rax, 9		; Set Operating System Support for FXSAVE and FXSTOR instructions (Bit 9)
	bts rax, 10		; Set Operating System Support for Unmasked SIMD Floating-Point Exceptions (Bit 10)
	mov cr4, rax
	ret 

; Assembly routine to enable fpu support
CpuEnableFpu:
	mov rax, cr0
	bts rax, 1		; Set Monitor co-processor (Bit 1)
	btr rax, 2		; Clear Emulation (Bit 2)
	bts rax, 5		; Set Native Exception (Bit 5)
	btr rax, 3		; Clear TS
	mov cr0, rax

	finit
	ret

; Assembly routine to enable global page support
CpuEnableGpe:
	mov rax, cr4
	bts rax, 7		; Set Operating System Support for Page Global Enable (Bit 7)
	mov cr4, rax
	ret

; void CpuEnableWriteProtect(void)
; Makes the kernel obey read-only pages too. The CPU ignores them in ring 0 while the bit
; is clear. No other bit of CR0 changes
CpuEnableWriteProtect:
	mov rax, cr0
	bts rax, 16		; Set Write Protect (Bit 16)
	mov cr0, rax
	ret
