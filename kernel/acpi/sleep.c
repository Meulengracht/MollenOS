/**
 * Copyright 2026, Philip Meulengracht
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
 * The S5 sleep values and the FADT register writer. See firmware/acpi/sleep.h.
 */

#define __MODULE "ACPI"

#include <firmware/acpi/sleep.h>
#include <firmware/acpi/tables.h>
#include <arch/io.h>
#include <debug.h>
#include <stdatomic.h>
#include <string.h>

// The largest I/O port number, and the widest I/O port access ACPICA makes.
#define __IO_PORT_MAXIMUM     0xFFFFU
#define __IO_ACCESS_MAXIMUM   32U

// The widest access the writer makes, and the largest access size code a
// generic address structure may hold (4 means 64 bits).
#define __ACCESS_MAXIMUM      64U
#define __ACCESS_SIZE_MAXIMUM 4U

// The PM1 control register (ACPI 6.5, section 4.8.3.2.1). SLP_TYP is bits 10
// to 12, and setting SLP_EN (bit 13) enters the sleep state that SLP_TYP
// names. The other bits are written back as they were read.
#define __PM1_SLEEP_TYPE_SHIFT 10U
#define __PM1_SLEEP_TYPE_MASK  0x1C00U
#define __PM1_SLEEP_ENABLE     0x2000U

// The PM1 status register (ACPI 6.5, section 4.8.3.1.1). It is the first half
// of a PM1 event block, and the enable register is the second half. Writing 1
// to a status bit clears it, and writing 0 leaves it as it is. WAK_STS (bit
// 15) is set by hardware when the machine wakes. The other bits are the
// fixed event status bits that ACPICA's AcpiHwClearAcpiStatus clears before
// a sleep state (ACPI_BITMASK_ALL_FIXED_STATUS in aclocal.h): the timer, bus
// master, global lock, power button, sleep button, RTC alarm and PCI Express
// wake status, and WAK_STS. Bit 11 is never written, as ACPICA's
// AcpiHwRegisterWrite also leaves it out.
#define __PM1_STATUS_WAKE          0x8000U
#define __PM1_STATUS_ALL_FIXED     (0x0001U | 0x0010U | 0x0020U | 0x0100U | 0x0200U | \
                                    0x0400U | 0x4000U | __PM1_STATUS_WAKE)

// Where the SLP_TYP values of S5 are. They are stored once: the first caller
// moves the state from missing to storing, writes the values, then marks them
// stored. A reader only uses values that are marked stored.
enum __SleepValuesState {
    __SleepValuesMissing,
    __SleepValuesStoring,
    __SleepValuesStored
};

static struct {
    atomic_int State;
    uint8_t    SleepTypeA;
    uint8_t    SleepTypeB;
} g_s5Values = { __SleepValuesMissing, 0, 0 };

oserr_t
AcpiSleepValuesSet(
    _In_ uint32_t sleepState,
    _In_ uint8_t  sleepTypeA,
    _In_ uint8_t  sleepTypeB)
{
    int expected = __SleepValuesMissing;

    if (sleepState != ACPI_STATE_S5 || sleepTypeA > ACPI_SLEEP_TYPE_MAX || sleepTypeB > ACPI_SLEEP_TYPE_MAX) {
        return OS_EINVALPARAMS;
    }

    // Only the first caller stores. A later caller gets OS_EEXISTS, and the
    // values stay those of the first call.
    if (!atomic_compare_exchange_strong(&g_s5Values.State, &expected, __SleepValuesStoring)) {
        return OS_EEXISTS;
    }

    g_s5Values.SleepTypeA = sleepTypeA;
    g_s5Values.SleepTypeB = sleepTypeB;
    atomic_store(&g_s5Values.State, __SleepValuesStored);
    return OS_EOK;
}

oserr_t
AcpiSleepValuesGet(
    _In_  uint32_t sleepState,
    _Out_ uint8_t* sleepTypeAOut,
    _Out_ uint8_t* sleepTypeBOut)
{
    if (sleepState != ACPI_STATE_S5 || sleepTypeAOut == NULL || sleepTypeBOut == NULL) {
        return OS_EINVALPARAMS;
    }
    if (atomic_load(&g_s5Values.State) != __SleepValuesStored) {
        return OS_ENOENT;
    }

    *sleepTypeAOut = g_s5Values.SleepTypeA;
    *sleepTypeBOut = g_s5Values.SleepTypeB;
    return OS_EOK;
}

