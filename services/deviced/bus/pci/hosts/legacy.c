/**
 * MollenOS
 *
 * Copyright (C) Philip Meulengracht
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

//#define __TRACE

#include <bus/pci/dma.h>
#include <bus/pci/hosts/legacy.h>
#include <bus/pci/host-private.h>
#include <ddk/utils.h>
#include <core/io.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>

#ifdef __OSCONFIG_HAS_LEGACY_PCI

// Legacy PCI configuration access uses the address port at 0xCF8 and the
// data port at 0xCFC. The host must acquire both ports before accessing them.
#define PCI_IO_BASE                     0xCF8
#define PCI_IO_LENGTH                   8
#define PCI_REGISTER_SELECT             0x00
#define PCI_REGISTER_DATA               0x04

static void
__LegacySelect(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ size_t       Register)
{
    size_t  address;
    oserr_t status;

    // Bit 31 enables configuration access. The data port selects the byte
    // within the aligned 32-bit register.
    address = 0x80000000 | (Bus << 16) | (Device << 11) |
              (Function << 8) | (Register & 0xFC);
    status = DeviceIoWrite(&Io->IoSpace, PCI_REGISTER_SELECT, address, 4);
    if (status != OS_EOK) {
        ERROR("__LegacySelect %u:%u.%u register 0x%x selection failed: %u",
            Bus, Device, Function, (unsigned)Register, status);
    }
}

// Sub-dword accesses select a byte lane within the 32-bit data port.
#define __LEGACY_DATA_PORT(Register, Width) (PCI_REGISTER_DATA + ((Register) & 0x3 & ~((Width) - 1)))

// One access is two port accesses: the address goes to 0xCF8, then the data
// port is read or written. Another access between the two would change the
// address, so the lock is held from the address write until the data access
// is done. The bus scan and the AML handler (through PciConfigRead) can
// access at the same time. Statically initialized, so it needs no setup.
static mtx_t g_legacyPortLock = MUTEX_INIT(mtx_plain);

static size_t
__LegacyRead(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       width)
{
    size_t value;
    int    status;

    status = mtx_lock(&g_legacyPortLock);
    if (status != thrd_success) {
        ERROR("__LegacyRead %u:%u.%u register 0x%x: locking the configuration ports failed: %i",
            bus, slot, function, (unsigned)reg, status);
        return (size_t)-1;
    }

    __LegacySelect(host, bus, slot, function, reg);
    value = DeviceIoRead(&host->IoSpace, __LEGACY_DATA_PORT(reg, width), width);

    status = mtx_unlock(&g_legacyPortLock);
    if (status != thrd_success) {
        ERROR("__LegacyRead %u:%u.%u register 0x%x: unlocking the configuration ports failed: %i",
            bus, slot, function, (unsigned)reg, status);
    }
    return value;
}

static void
__LegacyWrite(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       value,
    _In_ size_t       width)
{
    oserr_t status;
    int     lockStatus;

    lockStatus = mtx_lock(&g_legacyPortLock);
    if (lockStatus != thrd_success) {
        ERROR("__LegacyWrite %u:%u.%u register 0x%x: locking the configuration ports failed: %i",
            bus, slot, function, (unsigned)reg, lockStatus);
        return;
    }

    __LegacySelect(host, bus, slot, function, reg);
    status = DeviceIoWrite(&host->IoSpace, __LEGACY_DATA_PORT(reg, width), value, width);
    if (status != OS_EOK) {
        ERROR("__LegacyWrite %u:%u.%u register 0x%x failed: %u",
            bus, slot, function, (unsigned)reg, status);
    }

    lockStatus = mtx_unlock(&g_legacyPortLock);
    if (lockStatus != thrd_success) {
        ERROR("__LegacyWrite %u:%u.%u register 0x%x: unlocking the configuration ports failed: %i",
            bus, slot, function, (unsigned)reg, lockStatus);
    }
}

static oserr_t
__LegacyGetDmaDescription(
    _In_  PciHost_t*                host,
    _Out_ struct PciDmaDescription* description)
{
    // Reaching a device through these I/O ports says nothing about its DMA rules.
    // If the host comes from ACPI, the rules the kernel stored for the root are
    // used, even though this host reads configuration through these ports.
    if (host->AcpiRootId != 0) {
        return PciHostGetAcpiDma(host, description);
    }
    return PciHostGetIdentityDma(host, description);
}

static const struct PciHostOperations g_pciLegacyOperations = {
    .GetDmaDescription = __LegacyGetDmaDescription,
    .Read = __LegacyRead,
    .Write = __LegacyWrite
};
#endif

#ifdef __OSCONFIG_HAS_LEGACY_PCI
oserr_t
PciLegacyHostCreate(
    _Out_ PciHost_t** hostOut)
{
    PciHost_t* bus;
    oserr_t    oserr;
    oserr_t    cleanup;

    TRACE("PciLegacyHostCreate()");

    *hostOut = NULL;

    bus = (PciHost_t*)malloc(sizeof(PciHost_t));
    if (!bus) {
        ERROR("PciLegacyHostCreate failed to allocate host");
        return OS_EOOM;
    }

    memset(bus, 0, sizeof(PciHost_t));
    bus->Identification.BusEnd = 255;
    bus->Operations = &g_pciLegacyOperations;
    bus->IoResourcePolicy = PciIoResourcePorts;
    // The configuration ports only exist on a PC, where a request that no
    // device answers reads as all ones.
    bus->DownLinkRead = PciHostDownLinkReadsOnes;

    oserr = DeviceIoCreatePort(&bus->IoSpace, PCI_IO_BASE, PCI_IO_LENGTH);
    if (oserr != OS_EOK) {
        ERROR("PciLegacyHostCreate failed to create configuration ports: %u", oserr);
        free(bus);
        return oserr;
    }

    oserr = DeviceIoAcquire(&bus->IoSpace);
    if (oserr != OS_EOK) {
        ERROR("PciLegacyHostCreate failed to acquire configuration ports: %u", oserr);
        cleanup = DmIoRelease(&bus->IoSpace, &bus->IoAcquired);
        if (cleanup != OS_EOK) {
            ERROR("PciLegacyHostCreate failed to destroy configuration ports: %u", cleanup);
            // Return the host so the caller can retry cleanup with PciHostDestroy.
            *hostOut = bus;
        } else {
            free(bus);
        }
        return oserr;
    }
    bus->IoAcquired = 1;
    bus->LegacyScan = 1;

    *hostOut = bus;
    return OS_EOK;
}
#endif
