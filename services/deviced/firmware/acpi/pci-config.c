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
 * PCI configuration space for AML (PCI_Config operation regions and
 * AcpiOsReadPciConfiguration), docs/acpi-device-bus-design.md, D7.
 *
 * One rule on every architecture:
 *   1. When a registered PCI host of deviced covers the segment and bus, the
 *      access goes through that host (PciConfigRead, PciConfigWrite), the
 *      same accessor the PCI bus uses. The host holds the ECAM window or the
 *      legacy ports, which the kernel would not register a second time.
 *   2. Otherwise one access is done on its own. The 4 KiB configuration page
 *      of the function, from the ECAM windows of the MCFG table, is
 *      registered as device I/O, mapped, accessed, unmapped and removed. On
 *      x86, an access the MCFG does not cover goes through the legacy ports
 *      0xCF8 and 0xCFC in the same way, for segment 0 and registers below
 *      256 only. Anything else is not covered.
 * Nothing stays mapped or registered between two accesses. The kernel takes
 * a destroyed registration out of its registry at once, so the next access
 * can register the same page again.
 *
 * Once the caller of the namespace load gave up while AML still runs, every
 * access is refused (AcpiNamespaceLoadAbandoned). The PCI step can then
 * register hosts at any time, and the ports of a legacy host may not be in
 * the port map of the AML thread yet (the port window rule in sci.c).
 *
 * Device I/O is always mapped as Device memory, whatever cache bits the
 * firmware memory map gives the ECAM window.
 */

#include <bus/pci/config.h>
#include <ddk/io.h>
#include <firmware/acpi/namespace.h>
#include <firmware/acpi/pci.h>
#include <ddk/pci/mcfg.h>
#include <os/syslog.h>

// Bytes of configuration space of one PCI function in an ECAM window.
#define __PCI_FUNCTION_CONFIG_SIZE 4096U

#if defined(__i386__) || defined(__amd64__)
// The legacy configuration ports of x86. One access writes the address of
// the register to 0xCF8 and then reads or writes the data port at 0xCFC.
// They reach segment 0 and the first 256 bytes of each function only.
#define __PCI_PORTS_BASE           0xCF8
#define __PCI_PORTS_LENGTH         8
#define __PCI_PORTS_ADDRESS        0x00
#define __PCI_PORTS_DATA           0x04
#define __PCI_PORTS_CONFIG_SIZE    256U
// Bit 31 of the address enables the configuration access.
#define __PCI_PORTS_ENABLE         0x80000000U
#endif

/**
 * What is known about the MCFG table. It is read once, before any AML can do
 * PCI accesses, and never released.
 */
enum __McfgState {
    __McfgNotRead,
    __McfgAbsent,
    __McfgValid,
    __McfgInvalid
};

static ACPI_TABLE_HEADER* g_pciMcfg;
static enum __McfgState   g_pciMcfgState = __McfgNotRead;

/**
 * Whether the refusal after an abandoned namespace load was logged. Only
 * the first refusal is logged, as AML may access many registers after it.
 * Only the AML thread reads and writes it.
 */
enum __RefusalLogState {
    __RefusalNotLogged,
    __RefusalLogged
};

static enum __RefusalLogState g_abandonedRefusal = __RefusalNotLogged;

void
AcpiPciInitializeConfig(void)
{
    ACPI_TABLE_HEADER* table;
    ACPI_STATUS        status;
    oserr_t            oserr;

    status = AcpiGetTable(ACPI_SIG_MCFG, 0, &table);
    if (status == AE_NOT_FOUND) {
        g_pciMcfgState = __McfgAbsent;
        return;
    }

    if (ACPI_FAILURE(status)) {
        ERROR("ACPI PCI: reading the MCFG failed (%s); configuration access disabled",
              AcpiFormatException(status));
        g_pciMcfgState = __McfgInvalid;
        return;
    }

    oserr = __PciValidateMcfg(table, table->Length);
    if (oserr != OS_EOK) {
        ERROR("ACPI PCI: invalid MCFG (%u); configuration access disabled", oserr);
        g_pciMcfgState = __McfgInvalid;
        AcpiPutTable(table);
        return;
    }

    g_pciMcfg = table;
    g_pciMcfgState = __McfgValid;
}