// Picks the access width in bits the way ACPICA's AcpiHwGetAccessBitWidth
// does. A "register" (bit offset 0 and a bit width of 8, 16, 32 or 64) is
// accessed with its bit width. Otherwise the access size field decides, and
// without one the bit width is rounded up to a power of two, then reduced
// until the address is aligned to it.
static unsigned int
__AccessWidth(
    _In_ const ACPI_GENERIC_ADDRESS* reg,
    _In_ uint64_t                    address)
{
    unsigned int bits = (unsigned int)reg->BitOffset + reg->BitWidth;
    unsigned int width;

    if (reg->BitOffset == 0 && (reg->BitWidth == 8 || reg->BitWidth == 16 ||
                                reg->BitWidth == 32 || reg->BitWidth == 64)) {
        width = reg->BitWidth;
    } else if (reg->AccessWidth != 0) {
        width = ACPI_ACCESS_BIT_WIDTH(reg->AccessWidth);
    } else {
        width = 8;
        while (width < bits) {
            width <<= 1;
        }
        while (width > 8 && (address & ((width / 8) - 1))) {
            width >>= 1;
        }
    }

    if (reg->SpaceId == ACPI_ADR_SPACE_SYSTEM_IO && width > __IO_ACCESS_MAXIMUM) {
        width = __IO_ACCESS_MAXIMUM;
    }
    if (width > __ACCESS_MAXIMUM) {
        width = __ACCESS_MAXIMUM;
    }
    return width;
}

// Maps one memory register for an access of width bits. The mapping is kept:
// power-off and reboot run while the other CPUs are halted, and an unmap
// would wait for them.
static oserr_t
__MapRegister(
    _In_  uint64_t           address,
    _In_  unsigned int       width,
    _Out_ volatile void**    mappingOut)
{
    const void* mapping;
    oserr_t     status;

    // An unaligned access to Device memory faults on AArch64.
    if (address & ((width / 8) - 1)) {
        WARNING("ACPI register: 0x%llx is not aligned to its width of %u bits", (unsigned long long)address, width);
        return OS_EINVALPARAMS;
    }

    status = AcpiTableMapPhysical(address, width / 8, &mapping);
    if (status != OS_EOK) {
        ERROR("ACPI register: mapping 0x%llx (%u bits) failed: %u", (unsigned long long)address, width, status);
        return status;
    }

    // The table reader hands out read-only pointers, but the mapping itself
    // is writable.
    *mappingOut = (volatile void*)mapping;
    return OS_EOK;
}

static oserr_t
__WriteMemory(
    _In_ uint64_t     address,
    _In_ unsigned int width,
    _In_ uint64_t     value)
{
    volatile void* mapping;
    oserr_t        status;

    status = __MapRegister(address, width, &mapping);
    if (status != OS_EOK) {
        return status;
    }

    switch (width) {
        case 8:  *(volatile uint8_t*)mapping = (uint8_t)value; break;
        case 16: *(volatile uint16_t*)mapping = (uint16_t)value; break;
        case 32: *(volatile uint32_t*)mapping = (uint32_t)value; break;
        default: *(volatile uint64_t*)mapping = value; break;
    }
    return OS_EOK;
}

static oserr_t
__ReadMemory(
    _In_  uint64_t     address,
    _In_  unsigned int width,
    _Out_ uint64_t*    valueOut)
{
    volatile void* mapping;
    oserr_t        status;

    status = __MapRegister(address, width, &mapping);
    if (status != OS_EOK) {
        return status;
    }

    switch (width) {
        case 8:  *valueOut = *(volatile uint8_t*)mapping; break;
        case 16: *valueOut = *(volatile uint16_t*)mapping; break;
        case 32: *valueOut = *(volatile uint32_t*)mapping; break;
        default: *valueOut = *(volatile uint64_t*)mapping; break;
    }
    return OS_EOK;
}

