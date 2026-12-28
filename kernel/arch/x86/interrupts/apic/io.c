/* MollenOS
 *
 * Copyright 2011 - 2017, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 *
 * MollenOS x86 Advanced Programmable Interrupt Controller Driver
 * - IO Helpers, primarily just for read/write
 */

#include <assert.h>
#include <x86/cpu.h>
#include <x86/interrupt_lock.h>
#include "internal.h"
#include "registers.h"

static int g_x2ApicEnabled = 0;

// The register index of the low half of a pin's redirection entry. The high
// half is the next register.
#define __IOAPIC_ENTRY_REGISTER(pin) (0x10U + 2U * (uint32_t)(pin))

int ApicIsX2Apic(void) {
	return g_x2ApicEnabled;
}

int
ApicEnableX2Apic(void)
{
    uint64_t value;

    if (CpuHasFeatures(CPUID_FEAT_ECX_x2APIC, 0) != OS_EOK) {
        return 0;
    }

    CpuReadModelRegister(CPU_MSR_LAPIC_BASE, &value);
    value |= CPU_MSR_APIC_BASE_ENABLE | CPU_MSR_APIC_BASE_X2APIC;
    CpuWriteModelRegister(CPU_MSR_LAPIC_BASE, &value);

    // The BSP selects the shared register-access mode before starting other
    // CPUs. Their later calls only need to enable their local APIC hardware.
    if (!g_x2ApicEnabled) {
        g_x2ApicEnabled = 1;
    }
    return 1;
}

static uint32_t __ApicMsr(size_t Register) {
	return CPU_MSR_X2APIC_BASE + (uint32_t)(Register >> 4);
}

/* Reads from the local apic registers 
 * Reads and writes from and to the local apic
 * registers must always be 32 bit */
uint32_t ApicReadLocal(size_t Register) {
	if (g_x2ApicEnabled) {
		uint64_t value = 0;
		CpuReadModelRegister(__ApicMsr(Register), &value);
		return (uint32_t)value;
	}
	assert(g_localApicBaseAddress != 0);
	return (uint32_t)(*(volatile uint32_t*)(g_localApicBaseAddress + Register));
}

/* Write to the local apic registers 
 * Reads and writes from and to the local apic registers must always be 32 bit */
void ApicWriteLocal(size_t Register, uint32_t Value) {
	if (g_x2ApicEnabled) {
		uint64_t value = Value;
		CpuWriteModelRegister(__ApicMsr(Register), &value);
		return;
	}
	assert(g_localApicBaseAddress != 0);

	/* Write the value, then re-read it to 
	 * ensure memory synchronization */
	(*(volatile uint32_t*)(g_localApicBaseAddress + Register)) = Value;
	Value = (*(volatile uint32_t*)(g_localApicBaseAddress + Register));
}

uint64_t ApicReadLocal64(size_t Register) {
	if (g_x2ApicEnabled) {
		uint64_t value = 0;
		CpuReadModelRegister(__ApicMsr(Register), &value);
		return value;
	}
	return ApicReadLocal(Register);
}

void ApicWriteLocal64(size_t Register, uint64_t Value) {
	if (g_x2ApicEnabled) {
		CpuWriteModelRegister(__ApicMsr(Register), &Value);
		return;
	}
	ApicWriteLocal(Register, (uint32_t)Value);
}

/* Set the io-apic register selctor
 * Reads and writes from and to the io apic
 * registers must always be 32 bit */
static void __SetIoRegister(uintptr_t ioApicBase, uint32_t Register) {
	__IoApicSelect(ioApicBase, Register);
}

/* Read from io-apic registers
 * Reads and writes from and to the io apic registers must always be 32 bit */
uint32_t ApicIoRead(uintptr_t ioApicBase, uint32_t Register) {
	assert(ioApicBase != 0);

	// Select the given register and read the register
	__SetIoRegister(ioApicBase, Register);
	return __IoApicReadWindow(ioApicBase);
}

/* Write to the io-apic registers
 * Reads and writes from and to the io apic registers must always be 32 bit */
void ApicIoWrite(uintptr_t ioApicBase, uint32_t Register, uint32_t Data) {
	assert(ioApicBase != 0);

	// Write the value, then re-read it to ensure memory synchronization
	__SetIoRegister(ioApicBase, Register);
	__IoApicWriteWindow(ioApicBase, Data);
	Data = __IoApicReadWindow(ioApicBase);
}

/* Writes interrupt data to the io-apic interrupt register. It writes the data to
 * the given Pin (io-apic entry) offset. The caller holds g_controllerLock. */
