/**
 * Copyright 2022, Philip Meulengracht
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
 */

#ifndef __ACPI_HPET_PRIVATE_H__
#define __ACPI_HPET_PRIVATE_H__

#include <arch/io.h>
#include <os/osdefs.h>
#include <os/types/register.h>
#include <os/volatile.h>

/**
 * HPET Definitions
 * Magic constants and things like that which won't change
 */
#define HPET_MAX_COMPARATORS 32
#define HPET_IOSPACE_LENGTH  0x800
#define HPET_MAXPERIOD 0x05F5E100
#define HPET_MAXTICK   100000000UL
#define HPET_MINTICK   100000UL

/**
 * HPET Registers
 * - General Registers
 */
#define HPET_REGISTER_CAPABILITIES 0x0000 // RO - Capabilities and ID Register
#define HPET_REGISTER_CONFIG       0x0010 // RW - General Configuration Register
#define HPET_REGISTER_INTSTATUS    0x0020 // WC - General Interrupt Status Register
#define HPET_REGISTER_MAINCOUNTER  0x00F0 // RW - Main Counter Value Register

/**
 * General Capabilities and ID Register
 * Bits  0 -  7: Revision
 * Bits  8 - 12: Index of the last timer. Three timers read as 2, so the number
 *               of timers is this field plus one (1 to 32).
 * Bit       13: If the main counter is 64 bit
 * Bit       15: If legacy mode is supported (RTC/PIT is emulated by this)
 * Bits 16 - 31: Vendor Id of HPET
 * Bits 32 - 63: Main counter period tick
 */
#define HPET_REVISION(Capabilities)		((Capabilities) & 0xFF)
#define HPET_TIMERCOUNT(Capabilities)	((((Capabilities) >> 8) & 0x1F) + 1)
#define HPET_64BITSUPPORT				0x2000
#define HPET_LEGACYMODESUPPORT			0x8000
#define HPET_VENDORID(Capabilities)		(((Capabilities) >> 16) & 0xFFFF)
#define HPET_MAINPERIOD(Capabilities)	(((Capabilities) >> 32) & 0xFFFFFFFF)

/**
 * General Configuration Register
 * Bit        0: HPET Enabled/Disabled
 * Bit        1: Legacy Mode Enabled/Disabled
 */
#define HPET_CONFIG_ENABLED		0x1
#define HPET_CONFIG_LEGACY		0x2

/**
 * Compartor Configuration
 * Bit        0: Reserved
 * Bit        1: Interrupt Polarity (1 - Level, 0 - Edge)
 * Bit        2: Interrupt Enable/Disable
 * Bit        3: Periodic Enable/Disable
 * Bit        4: Periodic Support
 * Bit        5: 64 Bit Support
 * Bit        6: Set Comparator Value Switch
 * Bit        7: Reserved
 * Bit        8: 32 Bit Mode
 * Bit     9-13: Irq
 * Bit       14: MSI Enable/Disable
 * Bit       15: MSI Support
 * Bits 32 - 63: Interrupt Map
 */
#define HPET_TIMER_CONFIG_POLARITY			(1 << 1)
#define HPET_TIMER_CONFIG_IRQENABLED		(1 << 2)
#define HPET_TIMER_CONFIG_PERIODIC			(1 << 3)
#define HPET_TIMER_CONFIG_PERIODICSUPPORT	(1 << 4)
#define HPET_TIMER_CONFIG_64BITMODESUPPORT	(1 << 5)
#define HPET_TIMER_CONFIG_SET_CMP_VALUE		(1 << 6)
#define HPET_TIMER_CONFIG_32BITMODE			(1 << 8)
#define HPET_TIMER_CONFIG_IRQ(Irq)			(((Irq) & 0x1F) << 9)
#define HPET_TIMER_CONFIG_IRQFIELD			HPET_TIMER_CONFIG_IRQ(0x1F)
#define HPET_TIMER_CONFIG_FSBMODE			(1 << 14)
#define HPET_TIMER_CONFIG_FSBSUPPORT		(1 << 15)
#define HPET_TIMER_CONFIG_IRQMAP			0xFFFFFFFF00000000

