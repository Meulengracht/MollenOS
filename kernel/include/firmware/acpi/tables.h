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
 * The kernel's own ACPI table reader (docs/acpi-device-bus-design.md, D2).
 *
 * The kernel reads static tables (MADT, GTDT, FADT, SPCR, IORT, MCFG, HPET,
 * SRAT, VIOT) without the AML interpreter. The reader finds the RSDP, walks the
 * XSDT (or the RSDT when there is no XSDT), checks each table and keeps a list
 * of the tables it found. Each table stays mapped for as long as the system
 * runs, so a pointer that AcpiTableFind gives out never goes stale.
 *
 * Only the table layouts of ACPICA (actbl*.h) are used here, no ACPICA code.
 */

#ifndef __VALI_ACPI_TABLES_H__
#define __VALI_ACPI_TABLES_H__

#include <os/osdefs.h>
#include <acpi.h>

/**
 * @brief Finds the RSDP and reads every table that the XSDT or RSDT lists.
 *
 * Call once, after memory initialization, before anything asks for a table.
 * The RSDP comes from the UEFI configuration table the loader passes. Without
 * it ArchAcpiSearchRootPointer searches the places the architecture defines.
 *
 * The reader accepts what ACPICA's table manager accepts. A table with a bad
 * checksum is kept and logged as a warning. A table whose header can't be
 * mapped, or whose length is shorter than its header, is skipped with a
 * warning. A second table that is byte for byte the same as an earlier one is
 * skipped. The DSDT and the FACS that the FADT points to are added after the
 * FADT, as ACPICA does.
 *
 * @return OS_EOK when the root table was read. OS_ENOENT when there is no
 *         RSDP. Another error when the root table can't be mapped or is too
 *         short. Every failure is logged.
 */
KERNELAPI oserr_t KERNELABI
AcpiTablesInitialize(void);

/**
 * @brief Finds one table by its signature.
 *
 * @param signature Four-character signature, for example ACPI_SIG_MADT. It
 *                  does not need a terminating zero.
 * @param instance  Which table of that signature, counted from 0 in the order
 *                  the reader found them. Several SSDTs are the usual case.
 * @param tableOut  Receives the mapped table, header included. The mapping is
 *                  never removed and must not be written to.
 * @return OS_EOK when found. OS_ENOENT when there is no such table, or when
 *         the reader has not read the tables. OS_EINVALPARAMS for a NULL
 *         pointer.
 */
KERNELAPI oserr_t KERNELABI
AcpiTableFind(
    _In_  const char*               signature,
    _In_  uint32_t                  instance,
    _Out_ const ACPI_TABLE_HEADER** tableOut);

/**
 * @brief Gives the kernel's copy of the FADT.
 *
 * The copy is made the way ACPICA's tbfadt.c makes its own. The table is
 * copied up to the length of the current FADT layout, and fields the firmware's
 * revision does not have are zero. On an FADT of revision 2 or older, the
 * fields that ACPI 1.0 marks reserved (PreferredProfile, PstateControl,
 * CstControl and BootFlags) are cleared. XDsdt is filled from Dsdt when it is
 * zero. Unless the FADT is hardware-reduced, every 64-bit register block
 * (XPm1aEventBlock to XGpe1Block) that is zero is filled from its 32-bit port
 * address and length. Header.Length is the length of the copy.
 *
 * @param fadtOut Receives a pointer to the copy, valid for as long as the
 *                system runs.
 * @return OS_EOK, OS_ENOENT when the firmware has no FADT, or OS_EINVALPARAMS
 *         for a NULL pointer.
 */
KERNELAPI oserr_t KERNELABI
AcpiTableGetFadt(
    _Out_ const ACPI_TABLE_FADT** fadtOut);

/**
 * @brief Gives the physical address of the RSDP the reader used.
 *
 * deviced starts its ACPICA table manager from this address, which it gets
 * through FirmwareQuery.
 *
 * @return OS_EOK, OS_ENOENT when the reader found no RSDP, or OS_EINVALPARAMS
 *         for a NULL pointer.
 */