/**
 * @brief Does one access in the configuration page of one function.
 *
 * Registers the page as device I/O, maps it, reads or writes one register,
 * unmaps it and removes the registration again.
 *
 * @param id       The function, for the log lines.
 * @param physical The physical address of the function's configuration space.
 *                 Must be 4 KiB aligned.
 * @param reg      Byte offset of the register.
 * @param bytes    Access size: 1, 2 or 4 bytes.
 * @param value    The value to write, or receives the value read.
 * @param write    Non-zero for a write.
 * @return AE_OK. AE_NO_MEMORY when the page could not be registered or
 *         mapped. AE_ERROR when the write or a step after the access failed.
 */
static ACPI_STATUS
__AccessConfigFunction(
    _In_    const ACPI_PCI_ID* id,
    _In_    uint64_t           physical,
    _In_    UINT32             reg,
    _In_    size_t             bytes,
    _InOut_ UINT64*            value,
    _In_    int                write)
{
    DeviceIo_t  io;
    ACPI_STATUS result = AE_OK;
    oserr_t     status;

    if (physical > UINTPTR_MAX - (__PCI_FUNCTION_CONFIG_SIZE - 1)) {
        ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: configuration space at 0x%llx is out of the address range",
              id->Segment, id->Bus, id->Device, id->Function, reg, (unsigned long long)physical);
        return AE_NO_MEMORY;
    }

    status = DeviceIoCreateMemory(&io, (uintptr_t)physical, __PCI_FUNCTION_CONFIG_SIZE);
    if (status != OS_EOK) {
        WARNING("ACPI PCI: %u:%u:%u.%u register 0x%x: registering configuration space at 0x%llx failed: %u",
                id->Segment, id->Bus, id->Device, id->Function, reg, (unsigned long long)physical, status);
        return AE_NO_MEMORY;
    }

    status = DeviceIoAcquire(&io);
    if (status != OS_EOK) {
        ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: mapping configuration space at 0x%llx failed: %u",
              id->Segment, id->Bus, id->Device, id->Function, reg, (unsigned long long)physical, status);
        result = AE_NO_MEMORY;
        goto destroy;
    }

    // DeviceIoRead and DeviceIoWrite do one volatile access of the given
    // size, ordered against other device register accesses.
    if (write) {
        status = DeviceIoWrite(&io, reg, (size_t)*value, bytes);
        if (status != OS_EOK) {
            ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: writing configuration space at 0x%llx failed: %u",
                  id->Segment, id->Bus, id->Device, id->Function, reg, (unsigned long long)physical, status);
            result = AE_ERROR;
        }
    } else {
        *value = DeviceIoRead(&io, reg, bytes);
    }

    status = DeviceIoRelease(&io);
    if (status != OS_EOK) {
        ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: unmapping configuration space at 0x%llx failed: %u",
              id->Segment, id->Bus, id->Device, id->Function, reg, (unsigned long long)physical, status);
        result = AE_ERROR;
    }

destroy:
    status = DeviceIoDestroy(&io);
    if (status != OS_EOK) {
        ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: removing the registration of configuration space at 0x%llx failed: %u",
              id->Segment, id->Bus, id->Device, id->Function, reg, (unsigned long long)physical, status);
        result = AE_ERROR;
    }
    return result;
}

#if defined(__i386__) || defined(__amd64__)
/**
 * @brief Does one access through the legacy configuration ports.
 *
 * Registers the ports 0xCF8 to 0xCFF as device I/O, writes the address of
 * the register to 0xCF8, reads or writes the data port and removes the
 * registration again. Only called when no host of deviced holds the ports:
 * the legacy host only exists for a root that it then covers, and while it
 * holds the ports the kernel refuses this registration.
 *
 * @param id    The function. The segment must be 0.
 * @param reg   Byte offset of the register, below 256.
 * @param bytes Access size: 1, 2 or 4 bytes, and reg aligned to it.
 * @param value The value to write, or receives the value read.
 * @param write Non-zero for a write.
 * @return AE_OK. AE_ACCESS when the ports could not be registered or
 *         acquired. AE_ERROR when a port write or a step after the access
 *         failed.
 */
