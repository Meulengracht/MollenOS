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

//#define __TRACE

#include <bus/pci/config.h>
#include <bus/pci/device.h>
#include <internal/_syscalls.h>
#include <ddk/utils.h>
#include <string.h>

#include "runtime-private.h"
#include <bus/rp1/registers.h>

static uint32_t
__Rp1ConfigRead(
    _In_ void*  context,
    _In_ size_t offset,
    _In_ size_t width)
{
    struct Rp1Runtime* runtime = context;
    return PciDeviceRead(runtime->Bus->Parent, offset, width);
}

static void
__Rp1ConfigWrite(
    _In_ void*    context,
    _In_ size_t   offset,
    _In_ uint32_t value,
    _In_ size_t   width)
{
    struct Rp1Runtime* runtime = context;
    PciDeviceWrite(runtime->Bus->Parent, offset, value, width);
}

static oserr_t
__Rp1MapIo(
    _InOut_ DeviceIo_t* io,
    _In_    uint64_t    address,
    _In_    size_t      length)
{
    oserr_t status;

    TRACE("__Rp1MapIo(address=0x%llx, length=%zu)", (unsigned long long)address, length);
    
    // The caller supplies a nonzero length. Both ends of the range must fit
    // in uintptr_t before converting the start address.
    if (address > UINTPTR_MAX || length - 1 > UINTPTR_MAX - address) {
        WARNING("__Rp1MapIo: unsupported address 0x%llx, length %zu", (unsigned long long)address, length);
        return OS_ENOTSUPPORTED;
    }

    // Keep the registered range if mapping it fails. Stop can then remove the
    // registration later.
    if (io->Id == UUID_INVALID) {
        status = DeviceIoCreateMemory(io, (uintptr_t)address, length);
        if (status != OS_EOK) {
            ERROR("__Rp1MapIo: DeviceIoCreateMemory address 0x%llx, length %zu failed: %u",
                  (unsigned long long)address, length, status);
            return status;
        }
    }
    
    status = DeviceIoAcquire(io);
    if (status != OS_EOK) {
        ERROR("__Rp1MapIo: DeviceIoAcquire id %u failed: %u; registered range kept", io->Id, status);
    }
    return status;
}

static oserr_t
__Rp1UnmapIo(
    _InOut_ DeviceIo_t* io)
{
    oserr_t status;

    TRACE("__Rp1UnmapIo(id=%u, mapping=0x%" PRIxIN ")", io->Id, io->Access.Memory.VirtualBase);
    // Remove the mapping before its registration. Keep track of both if either
    // step fails so Stop can try again.
    if (io->Access.Memory.VirtualBase != 0) {
        status = DeviceIoRelease(io);
        if (status != OS_EOK) {
            ERROR("__Rp1UnmapIo: DeviceIoRelease id %u failed: %u", io->Id, status);
            return status;
        }
        io->Access.Memory.VirtualBase = 0;
    }

    if (io->Id != UUID_INVALID) {
        status = DeviceIoDestroy(io);
        if (status != OS_EOK) {
            ERROR("__Rp1UnmapIo: DeviceIoDestroy id %u failed: %u", io->Id, status);
            return status;
        }
    }
    memset(io, 0, sizeof(*io));
    return OS_EOK;
}

static oserr_t
__Rp1TableMap(
    _In_  void*                       context,
    _In_  const struct PciMsixRegion* region,
    _Out_ void**                      mapping)
{
    struct Rp1Runtime* runtime = context;
    oserr_t status;

    status = __Rp1MapIo(&runtime->Pci.Table, region->Address, region->Length);
    if (status != OS_EOK) {
        ERROR("__Rp1TableMap: __Rp1MapIo table failed: %u", status);
        return status;
    }
    *mapping = &runtime->Pci.Table;
    return OS_EOK;
}

static oserr_t
__Rp1TableUnmap(
    _In_ void*  context,
    _In_ void*  mapping,
    _In_ size_t length)
{
    (void)context;
    (void)length;
    return __Rp1UnmapIo(mapping);
}

static uint32_t
__Rp1TableRead(
    _In_ void*  mapping,
    _In_ size_t offset)
{
    return (uint32_t)DeviceIoRead(mapping, offset, 4);
}

static void
__Rp1TableWrite(
    _In_ void*    mapping,
    _In_ size_t   offset,
    _In_ uint32_t value)
{
    oserr_t status;

    // The write callback has no error result. The MSI-X code checks the value
    // with a separate read after this callback returns.
    status = DeviceIoWrite(mapping, offset, value, 4);
    if (status != OS_EOK) {
        ERROR("__Rp1TableWrite: DeviceIoWrite offset 0x%zx, value 0x%x failed: %u", offset, value, status);
    }
    // Complete the posted PCI write before returning.
    (void)DeviceIoRead(mapping, offset, 4);
}

