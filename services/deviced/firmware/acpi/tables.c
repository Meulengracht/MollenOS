/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * ACPICA's table manager in deviced (stage A2). See tables.h.
 *
 * deviced links ACPICA built for userspace (libacpi-user). This file only
 * starts the table manager and reads the tables. namespace.c loads the
 * namespace afterwards, on the AML thread.
 */

#include <ddk/firmware/firmware.h>
#include <firmware/acpi/acpica.h>
#include <firmware/acpi/tables.h>
#include <os/syslog.h>

// How many tables ACPICA's root table list holds at first. It grows the list
// when the XSDT names more tables.
#define __INITIAL_TABLE_COUNT 16

/**
 * Where the table manager is. It can only be started once, so a later
 * startup attempt reports the result of the first one.
 */
enum __TablesState {
    __TablesNotStarted,
    __TablesListed,
    __TablesAbsent,
    __TablesFailed
};

static enum __TablesState g_tablesState = __TablesNotStarted;
static oserr_t            g_tablesFailure = OS_EOK;

/**
 * @brief Reads every table the table manager found and logs a summary line.
 *
 * ACPICA has already logged one line per table while it read the XSDT
 * ("ACPI: FACP 0x... (v06 ...)"), with its physical address, length and OEM
 * fields. Here each whole table is read once: AcpiGetTableByIndex maps it
 * through FirmwareMemoryMap, and AcpiPutTable removes the mapping again. So
 * the summary shows that the kernel gives deviced the memory of every table.
 * A table that can't be read is logged and counted, and the rest are still
 * read.
 *
 * @param rsdp The physical address of the RSDP, for the summary line.
 */
static void
__ReadTables(
    _In_ uint64_t rsdp)
{
    ACPI_TABLE_HEADER* header;
    ACPI_STATUS        status;
    UINT32             index;
    UINT32             unreadable = 0;

    for (index = 0; ; index++) {
        // AE_BAD_PARAMETER is the answer for the first index past the list.
        status = AcpiGetTableByIndex(index, &header);
        if (status == AE_BAD_PARAMETER) {
            break;
        }
        if (ACPI_FAILURE(status)) {
            WARNING("acpi: table %u can't be read: %s", index, AcpiFormatException(status));
            unreadable++;
            continue;
        }
        AcpiPutTable(header);
    }

    DEBUG("acpi: %u tables from RSDP 0x%llx, %u unreadable",
          index, (unsigned long long)rsdp, unreadable);
}

/**
 * @brief Starts the table manager from the RSDP.
 *
 * AcpiInitializeSubsystem sets up ACPICA's globals, locks and the empty
 * namespace root. AcpiInitializeTables then reads the RSDP, the XSDT (or
 * RSDT) and every table it names, and the FADT's DSDT and FACS, and checks
 * them. Neither loads a table into the namespace or runs AML.
 *
 * @return OS_EOK, or OS_ENOTSUPPORTED when ACPICA refuses. The ACPICA error
 *         is logged.
 */
static oserr_t
__StartTableManager(void)
{
    ACPI_STATUS status;

    status = AcpiInitializeSubsystem();
    if (ACPI_FAILURE(status)) {
        ERROR("AcpiTablesStart: AcpiInitializeSubsystem failed: %s", AcpiFormatException(status));
        return OS_ENOTSUPPORTED;
    }

    status = AcpiInitializeTables(NULL, __INITIAL_TABLE_COUNT, TRUE);
    if (ACPI_FAILURE(status)) {
        ERROR("AcpiTablesStart: AcpiInitializeTables failed: %s", AcpiFormatException(status));
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

void
AcpiTablesStart(
    _Out_ struct DmStartupResult* result)
{
    OSFirmwareInfo_t info;
    oserr_t          status;

    switch (g_tablesState) {
        case __TablesListed:
            __DmStartupFromStatus(OS_EOK, result);
            return;
        case __TablesAbsent:
            __DmStartupFromStatus(OS_EOK, result);
            return;
        case __TablesFailed:
            result->Status  = g_tablesFailure;
            result->Outcome = DmStartupFailed;
            return;
        case __TablesNotStarted:
            break;
    }

    status = FirmwareQuery(&info);
    if (status != OS_EOK) {
        ERROR("AcpiTablesStart: FirmwareQuery failed: %u", status);
        __DmStartupFromStatus(status, result);
        return;
    }

    // A system without ACPI tables has nothing to list.
    if (!(info.Available & OSFIRMWARE_ACPI) || info.Acpi.RsdpAddress == 0) {
        DEBUG("acpi: no ACPI tables");
        g_tablesState = __TablesAbsent;
        __DmStartupFromStatus(OS_EOK, result);
        return;
    }

    status = __StartTableManager();
    if (status != OS_EOK) {
        g_tablesState   = __TablesFailed;
        g_tablesFailure = status;
        result->Status  = status;
        result->Outcome = DmStartupFailed;
        return;
    }

    __ReadTables(info.Acpi.RsdpAddress);
    g_tablesState = __TablesListed;
    __DmStartupFromStatus(OS_EOK, result);
}

oserr_t
AcpiTablesStatus(void)
{
    switch (g_tablesState) {
        case __TablesListed:
            return OS_EOK;
        case __TablesAbsent:
            return OS_ENOENT;
        case __TablesFailed:
            return g_tablesFailure;
        case __TablesNotStarted:
            break;
    }
    return OS_EINCOMPLETE;
}
