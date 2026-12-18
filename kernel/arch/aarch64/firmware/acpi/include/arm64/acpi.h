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

#ifndef __VALI_ARM64_ACPI_H__
#define __VALI_ARM64_ACPI_H__

#include <acpi.h>
#include <arm64/iort.h>
#include <arm64/platform.h>
#include <os/osdefs.h>

// Parsed description of one enabled processor from the MADT.
struct Arm64AcpiCpuDescription {
    // Hardware CPU ID (MPIDR affinity) passed to PSCI when starting the core.
    uint64_t Affinity;
    // ACPI processor UID matching the device in the ACPI namespace.
    uint32_t Uid;
    // GICv2 target bit index (0-7) for this CPU.
    uint32_t InterfaceNumber;
    // Per-CPU GICR redistributor address, used only if MADT omits GICR ranges.
    uint64_t Redistributor;
};

// Temporary ACPI platform state collected during boot initialization.
struct Arm64AcpiPlatformDescription {
    struct Arm64Platform            Platform;
    struct Arm64AcpiCpuDescription* Cpus;
    unsigned int                    Count;
    unsigned int                    BootIndex;
    uint32_t                        GicId;
};

/**
 * @brief Checks the signature, minimum length, and checksum of a mapped ACPI table.
 *
 * All Header.Length bytes must be mapped. The kernel's table reader only logs
 * a warning on a bad checksum, so this check enforces it for the tables the
 * AArch64 boot path reads.
 *
 * @param header        Mapped ACPI table header and body.
 * @param signature     Expected four-character table signature (such as "MADT").
 * @param minimumLength Minimum byte size needed by our reader, including the header.
 * @return OS_EOK on success, or OS_EINVALPARAMS if the table fails validation.
 */
__EXTERN oserr_t
Arm64AcpiValidateTable(
    _In_ const ACPI_TABLE_HEADER* header,
    _In_ const char*              signature,
    _In_ size_t                   minimumLength);

/**
 * @brief Looks up a required ACPI table with the kernel's table reader and
 * validates it.
 *
 * AcpiTablesInitialize must already have read the tables. If multiple tables
 * share the signature, only the first one is read.
 *
 * @param signature     Four-character ACPI table signature.
 * @param minimumLength Minimum byte size needed by our reader, including the header.
 * @param header        Receives the validated table. It stays mapped for as
 *                      long as the system runs and needs no release.
 * @return OS_EOK on success, OS_ENOENT if missing, or an error if lookup or
 *         validation fails.
 */
__EXTERN oserr_t
Arm64AcpiGetTable(
    _In_  const char*               signature,
    _In_  size_t                    minimumLength,
    _Out_ const ACPI_TABLE_HEADER** header);

/**
 * @brief Reads FADT, MADT, and GTDT into a temporary platform description.
 *
 * Starts no hardware and writes no global platform state. If reading fails,
 * any temporary CPU, redistributor, or ITS arrays allocated so far are freed.
 *
 * @param description Zero-initialized description filled on success.
 * @return OS_EOK on success, or the first table discovery error.
 */
__EXTERN oserr_t
Arm64AcpiReadPlatform(
    _InOut_ struct Arm64AcpiPlatformDescription* description);

/**
 * @brief Frees temporary CPU records, plus unpublished GICR and ITS arrays.
 *
 * @param description Platform description populated during boot. Must have been
 *                    zero-initialized before reading tables.
 * @param published   Non-zero once Platform has been copied to global state, so
 *                    Gic.Regions and Gic.ItsControllers stay allocated.
 */
__EXTERN void
Arm64AcpiReleaseDescription(
    _InOut_ struct Arm64AcpiPlatformDescription* description,
    _In_    int                                  published);

/**
 * @brief Reads a polled serial console description from the ACPI SPCR table.
 *
 * Memory and ACPICA tables must already be initialized. Validates the SPCR
 * table and writes platform->Uart, platform->UartKind, and platform->UartLength
 * on success without touching global platform state or starting serial I/O.
 *
 * @param platform Receives the console location and UART kind on success.
 * @return OS_EOK on success, OS_ENOENT when SPCR is absent, or an error status.
 */
__EXTERN oserr_t
Arm64AcpiReadConsole(
    _InOut_ struct Arm64Platform* platform);

/**
 * @brief Reads and validates the ACPI IORT table into a new catalogue.
 *
 * Fetches the IORT table with Arm64AcpiGetTable and passes it to ArmIortCreate.
 *
 * @param catalogueOut Must point to NULL. Receives the new catalogue on success.
 * @return OS_EOK on success, or an error from table lookup or IORT parsing.
 */
__EXTERN oserr_t
Arm64AcpiCreateIort(
    _InOut_ ArmIortCatalogue_t** catalogueOut);

/**
 * @brief Fetches the ACPI IORT table once and initializes the shared boot catalogue.
 *
 * If ArmIortIsInitialized() is already true, returns the cached status without
 * reading the table again.
 *
 * @return Status from ArmIortInitialize.
 */
__EXTERN oserr_t
Arm64AcpiInitializeIort(void);

#endif //!__VALI_ARM64_ACPI_H__