static ACPI_STATUS
__AccessConfigPorts(
    _In_    const ACPI_PCI_ID* id,
    _In_    UINT32             reg,
    _In_    size_t             bytes,
    _InOut_ UINT64*            value,
    _In_    int                write)
{
    DeviceIo_t  io;
    ACPI_STATUS result = AE_OK;
    size_t      address;
    size_t      dataPort;
    oserr_t     status;

    status = DeviceIoCreatePort(&io, __PCI_PORTS_BASE, __PCI_PORTS_LENGTH);
    if (status != OS_EOK) {
        WARNING("ACPI PCI: %u:%u:%u.%u register 0x%x: registering the configuration ports failed: %u",
                id->Segment, id->Bus, id->Device, id->Function, reg, status);
        return AE_ACCESS;
    }

    status = DeviceIoAcquire(&io);
    if (status != OS_EOK) {
        ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: acquiring the configuration ports failed: %u",
              id->Segment, id->Bus, id->Device, id->Function, reg, status);
        result = AE_ACCESS;
        goto destroy;
    }

    // The address selects the aligned 32-bit register. A smaller access
    // uses the byte lane of the data port that holds the register.
    address = __PCI_PORTS_ENABLE | ((size_t)id->Bus << 16) | ((size_t)id->Device << 11) |
              ((size_t)id->Function << 8) | (reg & 0xFC);
    dataPort = __PCI_PORTS_DATA + (reg & 0x3);
    status = DeviceIoWrite(&io, __PCI_PORTS_ADDRESS, address, 4);
    if (status != OS_EOK) {
        ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: selecting the register failed: %u",
              id->Segment, id->Bus, id->Device, id->Function, reg, status);
        result = AE_ERROR;
        goto release;
    }

    if (write) {
        status = DeviceIoWrite(&io, dataPort, (size_t)*value, bytes);
        if (status != OS_EOK) {
            ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: writing the data port failed: %u",
                  id->Segment, id->Bus, id->Device, id->Function, reg, status);
            result = AE_ERROR;
        }
    } else {
        *value = DeviceIoRead(&io, dataPort, bytes);
    }

release:
    status = DeviceIoRelease(&io);
    if (status != OS_EOK) {
        ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: releasing the configuration ports failed: %u",
              id->Segment, id->Bus, id->Device, id->Function, reg, status);
        result = AE_ERROR;
    }

destroy:
    status = DeviceIoDestroy(&io);
    if (status != OS_EOK) {
        ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: removing the registration of the configuration ports failed: %u",
              id->Segment, id->Bus, id->Device, id->Function, reg, status);
        result = AE_ERROR;
    }
    return result;
}
#endif

/**
 * @brief Does the access through the registered PCI host that covers the
 * segment and bus, if there is one.
 *
 * @return OS_ENOENT when no host covers the bus and nothing was done. For
 *         any other answer, *resultOut holds the answer for ACPICA, and a
 *         failure has been logged.
 */
static oserr_t
__AccessThroughHost(
    _In_    const ACPI_PCI_ID* id,
    _In_    UINT32             reg,
    _In_    size_t             bytes,
    _InOut_ UINT64*            value,
    _In_    int                write,
    _Out_   ACPI_STATUS*       resultOut)
{
    size_t  hostValue = 0;
    oserr_t status;

    if (write) {
        status = PciConfigWrite(id->Segment, id->Bus, id->Device, id->Function, reg, bytes, (size_t)*value);
    } else {
        status = PciConfigRead(id->Segment, id->Bus, id->Device, id->Function, reg, bytes, &hostValue);
    }

    switch (status) {
        case OS_EOK:
            if (!write) {
                *value = hostValue;
            }
            *resultOut = AE_OK;
            break;
        case OS_ENOENT:
            break;
        case OS_ENOTSUPPORTED:
            *resultOut = AE_NOT_EXIST;
            WARNING("ACPI PCI: %u:%u:%u.%u register 0x%x: the PCI host of this bus can't reach the register: %s",
                    id->Segment, id->Bus, id->Device, id->Function, reg, AcpiFormatException(*resultOut));
            break;
        case OS_EINVALPARAMS:
            ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: the PCI host refused a %u byte access: %u",
                  id->Segment, id->Bus, id->Device, id->Function, reg, (unsigned)bytes, status);
            *resultOut = AE_BAD_PARAMETER;
            break;
        default:
            ERROR("ACPI PCI: %u:%u:%u.%u register 0x%x: the access through the PCI host failed: %u",
                  id->Segment, id->Bus, id->Device, id->Function, reg, status);
            *resultOut = AE_ERROR;
            break;
    }
    return status;
}