KERNELAPI oserr_t KERNELABI
AcpiTableGetRootPointer(
    _Out_ uint64_t* physicalOut);

/**
 * @brief Maps physical firmware memory for reading, with the cache setting
 * that ArchFirmwareClassifyMemory picks for it.
 *
 * Used by the reader for each table, and by ArchAcpiSearchRootPointer for the
 * memory it searches. Every class of memory is accepted, as the kernel's own
 * ACPICA layer always did. Only the mapping flags of the answer are used.
 *
 * @param physical   Physical address of the first byte.
 * @param length     Number of bytes. Must not be zero.
 * @param mappingOut Receives the virtual address of physical itself.
 * @return OS_EOK, OS_EINVALPARAMS for an empty range or one that does not
 *         fit the physical address type of this architecture, or the error of
 *         the classifier or the memory mapper.
 */
KERNELAPI oserr_t KERNELABI
AcpiTableMapPhysical(
    _In_  uint64_t     physical,
    _In_  size_t       length,
    _Out_ const void** mappingOut);

/**
 * @brief Removes a mapping made by AcpiTableMapPhysical. The physical memory
 * stays as it is.
 *
 * Only call this before the other CPUs are started. The unmap waits for every
 * other CPU to drop the old translation.
 *
 * @param mapping The address AcpiTableMapPhysical gave out.
 * @param length  The length that was mapped.
 */
KERNELAPI void KERNELABI
AcpiTableUnmapPhysical(
    _In_ const void* mapping,
    _In_ size_t      length);

/**
 * @brief Checks the signature and checksums of an RSDP, as ACPICA's
 * AcpiTbValidateRsdp does.
 *
 * The first 20 bytes must sum to zero. From revision 2 the 36 bytes of the
 * ACPI 2.0 layout must sum to zero too.
 *
 * @param candidate Mapped RSDP candidate.
 * @param readable  How many bytes from candidate on can be read. A candidate
 *                  that needs more bytes than this is refused.
 * @return OS_EOK for a valid RSDP, OS_ENOENT for a wrong signature or a
 *         candidate that runs past readable, or OS_EINVALPARAMS for a wrong
 *         checksum.
 */
KERNELAPI oserr_t KERNELABI
AcpiTableCheckRootPointer(
    _In_ const void* candidate,
    _In_ size_t      readable);

/**
 * @brief Reads the polarity bit from MADT interrupt flags.
 *
 * When the flags specify bus conformance, the FADT SCI interrupt uses active
 * low and other lines use active high.
 *
 * @param intiFlags MADT IntiFlags field.
 * @param source    Interrupt line number used for bus-conformance checks.
 * @return 1 for active low, or 0 for active high.
 */
KERNELAPI int KERNELABI
AcpiGetPolarityMode(
    _In_ uint16_t intiFlags,
    _In_ int      source);

/**
 * @brief Reads the trigger mode bit from MADT interrupt flags.
 *
 * When the flags specify bus conformance, the FADT SCI interrupt uses level
 * triggering and other lines use edge triggering.
 *
 * @param intiFlags MADT IntiFlags field.
 * @param source    Interrupt line number used for bus-conformance checks.
 * @return 1 for level-triggered, or 0 for edge-triggered.
 */
KERNELAPI int KERNELABI
AcpiGetTriggerMode(
    _In_ uint16_t intiFlags,
    _In_ int      source);

/**
 * @brief Converts MADT interrupt flags to INTERRUPT_ACPICONFORM_* flags.
 *
 * @param intiFlags MADT IntiFlags field.
 * @param source    Interrupt line number used for bus-conformance checks.
 * @return Combined polarity and trigger mode flags.
 */
KERNELAPI unsigned int KERNELABI
ConvertAcpiFlagsToConformFlags(
    _In_ uint16_t intiFlags,
    _In_ int      source);

#endif //!__VALI_ACPI_TABLES_H__