// Fills in the MSI-X access callbacks and checks that the device's MSI-X
// table has room for every RP1 source. Changes no PCI settings.
static oserr_t
__Rp1ProbeMessages(
    _InOut_ struct Rp1Runtime* runtime)
{
    struct PciMsixLayout layout;
    oserr_t              status;

    runtime->Pci.Access = (struct MsixDeviceOperations){
        .Config = {
            runtime,
            __Rp1ConfigRead,
            __Rp1ConfigWrite
        },
        .Bars = runtime->Bus->Bars,
        .Map = __Rp1TableMap,
        .Unmap = __Rp1TableUnmap,
        .Read = __Rp1TableRead,
        .Write = __Rp1TableWrite
    };
    
    // Check the device's MSI-X table location and size before changing PCI
    // settings or reserving interrupt messages.
    status = PciMsixProbe(&runtime->Pci.Access, &layout);
    if (status != OS_EOK) {
        ERROR("__Rp1ProbeMessages: PciMsixProbe failed: %u", status);
        return status;
    }
    
    if (layout.Count < FDT_RP1_INTERRUPT_COUNT) {
        WARNING("__Rp1ProbeMessages: MSI-X capacity %u is below required %u", layout.Count, FDT_RP1_INTERRUPT_COUNT);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Turns off bus mastering and legacy interrupts and checks the readback.
// Stores the command value found before the change in originalCommand.
static oserr_t
__Rp1QuiesceCommand(
    _InOut_ struct Rp1Runtime* runtime,
    _Out_   uint16_t*          originalCommand)
{
    uint16_t command;
    uint32_t actualCommand;

    // Disable legacy interrupts and bus mastering while setting up the shared
    // messages and RP1 registers.
    *originalCommand = (uint16_t)__Rp1ConfigRead(runtime, PCI_COMMAND_OFFSET, 2);
    runtime->Pci.CommandTouched = 1;
    command = (*originalCommand & ~PCI_COMMAND_BUSMASTER) | PCI_COMMAND_INTDISABLE;
    __Rp1ConfigWrite(runtime, PCI_COMMAND_OFFSET, command, 2);
    
    actualCommand = __Rp1ConfigRead(runtime, PCI_COMMAND_OFFSET, 2);
    if (actualCommand != command) {
        ERROR("__Rp1QuiesceCommand: quiescing PCI command readback 0x%x, expected 0x%x", actualCommand, command);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Disables every RP1 interrupt and points each MSI-X entry at the shared
// disabled message. Stops at the first failure, leaving later sources as
// they were.
static oserr_t
__Rp1DisableSources(
    _InOut_ struct Rp1Runtime* runtime)
{
    DeviceInterruptMessage_t   message;
    struct PciInterruptRequest request;
    unsigned int               i;
    oserr_t                    status;

    // Keep each RP1 interrupt disabled while pointing its MSI-X entry at the
    // shared disabled message. This prevents it from firing during setup.
    // All unused entries use the same disabled message, so read it only once.
    status = Syscall_InterruptGetMessage(runtime->Pci.Allocation, 0, &message);
    if (status != OS_EOK) {
        ERROR("__Rp1DisableSources: Syscall_InterruptGetMessage allocation %u failed: %u",
              runtime->Pci.Allocation, status);
        return status;
    }
    
    // Disable every RP1 interrupt before allowing MSI-X messages to be sent.
    for (i = 0; i < FDT_RP1_INTERRUPT_COUNT; i++) {
        status = DeviceIoWrite(
            &runtime->Pci.Apbs,
            RP1_IRQ_CLEAR + RP1_IRQ_CFG(i),
            RP1_IRQ_ENABLE | RP1_IRQ_IACK_ENABLE,
            4
        );
        if (status != OS_EOK) {
            ERROR("__Rp1DisableSources: DeviceIoWrite source %u, APBS offset 0x%x failed: %u",
                  i, RP1_IRQ_CLEAR + RP1_IRQ_CFG(i), status);
            return status;
        }
        
        (void)DeviceIoRead(&runtime->Pci.Apbs, RP1_IRQ_CFG(i), 4);
        request = (struct PciInterruptRequest){
            .Operation = PciInterruptProgram,
            .Allocation = runtime->Pci.Allocation,
            .Strategy = INTERRUPT_STRATEGY_MSIX,
            .Index = i,
            .AddressLow = message.AddressLow,
            .AddressHigh = message.AddressHigh,
            .Data = message.Data
        };
        
        status = PciMsixControl(&runtime->Pci.Access, &runtime->Pci.State, &request);
        if (status != OS_EOK) {
            ERROR("__Rp1DisableSources: PciMsixControl Program allocation %u, entry %u failed: %u",
                  request.Allocation, i, status);
            return status;
        }
    }
    return OS_EOK;
}

// Enables MSI-X on the device and masks every table entry. Stops at the
// first failure.
static oserr_t
__Rp1EnableMasked(
    _InOut_ struct Rp1Runtime* runtime)
{
    struct PciInterruptRequest request;
    unsigned int               i;
    oserr_t                    status;

    request = (struct PciInterruptRequest){
        .Operation = PciInterruptEnable,
        .Allocation = runtime->Pci.Allocation,
        .Strategy = INTERRUPT_STRATEGY_MSIX
    };
    
    status = PciMsixControl(&runtime->Pci.Access, &runtime->Pci.State, &request);
    if (status != OS_EOK) {
        ERROR("__Rp1EnableMasked: PciMsixControl Enable allocation %u failed: %u", request.Allocation, status);
        return status;
    }
    
    for (i = 0; i < FDT_RP1_INTERRUPT_COUNT; i++) {
        status = Rp1SourceSetTableMask(runtime, i, 1);
        if (status != OS_EOK) {
            ERROR("__Rp1EnableMasked: Rp1SourceSetTableMask source %u failed: %u", i, status);
            return status;
        }
    }
    return OS_EOK;
}

// Reads the SYSINFO chip ID at the start of BAR1 into bus->ChipId, and
// refuses any RP1 but C0. Memory decoding must be on. The mapping stays in
// runtime->Pci.Sysinfo until Rp1PciMessagesStop.
static oserr_t
__Rp1CheckChip(
    _InOut_ struct Rp1Runtime* runtime)
{
    struct Rp1Bus* bus = runtime->Bus;
    oserr_t        status;

    status = __Rp1MapIo(
        &runtime->Pci.Sysinfo,
        bus->Bars[RP1_SYSINFO_BAR].CpuAddress + RP1_SYSINFO_OFFSET,
        RP1_SYSINFO_LENGTH
    );
    if (status != OS_EOK) {
        ERROR("__Rp1CheckChip: __Rp1MapIo SYSINFO failed: %u", status);
        return status;
    }

    bus->ChipId = (uint32_t)DeviceIoRead(&runtime->Pci.Sysinfo, RP1_SYSINFO_CHIP_ID, 4);
    if (bus->ChipId != RP1_CHIP_ID_C0) {
        ERROR("__Rp1CheckChip: RP1 chip ID 0x%x is not supported, only 0x%x (C0) is",
              bus->ChipId, RP1_CHIP_ID_C0);
        return OS_ENOTSUPPORTED;
    }
    DEBUG("__Rp1CheckChip: RP1 C0, chip ID 0x%x", bus->ChipId);
    return OS_EOK;
}

// Steps:
// 1. Check the MSI-X table (__Rp1ProbeMessages).
// 2. Stop bus mastering and legacy interrupts (__Rp1QuiesceCommand).
// 3. Reserve all MSI-X entries. This turns memory decoding on.
// 4. Check that the chip is RP1 C0 (__Rp1CheckChip), then map the RP1
//    interrupt registers.
// 5. Disable each RP1 interrupt and program it with the disabled message
//    (__Rp1DisableSources).
// 6. Enable MSI-X with every entry masked (__Rp1EnableMasked).
// 7. Turn bus mastering back on.
// Nothing can send a message until every entry is masked, and bus mastering
// stays off until then. No RP1 register is written before the chip check.
oserr_t
Rp1PciMessagesStart(
    _InOut_ struct Rp1Runtime* runtime)
{
    uint16_t originalCommand;
    uint16_t command;
    uint32_t actualCommand;
    oserr_t  status;

    struct PciInterruptRequest request = {
        .Operation = PciInterruptReserve,
        .Strategy = INTERRUPT_STRATEGY_MSIX,
        .Count = FDT_RP1_INTERRUPT_COUNT
    };

    TRACE("Rp1PciMessagesStart(bus=%p, allocation=%u)", runtime->Bus, runtime->Pci.Allocation);
    status = __Rp1ProbeMessages(runtime);
    if (status != OS_EOK) {
        return status;
    }

    status = __Rp1QuiesceCommand(runtime, &originalCommand);
    if (status != OS_EOK) {
        return status;
    }
    
    request.Allocation = runtime->Pci.Allocation;
    // Reserve all MSI-X entries together. Use one disabled message for entries
    // that are not assigned to a child.
    status = PciMsixControl(&runtime->Pci.Access, &runtime->Pci.State, &request);
    if (status != OS_EOK) {
        ERROR("Rp1PciMessagesStart: PciMsixControl Reserve allocation %u failed: %u", request.Allocation, status);
        return status;
    }

    // The reservation turned memory decoding on. Check the chip before any
    // RP1 register is written.
    status = __Rp1CheckChip(runtime);
    if (status != OS_EOK) {
        return status;
    }

    status = __Rp1MapIo(
        &runtime->Pci.Apbs,
        runtime->Bus->Bars[RP1_PCIE_APBS_BAR].CpuAddress + RP1_PCIE_APBS_OFFSET,
        RP1_PCIE_APBS_LENGTH
    );
    if (status != OS_EOK) {
        ERROR("Rp1PciMessagesStart: __Rp1MapIo APBS failed: %u", status);
        return status;
    }
    
    status = __Rp1DisableSources(runtime);
    if (status != OS_EOK) {
        return status;
    }

    status = __Rp1EnableMasked(runtime);
    if (status != OS_EOK) {
        return status;
    }

    // DMA settings for the host and its children were checked earlier.
    command = originalCommand | PCI_COMMAND_MMIO | PCI_COMMAND_BUSMASTER | PCI_COMMAND_INTDISABLE;
    __Rp1ConfigWrite(runtime, PCI_COMMAND_OFFSET, command, 2);
   
    actualCommand = __Rp1ConfigRead(runtime, PCI_COMMAND_OFFSET, 2);
    if (actualCommand != command) {
        ERROR("Rp1PciMessagesStart: enabling PCI command readback 0x%x, expected 0x%x", actualCommand, command);
        return OS_EUNKNOWN;
    }
    TRACE("Rp1PciMessagesStart: allocation %u ready with %u masked sources",
          runtime->Pci.Allocation, FDT_RP1_INTERRUPT_COUNT);
    return OS_EOK;
}

oserr_t
Rp1PciMessagesQuiesce(
    _InOut_ struct Rp1Runtime* runtime)
{
    uint16_t                   command;
    uint32_t                   actualCommand;
    oserr_t                    status;
    struct PciInterruptRequest request = {
        .Operation = PciInterruptDisable,
        .Allocation = runtime->Pci.Allocation,
        .Strategy = INTERRUPT_STRATEGY_MSIX
    };

    TRACE("Rp1PciMessagesQuiesce(bus=%p, allocation=%u)", runtime->Bus, runtime->Pci.Allocation);
    if (runtime->Pci.CommandTouched) {
        // Disable legacy interrupts and bus mastering before disabling MSI-X
        // or removing its table mapping.
        command = (uint16_t)__Rp1ConfigRead(runtime, PCI_COMMAND_OFFSET, 2);
        command = (command & ~PCI_COMMAND_BUSMASTER) | PCI_COMMAND_INTDISABLE;
        __Rp1ConfigWrite(runtime, PCI_COMMAND_OFFSET, command, 2);
        
        actualCommand = __Rp1ConfigRead(runtime, PCI_COMMAND_OFFSET, 2);
        if (actualCommand != command) {
            ERROR("Rp1PciMessagesQuiesce: PCI command readback 0x%x, expected 0x%x", actualCommand, command);
            return OS_EUNKNOWN;
        }
    }

    if (runtime->Pci.State != NULL) {
        status = PciMsixControl(&runtime->Pci.Access, &runtime->Pci.State, &request);
        if (status != OS_EOK) {
            ERROR("Rp1PciMessagesQuiesce: PciMsixControl Disable allocation %u failed: %u",
                  request.Allocation, status);
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
Rp1PciMessagesStop(
    _InOut_ struct Rp1Runtime* runtime)
{
    oserr_t                    status;
    struct PciInterruptRequest request = {
        .Operation = PciInterruptRelease,
        .Allocation = runtime->Pci.Allocation,
        .Strategy = INTERRUPT_STRATEGY_MSIX
    };

    TRACE("Rp1PciMessagesStop(bus=%p, allocation=%u)", runtime->Bus, runtime->Pci.Allocation);
    // Release the allocation before unmapping its table. Keep the table mapped
    // if release fails so cleanup can be retried.
    if (runtime->Pci.State != NULL) {
        status = PciMsixControl(&runtime->Pci.Access, &runtime->Pci.State, &request);
        if (status != OS_EOK) {
            ERROR("Rp1PciMessagesStop: PciMsixControl Release allocation %u failed: %u", request.Allocation, status);
            return status;
        }
    }

    // Mapping may register an I/O range before failing to acquire it.
    status = __Rp1UnmapIo(&runtime->Pci.Table);
    if (status != OS_EOK) {
        ERROR("Rp1PciMessagesStop: __Rp1UnmapIo table failed: %u", status);
        return status;
    }
    
    status = __Rp1UnmapIo(&runtime->Pci.Apbs);
    if (status != OS_EOK) {
        ERROR("Rp1PciMessagesStop: __Rp1UnmapIo APBS failed: %u", status);
        return status;
    }

    status = __Rp1UnmapIo(&runtime->Pci.Sysinfo);
    if (status != OS_EOK) {
        ERROR("Rp1PciMessagesStop: __Rp1UnmapIo SYSINFO failed: %u", status);
        return status;
    }
    return OS_EOK;
}