static void __WriteIoEntry(uintptr_t ioApicBase, int Pin, uint64_t Data)
{
	// Union this for easier 
	// memory access becuase we do 32 bit accesses
	union {
		struct {
			uint32_t Lo;
			uint32_t Hi;
		} Parts;
		uint64_t Full;
	} Value;

	/* Get the correct IO APIC address */
	uint32_t Register = 0x10 + (2 * Pin);
	Value.Full = Data;

	/* Write the dwords seperately as 
	 * the writes has to be 32 bit */
	ApicIoWrite(ioApicBase, Register + 1, Value.Parts.Hi);
	ApicIoWrite(ioApicBase, Register, Value.Parts.Lo);
}

/* Reads interrupt data from the io-apic
 * interrupt register. It reads the data from
 * the given Pin (io-apic entry) offset. The caller holds g_controllerLock. */
static uint64_t __ReadIoEntry(uintptr_t ioApicBase, int Pin)
{
	/* Union this for easier 
	 * memory access becuase we do 32 bit accesses */
	union {
		struct {
			uint32_t Lo;
			uint32_t Hi;
		} Parts;
		uint64_t Full;
	} Value;

	/* Get the correct IO APIC address */
	uint32_t Register = 0x10 + (2 * Pin);

	/* Read the dwords seperately as 
	 * the reads has to be 32 bit */
	Value.Parts.Hi = ApicIoRead(ioApicBase, Register + 1);
	Value.Parts.Lo = ApicIoRead(ioApicBase, Register);

	/* Return the full 64 bit value */
	return Value.Full;
}

uint64_t
ApicReadIoEntry(
    _In_ uintptr_t ioApicBase,
    _In_ int       pin)
{
    uint64_t entry;

    X86InterruptLock();
    entry = __ReadIoEntry(ioApicBase, pin);
    X86InterruptUnlock();
    return entry;
}

void
ApicWriteIoEntry(
    _In_ uintptr_t ioApicBase,
    _In_ int       pin,
    _In_ uint64_t  entry)
{
    X86InterruptLock();
    __WriteIoEntry(ioApicBase, pin, entry);
    X86InterruptUnlock();
}

uint64_t
ApicInstallIoEntry(
    _In_ uintptr_t ioApicBase,
    _In_ int       pin,
    _In_ uint64_t  entry)
{
    uint64_t existing;

    // Read and write in one locked step, so a mask or unmask of the pin on
    // another CPU can't fall between them and be lost.
    X86InterruptLock();
    existing = __ReadIoEntry(ioApicBase, pin);
    if ((existing & APIC_MASKED) || ApicIsSmiEntry(existing)) {
        __WriteIoEntry(ioApicBase, pin, entry);
    }
    X86InterruptUnlock();
    return existing;
}

void
ApicMaskIoEntry(
    _In_ uintptr_t ioApicBase,
    _In_ int       pin)
{
    uint32_t low;

    // Only the low half holds the mask bit, beside the vector, the delivery
    // mode, the polarity and the trigger, which all stay. ApicIoWrite reads
    // the register back, so the mask has reached the I/O APIC on return, as
    // Linux's io_apic_sync does.
    X86InterruptLock();
    low = ApicIoRead(ioApicBase, __IOAPIC_ENTRY_REGISTER(pin));
    ApicIoWrite(ioApicBase, __IOAPIC_ENTRY_REGISTER(pin), low | APIC_MASKED);
    X86InterruptUnlock();
}

void
ApicUnmaskIoEntry(
    _In_ uintptr_t ioApicBase,
    _In_ int       pin)
{
    uint32_t low;

    X86InterruptLock();
    low = ApicIoRead(ioApicBase, __IOAPIC_ENTRY_REGISTER(pin));
    ApicIoWrite(ioApicBase, __IOAPIC_ENTRY_REGISTER(pin), low & ~APIC_MASKED);
    X86InterruptUnlock();
}

void
ApicClearIoEntryRemoteIrr(
    _In_ uintptr_t ioApicBase,
    _In_ int       pin)
{
    uint64_t original;
    uint64_t modified;

    // Old I/O APICs (version below 0x10) take no EOI from the local APIC.
    // Switching the entry to masked edge mode and back clears its remote IRR.
    // The entry is read and written back under the lock, so a mask or unmask
    // of a one-shot line on another CPU is kept.
    X86InterruptLock();
    original = __ReadIoEntry(ioApicBase, pin);
    modified = original | APIC_MASKED;
    modified &= ~(uint64_t)(APIC_LEVEL_TRIGGER | APIC_DELIVERY_BUSY);
    original &= ~(uint64_t)APIC_DELIVERY_BUSY;
    __WriteIoEntry(ioApicBase, pin, modified);
    __WriteIoEntry(ioApicBase, pin, original);
    X86InterruptUnlock();
}