/**
 * Hpet Timer Access Macros
 * Use these to access a specific timer registers
 */
#define HPET_TIMER_CONFIG(Index)			((0x100 + (0x20 * (Index))))
#define HPET_TIMER_COMPARATOR(Index)		((0x108 + (0x20 * (Index))))
#define HPET_TIMER_FSB(Index)				((0x110 + (0x20 * (Index))))

// Lines 0 to 15 are the ISA lines, which are edge triggered. A comparator on a line
// above them is level triggered.
#define HPET_LAST_ISA_LINE 15

/**
 * How the last start of a comparator delivers its interrupt.
 */
enum HPETDelivery {
    // The comparator was never started.
    HPET_DELIVERY_NONE,
    // On a line that the caller gave. The caller has its own handler for it, so
    // HpInterrupt never handles an interrupt of this comparator.
    HPET_DELIVERY_LEGACY_LINE,
    // On the line that was registered for the comparator.
    HPET_DELIVERY_REGISTERED_LINE,
    // As the message (MSI) that was registered for the comparator.
    HPET_DELIVERY_REGISTERED_MESSAGE
};

/**
 * One comparator (timer) of the HPET.
 *
 * At most one interrupt is registered for a comparator: a message if it supports
 * messages, or else a line. That interrupt is registered by the first start without a
 * legacy line and is never released.
 */
typedef struct HPETComparator {
    // The registered interrupt, or UUID_INVALID as long as there is none.
    uuid_t            Interrupt;
    enum HPETDelivery Delivery;
    bool              Present;
    bool              Enabled;
    bool              SystemTimer;
    bool              Is64Bit;
    bool              MsiSupport;
    bool              PeriodicSupport;

    // The registered line, or INTERRUPT_NONE. A legacy line is not stored here.
    int               Irq;
    reg32_t           InterruptMap;

    // The registered message.
    reg32_t           MsiAddress;
    reg32_t           MsiValue;
} HPETComparator_t;

typedef struct HPET {
    uintptr_t        BaseAddress;
    HPETComparator_t Timers[HPET_MAX_COMPARATORS];
    int              TimerCount;

    bool     Is64Bit;
    bool     LegacySupport;
    uint16_t TickMinimum;
    // Period is the number of femptoseconds that pass each HPET tick
    // in the main counter.
    reg32_t Period;
} HPET_t;

#define HPET_READ_32(_hpet, _offset, _result) ReadVolatileMemory((const volatile void*)((_hpet)->BaseAddress + (_offset)), (void*)&(_result), 4)
#define HPET_READ_64(_hpet, _offset, _result) ReadVolatileMemory((const volatile void*)((_hpet)->BaseAddress + (_offset)), (void*)&(_result), 8)

#define HPET_WRITE_32(_hpet, _offset, _value) WriteVolatileMemory((volatile void*)((_hpet)->BaseAddress + (_offset)), (void*)&(_value), 4)
#define HPET_WRITE_64(_hpet, _offset, _value) WriteVolatileMemory((volatile void*)((_hpet)->BaseAddress + (_offset)), (void*)&(_value), 8)

/**
 * @brief Stops the HPET main counter from counting.
 */
KERNELAPI void KERNELABI
__HPETStop(void);

/**
 * @brief
 */
KERNELAPI void KERNELABI
__HPETStart(void);

/**
 * @brief Reads the HPET main counter value. If the main counter is 32 bits, then the top
 * 32 bits of the value will be cleared.
 * @param value The UInteger64 structure to store the current counter value in.
 */
KERNELAPI void KERNELABI
__HPETReadMainCounter(
        _In_ UInteger64_t* value);

/**
 * @brief
 * @param value
 */
KERNELAPI void KERNELABI
__HPETWriteMainCounter(
        _In_ UInteger64_t* value);

/**
 * @brief
 * @param hpet
 * @param index
 * @return
 */
KERNELAPI oserr_t KERNELABI
__HPETInitializeComparator(
        _In_ HPET_t* hpet,
        _In_ int     index);

#endif //!__ACPI_HPET_PRIVATE_H__
