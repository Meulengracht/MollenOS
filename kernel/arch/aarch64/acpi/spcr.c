/**
 * Copyright, Philip Meulengracht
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
 */

#define __MODULE "ACPI-SPCR"

#include <acpi.h>
#include <arch/output.h>
#include <debug.h>
#include <log.h>
#include <string.h>
#include "../common/private.h"
#include "../common/uart.h"
#include "spcr.h"
#include "tables.h"

// Generic Address Structure access size for 32-bit accesses, and the value
// some firmware writes there by mistake (the bit width).
#define SPCR_ACCESS_SIZE_32           3U
#define SPCR_ACCESS_SIZE_BIT_WIDTH_32 32U

// Returns the console UART kind for an SPCR interface type, in kindOut.
// The Qualcomm types 0x11 and 0x13 both name the GENI serial engine UART and
// only differ in the input clock rate. The console never programs the baud
// divider and keeps the rate firmware set, so the clock rate does not matter
// and both are accepted. They are only accepted with VALI_ARM64_GENI_CONSOLE:
// firmware names its debug UART even when it left the engine's clocks off,
// and touching a gated engine can fault or hang the bus. Without the option
// they are an unsupported console, and the UART is never mapped or touched.
static oserr_t
__UartKind(
    _In_  uint8_t             interfaceType,
    _Out_ enum Arm64UartKind* kindOut)
{
    switch (interfaceType) {
        case ACPI_DBG2_ARM_PL011:
            *kindOut = Arm64UartPl011;
            return OS_EOK;
#if defined(VALI_ARM64_GENI_CONSOLE)
        case ACPI_DBG2_SDM845_1_8432MHZ:
        case ACPI_DBG2_SDM845_7_372MHZ:
            *kindOut = Arm64UartGeni;
            return OS_EOK;
#endif
        default:
            return OS_ENOTSUPPORTED;
    }
}

static oserr_t
__ValidateSpcr(
    _In_  const ACPI_TABLE_SPCR* table,
    _Out_ enum Arm64UartKind*    kindOut)
{
    oserr_t status;

    // The shared check covers the signature, the length and the checksum of
    // the whole table. Revision 2 added the PL011 interface type, so we need
    // at least that. Newer revisions only add to the table, and the register
    // description we use here stays the same. sizeof(ACPI_TABLE_SPCR) also
    // counts the revision 4 fields, so the minimum length is taken from the
    // last field of a revision 2 table (80 bytes).
    status = Arm64AcpiValidateTable(
        &table->Header,
        ACPI_SIG_SPCR,
        offsetof(ACPI_TABLE_SPCR, UartClkFreq) + sizeof(UINT32)
    );
    if (status != OS_EOK) {
        return status;
    }
    if (table->Header.Revision < 2) {
        return OS_ENOTSUPPORTED;
    }
    if (!table->SerialPort.Address) {
        return OS_ENOENT;
    }

    status = __UartKind(table->InterfaceType, kindOut);
    if (status != OS_EOK) {
        return status;
    }

    // Both UART kinds are driven with aligned 32-bit accesses at fixed
    // register offsets. If the access width is left unspecified, the interface
    // type decides it. Any other width, or a register described as a bit
    // field, is not supported.
    if (table->SerialPort.SpaceId != ACPI_ADR_SPACE_SYSTEM_MEMORY || table->SerialPort.BitOffset != 0) {
        return OS_ENOTSUPPORTED;
    }

    // Some firmware writes the register bit width (32) into the access size
    // byte, where 32-bit accesses are encoded as 3. Together with a 32-bit
    // register that can only mean 32-bit accesses, so it is accepted as a
    // known firmware mistake. Any other invalid access size is refused.
    if (table->SerialPort.AccessWidth == SPCR_ACCESS_SIZE_BIT_WIDTH_32 && table->SerialPort.BitWidth == 32) {
        WARNING("SPCR firmware bug: access size %u is the bit width, using 32-bit access",
            table->SerialPort.AccessWidth);
    } else if (table->SerialPort.AccessWidth != 0 && table->SerialPort.AccessWidth != SPCR_ACCESS_SIZE_32) {
        return OS_ENOTSUPPORTED;
    }
    
    if (table->SerialPort.BitWidth != 0 && table->SerialPort.BitWidth != 32) {
        return OS_ENOTSUPPORTED;
    }

    if (table->SerialPort.Address % ARM64_MMIO_REGISTER_SIZE) {
        return OS_EINVALPARAMS;
    }

    // The console only transmits, polled, and it doesn't use the UART
    // interrupt. DCD and software flow control need receive and modem
    // handling, which we don't have. Hardware RTS/CTS is fine, as the UART
    // keeps using the settings firmware left on it.
    if (table->FlowControl & ~2U) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

void
Arm64AcpiInitializeConsole(void)
{
    ACPI_TABLE_HEADER* header;
    ACPI_TABLE_SPCR*   table;
    ACPI_STATUS        acpiStatus;
    oserr_t            status;
    uint64_t           address = 0;
    enum Arm64UartKind kind = Arm64UartPl011;

    acpiStatus = AcpiGetTable(ACPI_SIG_SPCR, 1, &header);
    if (ACPI_FAILURE(acpiStatus)) {
        if (acpiStatus != AE_NOT_FOUND) {
            WARNING("Cannot read SPCR: %u", acpiStatus);
        }
        return;
    }

    table = (ACPI_TABLE_SPCR*)header;
    status = __ValidateSpcr(table, &kind);
    if (status == OS_EOK) {
        address = table->SerialPort.Address;
    }
    AcpiPutTable(header);
    
    if (status != OS_EOK) {
        WARNING("SPCR console unavailable: %u", status);
        return;
    }

    // Map at least the registers the console backend uses.
    g_arm64Platform.Uart = address;
    g_arm64Platform.UartKind = kind;
    g_arm64Platform.UartLength = kind == Arm64UartGeni ? ARM64_GENI_REGION_MINIMUM : ARM64_UART_REGION_MINIMUM;
    
    status = SerialPortInitialize();
    if (status != OS_EOK) {
        g_arm64Platform.Uart = 0;
        g_arm64Platform.UartLength = 0;
        g_arm64Platform.UartKind = Arm64UartPl011;
        WARNING("Cannot set up SPCR console: %u", status);
        return;
    }

    // The log stored every message since boot, because ACPI only now told us
    // where the UART is. Print them now.
    LogFlush();
    DEBUG("SPCR %s console at 0x%llx", kind == Arm64UartGeni ? "Qualcomm GENI" : "PL011",
        (unsigned long long)address);
}