ACPI_STATUS
AcpiPciConfig(
    _In_    ACPI_PCI_ID* id,
    _In_    UINT32       reg,
    _InOut_ UINT64*      value,
    _In_    UINT32       width,
    _In_    int          write)
{
    const ACPI_MCFG_ALLOCATION* entry = NULL;
    ACPI_STATUS                 result = AE_OK;
    uint64_t                    physical;
    size_t                      bytes;

    // PCI configuration accesses are 8, 16 or 32 bits. ACPICA splits wider
    // fields for us, and any other width could cross into the next register
    // or function without anyone noticing.
    if (width != 8 && width != 16 && width != 32) {
        return AE_BAD_PARAMETER;
    }

    bytes = width / 8;
    if (id->Bus > 255 || id->Device > 31 || id->Function > 7) {
        return AE_BAD_PARAMETER;
    }

    if (reg >= __PCI_FUNCTION_CONFIG_SIZE || bytes > __PCI_FUNCTION_CONFIG_SIZE - reg || (reg & (bytes - 1))) {
        return AE_BAD_PARAMETER;
    }

    // After the caller of the namespace load gave up, the namespace is
    // failed and no PCI root comes from it, while the PCI step goes on. It
    // may register a legacy host whose ports were acquired on the main unit
    // while this thread was running, so the port map of this thread does
    // not hold them yet. An access of its own would take the ports or the
    // ECAM page away from the host. So nothing is accessed.
    // One window stays open: an access that passed this check just before
    // the caller gave up can still find a host registered after it. That
    // needs the main unit to give up on the load and set up the host while
    // this thread runs the few instructions up to PciFindHost without being
    // switched out, as a switch reloads the port map. If it happens, the
    // port access faults and the kernel copies the new map in and runs the
    // access again (kernel/arch/x86/interrupts/tss.c).
    if (AcpiNamespaceLoadAbandoned()) {
        if (g_abandonedRefusal == __RefusalNotLogged) {
            g_abandonedRefusal = __RefusalLogged;
            WARNING("ACPI PCI: %u:%u:%u.%u register 0x%x: the namespace load was abandoned, PCI configuration "
                    "access is refused from now on: %s",
                    id->Segment, id->Bus, id->Device, id->Function, reg, AcpiFormatException(AE_ACCESS));
        }
        return AE_ACCESS;
    }

    // 1. Through the PCI host that covers the bus, when one is registered.
    if (__AccessThroughHost(id, reg, bytes, value, write, &result) != OS_ENOENT) {
        return result;
    }

    // 2. One access on its own, from the MCFG.
    if (g_pciMcfgState == __McfgInvalid) {
        WARNING("ACPI PCI: %u:%u:%u.%u register 0x%x: no configuration access, the MCFG is invalid: %s",
                id->Segment, id->Bus, id->Device, id->Function, reg, AcpiFormatException(AE_BAD_DATA));
        return AE_BAD_DATA;
    }

    if (g_pciMcfgState == __McfgValid) {
        entry = __PciFindMcfg(g_pciMcfg, id->Segment, id->Bus, id->Bus);
    }

    if (entry != NULL) {
        physical = entry->Address + ((uint64_t)id->Bus << 20) +
            ((uint64_t)id->Device << 15) + ((uint64_t)id->Function << 12);
        return __AccessConfigFunction(id, physical, reg, bytes, value, write);
    }

#if defined(__i386__) || defined(__amd64__)
    // The legacy ports only reach segment 0 and the first 256 bytes.
    if (id->Segment == 0 && reg + bytes <= __PCI_PORTS_CONFIG_SIZE) {
        return __AccessConfigPorts(id, reg, bytes, value, write);
    }
#endif

    WARNING("ACPI PCI: %u:%u:%u.%u register 0x%x: no PCI host, MCFG window or configuration port reaches it: %s",
            id->Segment, id->Bus, id->Device, id->Function, reg, AcpiFormatException(AE_NOT_EXIST));
    return AE_NOT_EXIST;
}