// Checks that an access of width bits at port stays inside the port range.
static oserr_t
__CheckPortRange(
    _In_ uint64_t     port,
    _In_ unsigned int width)
{
    if (port > __IO_PORT_MAXIMUM || port + (width / 8) - 1 > __IO_PORT_MAXIMUM) {
        WARNING("ACPI register: port 0x%llx (%u bits) is outside the I/O port range",
                (unsigned long long)port, width);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

static oserr_t
__WritePort(
    _In_ uint64_t     port,
    _In_ unsigned int width,
    _In_ uint64_t     value)
{
    oserr_t status;

    status = __CheckPortRange(port, width);
    if (status != OS_EOK) {
        return status;
    }

    status = WriteDirectIo(DeviceIoPortBased, (uintptr_t)port, width / 8, (size_t)value);
    if (status != OS_EOK) {
        ERROR("ACPI register: writing port 0x%llx (%u bits) failed: %u", (unsigned long long)port, width, status);
    }
    return status;
}

static oserr_t
__ReadPort(
    _In_  uint64_t     port,
    _In_  unsigned int width,
    _Out_ uint64_t*    valueOut)
{
    size_t  value;
    oserr_t status;

    status = __CheckPortRange(port, width);
    if (status != OS_EOK) {
        return status;
    }

    status = ReadDirectIo(DeviceIoPortBased, (uintptr_t)port, width / 8, &value);
    if (status != OS_EOK) {
        ERROR("ACPI register: reading port 0x%llx (%u bits) failed: %u", (unsigned long long)port, width, status);
        return status;
    }
    *valueOut = value;
    return OS_EOK;
}

/**
 * @brief Checks one FADT register for a single access and works out its
 * address and access width. Shared by the register reader and writer.
 *
 * @return OS_EOK. OS_ENOENT for address 0, OS_ENOTSUPPORTED for a register the
 *         kernel can't access with one access. The refusal is logged.
 */
static oserr_t
__PrepareRegisterAccess(
    _In_  const ACPI_GENERIC_ADDRESS* reg,
    _Out_ uint64_t*                   addressOut,
    _Out_ unsigned int*               widthOut)
{
    uint64_t     address;
    unsigned int width;

    // The address field is not aligned inside the packed structure.
    memcpy(&address, &reg->Address, sizeof(address));
    if (address == 0) {
        return OS_ENOENT;
    }

    if (reg->SpaceId != ACPI_ADR_SPACE_SYSTEM_MEMORY && reg->SpaceId != ACPI_ADR_SPACE_SYSTEM_IO) {
        ERROR("ACPI register: 0x%llx is in address space %u, which the kernel can't access",
              (unsigned long long)address, reg->SpaceId);
        return OS_ENOTSUPPORTED;
    }
    if (reg->AccessWidth > __ACCESS_SIZE_MAXIMUM) {
        ERROR("ACPI register: 0x%llx has access size %u, which is not defined",
              (unsigned long long)address, reg->AccessWidth);
        return OS_ENOTSUPPORTED;
    }

    // ACPICA would split a wider register into several accesses. No FADT
    // register needs that, so the kernel refuses it.
    width = __AccessWidth(reg, address);
    if ((unsigned int)reg->BitOffset + reg->BitWidth > width) {
        ERROR("ACPI register: 0x%llx needs %u bits at offset %u, more than one access of %u bits",
              (unsigned long long)address, reg->BitWidth, reg->BitOffset, width);
        return OS_ENOTSUPPORTED;
    }

    *addressOut = address;
    *widthOut = width;
    return OS_EOK;
}

oserr_t
AcpiRegisterWrite(
    _In_ const ACPI_GENERIC_ADDRESS* reg,
    _In_ uint64_t                    value)
{
    uint64_t     address;
    unsigned int width;
    oserr_t      status;

    if (reg == NULL) {
        return OS_EINVALPARAMS;
    }

    status = __PrepareRegisterAccess(reg, &address, &width);
    if (status != OS_EOK) {
        return status;
    }

    if (reg->SpaceId == ACPI_ADR_SPACE_SYSTEM_MEMORY) {
        return __WriteMemory(address, width, value);
    }
    return __WritePort(address, width, value);
}

/**
 * @brief Reads one FADT register with one access, under the rules of
 * AcpiRegisterWrite.
 *
 * @return OS_EOK with the value in valueOut, OS_ENOENT for a register with
 *         address 0, or the error of the checks or the access.
 */
static oserr_t
__RegisterRead(
    _In_  const ACPI_GENERIC_ADDRESS* reg,
    _Out_ uint64_t*                   valueOut)
{
    uint64_t     address;
    unsigned int width;
    oserr_t      status;

    status = __PrepareRegisterAccess(reg, &address, &width);
    if (status != OS_EOK) {
        return status;
    }

    if (reg->SpaceId == ACPI_ADR_SPACE_SYSTEM_MEMORY) {
        return __ReadMemory(address, width, valueOut);
    }
    return __ReadPort(address, width, valueOut);
}

// Writes both PM1 control registers. PM1a must exist. PM1b is optional, and
// a FADT without it gives address 0.
static oserr_t
__WritePm1Control(
    _In_ const ACPI_TABLE_FADT* fadt,
    _In_ uint64_t               valueA,
    _In_ uint64_t               valueB)
{
    oserr_t status;

    status = AcpiRegisterWrite(&fadt->XPm1aControlBlock, valueA);
    if (status != OS_EOK) {
        ERROR("ACPI sleep: writing 0x%llx to PM1a control failed: %u", (unsigned long long)valueA, status);
        return status;
    }

    status = AcpiRegisterWrite(&fadt->XPm1bControlBlock, valueB);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("ACPI sleep: writing 0x%llx to PM1b control failed: %u", (unsigned long long)valueB, status);
        return status;
    }
    return OS_EOK;
}

/**
 * @brief Works out the PM1 status register of one PM1 event block, as
 * ACPICA's AcpiTbSetupFadtRegisters does. The status register is the first
 * half of the block. Both halves have the width of half the PM1a event
 * block, also for PM1b.
 *
 * @param fadt       The kernel's FADT copy.
 * @param eventBlock The PM1a or PM1b event block of that FADT.
 * @param statusOut  Receives the status register.
 * @return OS_EOK. OS_ENOENT when the block has address 0. OS_ENOTSUPPORTED
 *         when the PM1a event block is too short to hold a status register,
 *         which is logged.
 */
static oserr_t
__Pm1StatusRegister(
    _In_  const ACPI_TABLE_FADT*      fadt,
    _In_  const ACPI_GENERIC_ADDRESS* eventBlock,
    _Out_ ACPI_GENERIC_ADDRESS*       statusOut)
{
    uint64_t     address;
    unsigned int registerBytes;

    // The address field is not aligned inside the packed structure.
    memcpy(&address, &eventBlock->Address, sizeof(address));
    if (address == 0) {
        return OS_ENOENT;
    }

    registerBytes = fadt->XPm1aEventBlock.BitWidth / 16U;
    if (registerBytes == 0) {
        ERROR("ACPI sleep: the PM1a event block is %u bits long, too short for a status register",
              fadt->XPm1aEventBlock.BitWidth);
        return OS_ENOTSUPPORTED;
    }

    memset(statusOut, 0, sizeof(ACPI_GENERIC_ADDRESS));
    statusOut->SpaceId = eventBlock->SpaceId;
    statusOut->BitWidth = (uint8_t)(registerBytes * 8U);
    memcpy(&statusOut->Address, &address, sizeof(address));
    return OS_EOK;
}

/**
 * @brief Writes value to the PM1a status register, then to the PM1b status
 * register when the FADT has a PM1b event block. The same value goes to both,
 * as a bit is only implemented in one of the two blocks. PM1a must exist.
 */
static oserr_t
__WritePm1Status(
    _In_ const ACPI_TABLE_FADT* fadt,
    _In_ uint64_t               value)
{
    ACPI_GENERIC_ADDRESS statusRegister;
    oserr_t              status;

    status = __Pm1StatusRegister(fadt, &fadt->XPm1aEventBlock, &statusRegister);
    if (status == OS_ENOENT) {
        ERROR("ACPI sleep: the FADT has no PM1a event block");
        return status;
    }
    if (status != OS_EOK) {
        return status;
    }

    status = AcpiRegisterWrite(&statusRegister, value);
    if (status != OS_EOK) {
        ERROR("ACPI sleep: writing 0x%llx to PM1a status failed: %u", (unsigned long long)value, status);
        return status;
    }

    status = __Pm1StatusRegister(fadt, &fadt->XPm1bEventBlock, &statusRegister);
    if (status == OS_ENOENT) {
        return OS_EOK;
    }
    if (status != OS_EOK) {
        return status;
    }

    status = AcpiRegisterWrite(&statusRegister, value);
    if (status != OS_EOK) {
        ERROR("ACPI sleep: writing 0x%llx to PM1b status failed: %u", (unsigned long long)value, status);
    }
    return status;
}

/**
 * @brief Enters a sleep state through the PM1 control registers, as ACPICA's
 * AcpiHwLegacySleep does. First WAK_STS is cleared, then every fixed event
 * status bit, in the PM1 status registers. The GPE status bits are left as
 * they are: deviced disabled every GPE when it prepared the power-off, so no
 * GPE can raise the SCI, and nothing enables a wake GPE. Then the current
 * value of PM1a and PM1b control (or-ed together) keeps its other bits.
 * SLP_TYP is written first, then SLP_TYP with SLP_EN.
 */
static oserr_t
__EnterLegacySleep(
    _In_ const ACPI_TABLE_FADT* fadt,
    _In_ uint8_t                sleepTypeA,
    _In_ uint8_t                sleepTypeB)
{
    uint64_t control;
    uint64_t controlB;
    uint64_t valueA;
    uint64_t valueB;
    oserr_t  status;

    status = __WritePm1Status(fadt, __PM1_STATUS_WAKE);
    if (status != OS_EOK) {
        return status;
    }

    status = __WritePm1Status(fadt, __PM1_STATUS_ALL_FIXED);
    if (status != OS_EOK) {
        return status;
    }

    status = __RegisterRead(&fadt->XPm1aControlBlock, &control);
    if (status != OS_EOK) {
        ERROR("ACPI sleep: reading PM1a control failed: %u", status);
        return status;
    }

    status = __RegisterRead(&fadt->XPm1bControlBlock, &controlB);
    if (status == OS_EOK) {
        control |= controlB;
    } else if (status != OS_ENOENT) {
        ERROR("ACPI sleep: reading PM1b control failed: %u", status);
        return status;
    }

    control &= ~(uint64_t)(__PM1_SLEEP_TYPE_MASK | __PM1_SLEEP_ENABLE);
    valueA = control | ((uint64_t)sleepTypeA << __PM1_SLEEP_TYPE_SHIFT);
    valueB = control | ((uint64_t)sleepTypeB << __PM1_SLEEP_TYPE_SHIFT);

    status = __WritePm1Control(fadt, valueA, valueB);
    if (status != OS_EOK) {
        return status;
    }
    return __WritePm1Control(fadt, valueA | __PM1_SLEEP_ENABLE, valueB | __PM1_SLEEP_ENABLE);
}

/**
 * @brief Enters a sleep state through the sleep control register of a
 * hardware-reduced FADT, as ACPICA's AcpiHwExtendedSleep does: clear the wake
 * status, then write SLP_TYPa and SLP_EN.
 */
static oserr_t
__EnterExtendedSleep(
    _In_ const ACPI_TABLE_FADT* fadt,
    _In_ uint8_t                sleepTypeA)
{
    uint64_t control;
    oserr_t  status;

    status = AcpiRegisterWrite(&fadt->SleepStatus, ACPI_X_WAKE_STATUS);
    if (status != OS_EOK) {
        ERROR("ACPI sleep: clearing the wake status in the sleep status register failed: %u", status);
        return status;
    }

    control = ((uint64_t)sleepTypeA << ACPI_X_SLEEP_TYPE_POSITION) & ACPI_X_SLEEP_TYPE_MASK;
    status = AcpiRegisterWrite(&fadt->SleepControl, control | ACPI_X_SLEEP_ENABLE);
    if (status != OS_EOK) {
        ERROR("ACPI sleep: writing the sleep control register failed: %u", status);
    }
    return status;
}

oserr_t
AcpiSleepStateEnter(
    _In_ uint32_t sleepState)
{
    const ACPI_TABLE_FADT* fadt;
    uint8_t                sleepTypeA;
    uint8_t                sleepTypeB;
    oserr_t                status;

    status = AcpiSleepValuesGet(sleepState, &sleepTypeA, &sleepTypeB);
    if (status != OS_EOK) {
        return status;
    }

    status = AcpiTableGetFadt(&fadt);
    if (status != OS_EOK) {
        ERROR("ACPI sleep: reading the FADT copy failed: %u", status);
        return status;
    }

    if (fadt->Flags & ACPI_FADT_HW_REDUCED) {
        return __EnterExtendedSleep(fadt, sleepTypeA);
    }
    return __EnterLegacySleep(fadt, sleepTypeA, sleepTypeB);
}

oserr_t
AcpiResetRegisterWrite(void)
{
    const ACPI_TABLE_FADT* fadt;
    uint64_t               address;
    oserr_t                status;

    status = AcpiTableGetFadt(&fadt);
    if (status != OS_EOK) {
        return status;
    }

    memcpy(&address, &fadt->ResetRegister.Address, sizeof(address));
    if (!(fadt->Flags & ACPI_FADT_RESET_REGISTER) || address == 0) {
        return OS_ENOENT;
    }

    // ACPICA writes an I/O port reset register with one 8-bit write, whatever
    // the widths in the structure say.
    if (fadt->ResetRegister.SpaceId == ACPI_ADR_SPACE_SYSTEM_IO) {
        return __WritePort(address, ACPI_RESET_REGISTER_WIDTH, fadt->ResetValue);
    }

    status = AcpiRegisterWrite(&fadt->ResetRegister, fadt->ResetValue);
    if (status != OS_EOK) {
        ERROR("ACPI reset: writing the reset register failed: %u", status);
    }
    return status;
}
