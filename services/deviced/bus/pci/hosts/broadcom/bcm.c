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

#include <bus/pci/host-private.h>
#include <bus/pci/dma.h>
#include <bus/pci/registers.h>
#include <bus/pci/hosts/broadcom/bcm.h>
#include <bus/pci/hosts/broadcom/registers.h>
#include <firmware/bindings/dma.h>
#include <ddk/utils.h>
#include <string.h>
#include <time.h>
#include <core/io.h>

// Outbound windows translate CPU accesses to PCI device memory. Inbound windows
// translate device DMA addresses to system memory. Each controller variant
// supplies its register layout and reset sequence. The registers are described
// in registers.h.

void
BcmPciDelay(
    _In_ long milliseconds)
{
    struct timespec interval = {
        .tv_sec = milliseconds / 1000,
        .tv_nsec = (milliseconds % 1000) * 1000000
    };
    int status;

    // Yield between hardware status checks. Callers supply a nonnegative delay.
    status = thrd_sleep(&interval, NULL);
    if (status != 0) {
        WARNING("BcmPciDelay sleep of %li ms did not complete: %i", milliseconds, status);
    }
}

oserr_t
BcmPciMapRegisters(
    _Out_ DeviceIo_t* io,
    _Out_ int*        acquired,
    _In_  uint64_t    base,
    _In_  uint64_t    length)
{
    oserr_t status;

    TRACE("BcmPciMapRegisters(base=0x%llx, length=0x%llx)",
        (unsigned long long)base, (unsigned long long)length);

    // The caller supplies an unused I/O descriptor and a cleared acquired flag.
    // Check the range before converting it to the smaller types used by I/O.
    if (length == 0) {
        ERROR("BcmPciMapRegisters empty register range");
        return OS_ENOTSUPPORTED;
    }
    if (base > UINTPTR_MAX || length > SIZE_MAX) {
        ERROR("BcmPciMapRegisters range exceeds pointer width");
        return OS_ENOTSUPPORTED;
    }
    if (length - 1 > UINTPTR_MAX - base) {
        ERROR("BcmPciMapRegisters register range wraps the CPU address space");
        return OS_ENOTSUPPORTED;
    }
    
    status = DeviceIoCreateMemory(io, (uintptr_t)base, (size_t)length);
    if (status != OS_EOK) {
        memset(io, 0, sizeof(*io));
        ERROR("BcmPciMapRegisters DeviceIoCreateMemory failed: %u", status);
        return status;
    }
   
    status = DeviceIoAcquire(io);
    if (status != OS_EOK) {
        ERROR("BcmPciMapRegisters DeviceIoAcquire failed: %u", status);
        // The caller must release the registration even when mapping it fails.
        return status;
    }
    *acquired = 1;
    return OS_EOK;
}

// Sets the START bit of the calibration block and checks that it latched.
// Read the bit back because a successful write does not prove that the
// hardware accepted the request.
static oserr_t
__BcmRescalStart(
    _In_ DeviceIo_t* reset)
{
    uint32_t value;
    oserr_t  status;

    value = (uint32_t)DeviceIoRead(reset, BCM_PCIE_RESCAL_START, 4);
    status = DeviceIoWrite(reset, BCM_PCIE_RESCAL_START, value | BCM_PCIE_RESCAL_START_BIT, 4);
    if (status != OS_EOK) {
        ERROR("BcmPciRescal failed to start calibration: %u", status);
        return status;
    }

    value = (uint32_t)DeviceIoRead(reset, BCM_PCIE_RESCAL_START, 4);
    if (!(value & BCM_PCIE_RESCAL_START_BIT)) {
        ERROR("BcmPciRescal start bit did not latch, read back 0x%x", value);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Waits a bounded time for the calibration block to report that it finished.
// An all-ones read means the block does not answer and is not a finished run.
static oserr_t
__BcmRescalWait(
    _In_ DeviceIo_t* reset)
{
    uint32_t     value = 0;
    unsigned int attempt;

    for (attempt = 0; attempt < BCM2712_REGISTER_POLL_ATTEMPTS; attempt++) {
        value = (uint32_t)DeviceIoRead(reset, BCM_PCIE_RESCAL_STATUS, 4);
        if (value != UINT32_MAX && (value & BCM_PCIE_RESCAL_STATUS_DONE)) {
            return OS_EOK;
        }
        BcmPciDelay(BCM2712_REGISTER_POLL_MS);
    }

    ERROR("BcmPciRescal timed out waiting for calibration, status=0x%x", value);
    return OS_EUNKNOWN;
}

// Releases the calibration registers and logs a failure.
static oserr_t
__BcmRescalRelease(
    _In_ struct BcmPciHost*               controller,
    _In_ const struct FdtPciDependencies* dependencies)
{
    oserr_t status;

    status = DmIoRelease(&controller->RescalIo, &controller->RescalAcquired);
    if (status != OS_EOK) {
        ERROR("BcmPciRescal: failed to release calibration registers at 0x%llx (%u)",
            (unsigned long long)dependencies->ResetBase, status);
        return status;
    }
    return OS_EOK;
}

oserr_t
BcmPciRescal(
    _In_ struct BcmPciHost*               controller,
    _In_ const struct FdtPciDependencies* dependencies,
    _In_ int                              reuseCompleted)
{
    DeviceIo_t* reset = &controller->RescalIo;
    oserr_t     status;
    oserr_t     startStatus;
    oserr_t     waitStatus;
    oserr_t     runStatus;
    uint32_t    value;

    TRACE("BcmPciRescal(base=0x%llx, reuse=%i)",
        (unsigned long long)dependencies->ResetBase, reuseCompleted);

    // No reset range means firmware has not provided the optional calibration block.
    if (dependencies->ResetLength == 0) {
        return OS_EOK;
    }

    status = BcmPciMapRegisters(
        reset,
        &controller->RescalAcquired,
        dependencies->ResetBase,
        dependencies->ResetLength
    );
    if (status != OS_EOK) {
        ERROR("BcmPciRescal BcmPciMapRegisters failed: %u", status);
        return status;
    }

    // Pi 5 ports share this calibration block. Reuse its completed result so
    // starting another port does not interrupt a port that is already working.
    value = (uint32_t)DeviceIoRead(reset, BCM_PCIE_RESCAL_STATUS, 4);
    if (reuseCompleted && value != UINT32_MAX && (value & BCM_PCIE_RESCAL_STATUS_DONE)) {
        TRACE("BcmPciRescal reusing completed shared calibration");
        return __BcmRescalRelease(controller, dependencies);
    }

    // The start write may have reached hardware even if it failed. So the
    // code always waits a bounded time and then clears the request, whatever
    // the start returned. Both helpers log their own failure. The result of
    // the run is the timeout when the wait fails, otherwise the start result.
    controller->RescalPendingClear = 1;
    startStatus = __BcmRescalStart(reset);
    waitStatus = __BcmRescalWait(reset);
    runStatus = startStatus;
    if (waitStatus != OS_EOK) {
        runStatus = waitStatus;
    }

    // Clear the request even after a timeout. If clearing fails, the request
    // stays pending and BcmPciDestroy clears it before releasing the registers.
    // Report the run's error first. A failed clear alone is reported as
    // OS_EUNKNOWN.
    value = (uint32_t)DeviceIoRead(reset, BCM_PCIE_RESCAL_START, 4);
    status = DeviceIoWrite(reset, BCM_PCIE_RESCAL_START, value & ~BCM_PCIE_RESCAL_START_BIT, 4);
    if (status != OS_EOK) {
        ERROR("BcmPciRescal failed to clear calibration request: %u", status);
        if (runStatus != OS_EOK) {
            return runStatus;
        }
        return OS_EUNKNOWN;
    }
    controller->RescalPendingClear = 0;

    // Report the run's error first when the release fails too.
    status = __BcmRescalRelease(controller, dependencies);
    if (status != OS_EOK) {
        if (runStatus != OS_EOK) {
            return runStatus;
        }
        return status;
    }
    return runStatus;
}

oserr_t
BcmPciUpdate(
    _In_ PciHost_t* bus,
    _In_ size_t     reg,
    _In_ uint32_t   mask,
    _In_ uint32_t   value)
{
    uint32_t previous = (uint32_t)DeviceIoRead(&bus->IoSpace, reg, 4);
    oserr_t  status;

    // The caller must keep value inside mask so other register bits stay unchanged.
    // This logs the failure itself, with the mask, so callers do not log it again.
    status = DeviceIoWrite(&bus->IoSpace, reg, (previous & ~mask) | value, 4);
    if (status != OS_EOK) {
        ERROR("BcmPciUpdate register 0x%x mask 0x%x value 0x%x failed: %u",
            (unsigned)reg, mask, value, status);
        return status;
    }
    return OS_EOK;
}

oserr_t
BcmPciWrite(
    _In_ PciHost_t* bus,
    _In_ size_t     reg,
    _In_ size_t     value,
    _In_ size_t     width)
{
    oserr_t status;

    status = DeviceIoWrite(&bus->IoSpace, reg, value, width);
    if (status != OS_EOK) {
        ERROR("BcmPciWrite: segment %u register 0x%x value 0x%llx (%u bytes) failed (%u)",
            bus->Identification.Segment, (unsigned)reg, (unsigned long long)value, (unsigned)width, status);
        return status;
    }
    return OS_EOK;
}

int
BcmPciLinkUp(
    _In_ PciHost_t* bus)
{
    uint32_t status = (uint32_t)DeviceIoRead(&bus->IoSpace, BCM_PCIE_LINK_STATUS, 4);

    // Reject an all-ones read even though it includes the link-up status bits.
    return status != UINT32_MAX &&
            (status & (BCM_PCIE_STATUS_LINK_UP | BCM_PCIE_STATUS_ROOT_PORT)) ==
                (BCM_PCIE_STATUS_LINK_UP | BCM_PCIE_STATUS_ROOT_PORT);
}

static oserr_t
__BcmDestroy(
    _InOut_ PciHost_t* bus)
{
    // The PCI core calls this to release the controller context it was given.
    return BcmPciDestroy(bus, bus->OpContext);
}

static int
__BcmConfigOffset(
    _In_  PciHost_t*   bus,
    _In_  unsigned int number,
    _In_  unsigned int slot,
    _In_  unsigned int function,
    _In_  size_t       reg,
    _In_  size_t       width,
    _Out_ size_t*      offset)
{
    struct BcmPciHost* controller = bus->OpContext;
    oserr_t            status;

    // ConfigLock must be held through the following data access because the
    // configuration index is shared by all devices on this controller.
    // Setup must finish before any configuration register can be accessed.
    if (controller->State != BcmPciHostReady) {
        return 0;
    }
    // Firmware assigns which bus numbers this controller can access.
    if (number < (unsigned int)bus->Identification.BusStart ||
        number > (unsigned int)bus->Identification.BusEnd) {
        return 0;
    }
    // Each bus has 32 device slots, and each device has up to eight functions.
    if (slot >= PCI_DEVICES_PER_BUS || function >= PCI_FUNCTIONS_PER_DEVICE) {
        return 0;
    }
    // This controller accepts byte, two-byte, and four-byte reads and writes.
    if (width != 1 && width != 2 && width != 4) {
        return 0;
    }
    // Each function has 4 KiB of PCI configuration registers.
    if (reg >= PCI_EXPRESS_CONFIG_SPACE_SIZE || width > PCI_EXPRESS_CONFIG_SPACE_SIZE - reg) {
        return 0;
    }
    // The requested address must match the size of the access.
    if ((reg & (width - 1)) != 0) {
        return 0;
    }
    
    if (number == (unsigned int)bus->Identification.BusStart) {
        // The root port occupies function 0 of slot 0 on the first bus.
        if (slot != 0 || function != 0) {
            return 0;
        }
        *offset = reg;
        return 1;
    }
    
    // The first downstream bus has only the directly attached device.
    if (number == (unsigned int)bus->Identification.BusStart + 1 && slot != 0) {
        return 0;
    }

    // Downstream configuration accesses require an active PCIe link.
    if (!BcmPciLinkUp(bus)) {
        return 0;
    }
    
    status = BcmPciWrite(
        bus,
        controller->Variant->ConfigIndex,
        (number << BCM_PCIE_CONFIG_INDEX_BUS_SHIFT) | (slot << BCM_PCIE_CONFIG_INDEX_SLOT_SHIFT) |
            (function << BCM_PCIE_CONFIG_INDEX_FUNCTION_SHIFT),
        4
    );
    if (status != OS_EOK) {
        return 0;
    }
    
    // Read back the index to finish the write before accessing the data window.
    (void)DeviceIoRead(&bus->IoSpace, controller->Variant->ConfigIndex, 4);

    if (!BcmPciLinkUp(bus)) {
        return 0;
    }
    
    *offset = controller->Variant->ConfigData + reg;
    return 1;
}

static size_t
__BcmRead(
    _In_ PciHost_t*   bus,
    _In_ unsigned int number,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       width)
{
    struct BcmPciHost* controller = bus->OpContext;
    size_t             offset;
    size_t             value = (size_t)-1;
    int                status;

    // The controller uses shared registers to select a device and read its
    // settings, so keep the selection and read together under one lock.
    status = mtx_lock(&controller->ConfigLock);
    if (status != thrd_success) {
        ERROR("__BcmRead failed to lock configuration: %i", status);
        return value;
    }

    if (__BcmConfigOffset(bus, number, slot, function, reg, width, &offset)) {
        value = DeviceIoRead(&bus->IoSpace, offset, width);
    }

    status = mtx_unlock(&controller->ConfigLock);
    if (status != thrd_success) {
        ERROR("__BcmRead failed to unlock configuration: %i", status);
    }
    return value;
}

static void
__BcmWrite(
    _In_ PciHost_t*   bus,
    _In_ unsigned int number,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       value,
    _In_ size_t       width)
{
    struct BcmPciHost* controller = bus->OpContext;
    size_t             offset;
    int                lockStatus;
    oserr_t            status;

    // Keep selecting the device and writing its settings together so another
    // caller cannot change the selected device midway through the operation.
    lockStatus = mtx_lock(&controller->ConfigLock);
    if (lockStatus != thrd_success) {
        ERROR("__BcmWrite failed to lock configuration: %i", lockStatus);
        return;
    }
    
    if (__BcmConfigOffset(bus, number, slot, function, reg, width, &offset)) {
        status = BcmPciWrite(bus, offset, value, width);
        if (status != OS_EOK) {
            ERROR("__BcmWrite %u:%u.%u register 0x%x failed: %u",
                number, slot, function, (unsigned)reg, status);
        }
    }
    lockStatus = mtx_unlock(&controller->ConfigLock);
    if (lockStatus != thrd_success) {
        ERROR("__BcmWrite failed to unlock configuration: %i", lockStatus);
    }
}

static oserr_t
__BcmInterrupt(
    _In_  PciHost_t*    bus,
    _In_  unsigned int  number,
    _In_  unsigned int  slot,
    _In_  unsigned int  function,
    _In_  unsigned int  pin,
    _Out_ int*          line,
    _Out_ unsigned int* flags)
{
    struct BcmPciHost* controller = bus->OpContext;
    oserr_t            status;

    // The firmware interrupt map routes each device's INTx pin to a CPU interrupt.
    status = FdtResolvePciInterrupt(
        &controller->Firmware,
        number,
        slot,
        function,
        pin,
        line,
        flags
    );
    if (status != OS_EOK) {
        ERROR("__BcmInterrupt: segment %u device %u:%u.%u pin %u resolution failed (%u)",
            controller->Firmware.Segment, number, slot, function, pin, status);
        return status;
    }
    return OS_EOK;
}

static oserr_t
__BcmGetDmaDescription(
    _In_  PciHost_t*                bus,
    _Out_ struct PciDmaDescription* description)
{
    const struct BcmPciHost* controller = bus->OpContext;
    oserr_t                  status;

    // DMA requires a ready host and programmed inbound windows. Teardown takes
    // both away before stopping the hardware.
    if (controller->State != BcmPciHostReady || !controller->InboundConfigured) {
        WARNING("__BcmGetDmaDescription controller is not ready for DMA");
        return OS_EBUSY;
    }

    // Use the firmware ranges saved during setup and include only RAM windows.
    // Keep the firmware lengths even when hardware rounds a window size up.
    status = FdtPciDmaMap(&controller->Firmware, &description->Map);
    if (status != OS_EOK) {
        ERROR("__BcmGetDmaDescription FdtPciDmaMap failed: %u", status);
        return status;
    }
    
    // Address translation does not ensure that CPU caches are visible to devices.
    // Require software cache handling until coherent DMA is supported here.
    description->CachePolicy = DmDmaCacheNonCoherent;
    return OS_EOK;
}

static const struct PciHostOperations g_pciBcmOperations = {
    .GetDmaDescription = __BcmGetDmaDescription,
    .Read = __BcmRead,
    .Write = __BcmWrite,
    .ResolveInterrupt = __BcmInterrupt,
    .Destroy = __BcmDestroy
};

static oserr_t
__BcmValidateOutbound(
    _In_ const struct FdtPciHost* firmware)
{
    const struct FdtPciWindow* window;
    uint32_t                  index;
    uint32_t                  previous;
    uint64_t                  length;
    uint64_t                  previousLength;

    TRACE("__BcmValidateOutbound(segment=%u, windows=%u)",
        firmware->Segment, firmware->WindowCount);

    // The controller can handle at most four address ranges, and it needs at
    // least one bus number after its own number for attached devices.
    if (firmware->WindowCount == 0 || firmware->WindowCount > BCM_PCIE_OUTBOUND_WINDOW_COUNT) {
        WARNING("__BcmValidateOutbound requires one to four outbound windows");
        return OS_ENOTSUPPORTED;
    }
    if (firmware->BusStart >= firmware->BusEnd) {
        WARNING("__BcmValidateOutbound bus range has no downstream bus");
        return OS_ENOTSUPPORTED;
    }
    
    for (index = 0; index < firmware->WindowCount; index++) {
        window = &firmware->Windows[index];
        
        // This driver supports nonempty PCI memory ranges only.
        if (window->Space != FdtPciSpaceMemory32 && window->Space != FdtPciSpaceMemory64) {
            WARNING("__BcmValidateOutbound outbound window is not memory space");
            return OS_ENOTSUPPORTED;
        }
        if (window->Length == 0) {
            WARNING("__BcmValidateOutbound outbound window is empty");
            return OS_ENOTSUPPORTED;
        }
        
        // Hardware maps whole 1 MiB blocks, so both starting addresses must
        // begin at a block boundary.
        if ((window->PhysicalBase | window->BusBase) & (BCM_PCIE_OUTBOUND_BLOCK_SIZE - 1)) {
            WARNING("__BcmValidateOutbound outbound addresses must be MiB-aligned");
            return OS_ENOTSUPPORTED;
        }
        
        // The controller cannot reach machine addresses above its 40-bit limit.
        if (window->PhysicalBase >= BCM_PCIE_OUTBOUND_CPU_LIMIT) {
            WARNING("__BcmValidateOutbound outbound CPU base exceeds 40 bits");
            return OS_ENOTSUPPORTED;
        }
        if (window->Length > BCM_PCIE_OUTBOUND_CPU_LIMIT - window->PhysicalBase) {
            WARNING("__BcmValidateOutbound outbound CPU extent exceeds 40 bits");
            return OS_ENOTSUPPORTED;
        }
        
        // Make sure the last device-visible address does not wrap around.
        if (window->Length - 1 > UINT64_MAX - window->BusBase) {
            WARNING("__BcmValidateOutbound outbound PCI extent wraps");
            return OS_ENOTSUPPORTED;
        }
        
        // Hardware maps whole 1 MiB blocks, but firmware may reserve bytes at
        // the end (Pi 5 uses a length of 0xfffffffc). Round up only when checking
        // for overlap and address limits. Callers may use only the bytes in
        // the original firmware description.
        length = (window->Length + BCM_PCIE_OUTBOUND_BLOCK_SIZE - 1) & ~(BCM_PCIE_OUTBOUND_BLOCK_SIZE - 1);
        if (length - 1 > UINT64_MAX - window->BusBase) {
            WARNING("__BcmValidateOutbound rounded outbound PCI extent wraps");
            return OS_ENOTSUPPORTED;
        }

        // The root bridge has high-address registers only for prefetchable memory
        // (memory that may be read ahead). Other ranges need 32-bit PCI addresses.
        if (!(window->Attributes & FDT_PCI_PREFETCHABLE) &&
            (window->BusBase >= (1ULL << 32) || length > (1ULL << 32) - window->BusBase)) {
            WARNING("__BcmValidateOutbound non-prefetchable window exceeds 32-bit PCI addressing");
            return OS_ENOTSUPPORTED;
        }
        
        for (previous = 0; previous < index; previous++) {
            previousLength = (firmware->Windows[previous].Length + BCM_PCIE_OUTBOUND_BLOCK_SIZE - 1) &
                    ~(BCM_PCIE_OUTBOUND_BLOCK_SIZE - 1);
            // Rounded ranges must be separate in both CPU and PCI address space.
            if (window->PhysicalBase <= firmware->Windows[previous].PhysicalBase + previousLength - 1 &&
                firmware->Windows[previous].PhysicalBase <= window->PhysicalBase + length - 1) {
                WARNING("__BcmValidateOutbound rounded outbound CPU windows overlap");
                return OS_ENOTSUPPORTED;
            }
            
            if (window->BusBase <= firmware->Windows[previous].BusBase + previousLength - 1 &&
                firmware->Windows[previous].BusBase <= window->BusBase + length - 1) {
                WARNING("__BcmValidateOutbound rounded outbound PCI windows overlap");
                return OS_ENOTSUPPORTED;
            }
        }
    }

    return OS_EOK;
}

static oserr_t
__BcmBridgeWindow(
    _In_ PciHost_t*               bus,
    _In_ const struct FdtPciHost* firmware)
{
    uint64_t     base[2] = { UINT64_MAX, UINT64_MAX };
    uint64_t     limit[2] = { 0, 0 };
    uint64_t     end;
    uint32_t     index;
    unsigned int kind;
    uint32_t     memory = PCI_BRIDGE_MEMORY_WINDOW_OFF;
    uint32_t     prefetch = PCI_BRIDGE_MEMORY_WINDOW_OFF;
    uint32_t     command;
    uint32_t     observed;
    oserr_t      status;

    TRACE("__BcmBridgeWindow(segment=%u)", firmware->Segment);

    // Outbound ranges must pass __BcmValidateOutbound before reaching this point.
    // The root bridge has one range for non-prefetchable memory and one for
    // prefetchable memory. Cover all firmware ranges of each kind.
    for (index = 0; index < firmware->WindowCount; index++) {
        kind = (firmware->Windows[index].Attributes & FDT_PCI_PREFETCHABLE) != 0;
        if (firmware->Windows[index].BusBase < base[kind]) {
            base[kind] = firmware->Windows[index].BusBase;
        }
        
        end = firmware->Windows[index].BusBase + firmware->Windows[index].Length - 1;
        if (end > limit[kind]) {
            limit[kind] = end;
        }
    }

    if (base[0] != UINT64_MAX) {
        memory = ((uint32_t)(base[0] >> PCI_BRIDGE_MEMORY_ADDRESS_SHIFT) & PCI_BRIDGE_MEMORY_BASE_MASK) |
                ((uint32_t)limit[0] & PCI_BRIDGE_MEMORY_LIMIT_MASK);
    }

    if (base[1] != UINT64_MAX) {
        // Mark this range as 64-bit and prefetchable so the bridge uses its
        // separate high-address registers for the full device address.
        prefetch = ((uint32_t)(base[1] >> PCI_BRIDGE_MEMORY_ADDRESS_SHIFT) & PCI_BRIDGE_MEMORY_BASE_MASK) |
                ((uint32_t)limit[1] & PCI_BRIDGE_MEMORY_LIMIT_MASK) | PCI_BRIDGE_PREFETCH_TYPE_64BIT;
    }

    // Set the bridge ranges before enabling memory forwarding to PCI devices.
    status = BcmPciWrite(bus, PCI_BRIDGE_MEMORY_BASE_OFFSET, memory, 4);
    if (status != OS_EOK) {
        return status;
    }
    
    status = BcmPciWrite(bus, PCI_BRIDGE_PREFETCH_BASE_OFFSET, prefetch, 4);
    if (status != OS_EOK) {
        return status;
    }

    status = BcmPciWrite(
        bus,
        PCI_BRIDGE_PREFETCH_BASE_UPPER_OFFSET,
        base[1] == UINT64_MAX ? 0 : base[1] >> 32,
        4
    );
    if (status != OS_EOK) {
        return status;
    }

    status = BcmPciWrite(bus, PCI_BRIDGE_PREFETCH_LIMIT_UPPER_OFFSET, limit[1] >> 32, 4);
    if (status != OS_EOK) {
        return status;
    }

    status = BcmPciWrite(bus, PCI_BRIDGE_IO_BASE_OFFSET, PCI_BRIDGE_IO_WINDOW_OFF, 2);
    if (status != OS_EOK) {
        return status;
    }

    command = (uint32_t)DeviceIoRead(&bus->IoSpace, PCI_COMMAND_OFFSET, 2);
    if (command == UINT16_MAX) {
        ERROR("__BcmBridgeWindow: segment %u command register is inaccessible", firmware->Segment);
        return OS_EUNKNOWN;
    }

    command = (command & ~PCI_COMMAND_PORTIO) | PCI_COMMAND_MMIO | PCI_COMMAND_BUSMASTER;
    status = BcmPciWrite(bus, PCI_COMMAND_OFFSET, command, 2);
    if (status != OS_EOK) {
        return status;
    }

    observed = (uint32_t)DeviceIoRead(&bus->IoSpace, PCI_COMMAND_OFFSET, 2);
    if (observed == UINT16_MAX ||
        (observed & (PCI_COMMAND_PORTIO | PCI_COMMAND_MMIO | PCI_COMMAND_BUSMASTER)) !=
            (PCI_COMMAND_MMIO | PCI_COMMAND_BUSMASTER)) {
        ERROR("__BcmBridgeWindow: segment %u forwarding enable failed: requested=0x%04x observed=0x%04x",
            firmware->Segment, command, observed);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Clears active link power-saving selections (ASPM) in the root port's link
// control word after device reset has finished. Device drivers do not yet
// coordinate link power saving with the host.
static oserr_t
__BcmDisableActiveAspm(
    _In_ PciHost_t*               bus,
    _In_ const struct FdtPciHost* firmware)
{
    uint16_t linkControl;
    oserr_t  status;

    linkControl = (uint16_t)DeviceIoRead(
        &bus->IoSpace,
        BCM_PCIE_LINK_CONTROL,
        sizeof(uint16_t)
    );
    if (linkControl == UINT16_MAX) {
        ERROR("__BcmDisableActiveAspm: segment %u link control register is inaccessible",
            firmware->Segment);
        return OS_EUNKNOWN;
    }

    status = BcmPciWrite(
        bus,
        BCM_PCIE_LINK_CONTROL,
        linkControl & ~BCM_PCIE_LINK_CONTROL_ASPM_MASK,
        sizeof(uint16_t)
    );
    if (status != OS_EOK) {
        return status;
    }
    return OS_EOK;
}

// Enables Configuration Request Retry Status (CRS) visibility when the root
// port supports it. Device reset clears root control, so this runs after
// reset release and link-up.
static oserr_t
__BcmEnableCrsVisibility(
    _In_ PciHost_t*               bus,
    _In_ const struct FdtPciHost* firmware)
{
    uint16_t capabilities;
    uint16_t rootControl;
    oserr_t  status;

    capabilities = (uint16_t)DeviceIoRead(
        &bus->IoSpace,
        BCM_PCIE_ROOT_CAPABILITIES,
        sizeof(uint16_t)
    );
    if (capabilities == UINT16_MAX || !(capabilities & BCM_PCIE_ROOT_CAP_CRS_VISIBLE)) {
        return OS_EOK;
    }

    rootControl = (uint16_t)DeviceIoRead(
        &bus->IoSpace,
        BCM_PCIE_ROOT_CONTROL,
        sizeof(uint16_t)
    );
    if (rootControl == UINT16_MAX) {
        ERROR("__BcmEnableCrsVisibility: segment %u root control register is inaccessible",
            firmware->Segment);
        return OS_EUNKNOWN;
    }

    status = BcmPciWrite(
        bus,
        BCM_PCIE_ROOT_CONTROL,
        rootControl | BCM_PCIE_ROOT_CONTROL_CRS_VISIBLE,
        sizeof(uint16_t)
    );
    if (status != OS_EOK) {
        return status;
    }
    return OS_EOK;
}

// Programs the root port's primary, secondary and subordinate bus numbers and
// checks that hardware kept them. On BCM2712, holding the device in reset also
// resets this Type-1 header register, so it must be set after link-up before
// the PCI scanner reads the secondary bus number.
static oserr_t
__BcmSetBusNumbers(
    _In_ PciHost_t*               bus,
    _In_ const struct FdtPciHost* firmware)
{
    uint32_t buses;
    uint32_t observed;
    oserr_t  status;

    buses = firmware->BusStart |
            ((uint32_t)(firmware->BusStart + 1) << BCM_PCIE_SECONDARY_BUS_SHIFT) |
            ((uint32_t)firmware->BusEnd << BCM_PCIE_SUBORDINATE_BUS_SHIFT);

    status = BcmPciUpdate(
        bus,
        BCM_PCIE_BUS_NUMBERS,
        BCM_PCIE_BUS_NUMBERS_MASK,
        buses
    );
    if (status != OS_EOK) {
        return status;
    }

    observed = (uint32_t)DeviceIoRead(
        &bus->IoSpace,
        BCM_PCIE_BUS_NUMBERS,
        sizeof(uint32_t)
    );
    if (observed == BCM_PCIE_READ_FAILED ||
        (observed & BCM_PCIE_BUS_NUMBERS_MASK) != buses) {
        ERROR("__BcmSetBusNumbers: segment %u bus number setup failed: requested=0x%06x observed=0x%08x",
            firmware->Segment, buses, observed);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Configures root-port registers that device reset clears or that must wait
// until link training finishes:
// 1. Apply the chip's post-link clock-request settings (Variant->ConfigureLink).
// 2. Clear active ASPM modes (__BcmDisableActiveAspm).
// 3. Enable CRS software visibility (__BcmEnableCrsVisibility).
// 4. Program and verify primary/secondary/subordinate bus numbers (__BcmSetBusNumbers).
// 5. Program bridge windows and enable memory/bus-master forwarding (__BcmBridgeWindow).
static oserr_t
__BcmConfigureRootPort(
    _In_ PciHost_t*               bus,
    _In_ struct BcmPciHost*       controller,
    _In_ const struct FdtPciHost* firmware)
{
    oserr_t status;

    status = controller->Variant->ConfigureLink(bus, firmware);
    if (status != OS_EOK) {
        ERROR("__BcmConfigureRootPort Variant->ConfigureLink failed: %u", status);
        return status;
    }

    status = __BcmDisableActiveAspm(bus, firmware);
    if (status != OS_EOK) {
        ERROR("__BcmConfigureRootPort __BcmDisableActiveAspm failed: %u", status);
        return status;
    }

    status = __BcmEnableCrsVisibility(bus, firmware);
    if (status != OS_EOK) {
        ERROR("__BcmConfigureRootPort __BcmEnableCrsVisibility failed: %u", status);
        return status;
    }

    status = __BcmSetBusNumbers(bus, firmware);
    if (status != OS_EOK) {
        ERROR("__BcmConfigureRootPort __BcmSetBusNumbers failed: %u", status);
        return status;
    }

    status = __BcmBridgeWindow(bus, firmware);
    if (status != OS_EOK) {
        ERROR("__BcmConfigureRootPort __BcmBridgeWindow failed: %u", status);
        return status;
    }
    return OS_EOK;
}

// Turns off all four outbound windows. Stops at the first failed write.
static oserr_t
__BcmClearOutbound(
    _In_ PciHost_t* bus)
{
    oserr_t status;

    // Clear all four hardware ranges first so settings left by earlier firmware
    // cannot conflict with the ranges this driver is about to install.
    for (uint32_t index = 0; index < BCM_PCIE_OUTBOUND_WINDOW_COUNT; index++) {
        status = BcmPciWrite(
            bus,
            BCM_PCIE_OUTBOUND_BASE_LIMIT + index * BCM_PCIE_OUTBOUND_BASE_LIMIT_STRIDE,
            BCM_PCIE_OUTBOUND_WINDOW_OFF,
            4
        );
        if (status != OS_EOK) {
            return status;
        }

        status = BcmPciWrite(
            bus,
            BCM_PCIE_OUTBOUND_BASE_HIGH + index * BCM_PCIE_OUTBOUND_STRIDE,
            0,
            4
        );
        if (status != OS_EOK) {
            return status;
        }

        status = BcmPciWrite(
            bus,
            BCM_PCIE_OUTBOUND_BASE_HIGH + index * BCM_PCIE_OUTBOUND_STRIDE + BCM_PCIE_REGISTER_HIGH_OFFSET,
            0,
            4
        );
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

// Installs one outbound window in hardware slot index. The base and limit
// register is written last, which turns the window on. Stops at the first
// failed write.
static oserr_t
__BcmInstallOutbound(
    _In_ PciHost_t*                 bus,
    _In_ const struct FdtPciWindow* window,
    _In_ uint32_t                   index)
{
    uint64_t base = window->PhysicalBase >> BCM_PCIE_OUTBOUND_BLOCK_SHIFT;
    uint64_t limit = (window->PhysicalBase + window->Length - 1) >> BCM_PCIE_OUTBOUND_BLOCK_SHIFT;
    oserr_t  status;

    status = BcmPciWrite(
        bus,
        BCM_PCIE_OUTBOUND_PCI + index * BCM_PCIE_OUTBOUND_STRIDE,
        (uint32_t)window->BusBase,
        4
    );
    if (status != OS_EOK) {
        return status;
    }

    status = BcmPciWrite(
        bus,
        BCM_PCIE_OUTBOUND_PCI + index * BCM_PCIE_OUTBOUND_STRIDE + BCM_PCIE_REGISTER_HIGH_OFFSET,
        (uint32_t)(window->BusBase >> 32),
        4
    );
    if (status != OS_EOK) {
        return status;
    }

    status = BcmPciWrite(
        bus,
        BCM_PCIE_OUTBOUND_BASE_HIGH + index * BCM_PCIE_OUTBOUND_STRIDE,
        (uint32_t)(base >> BCM_PCIE_OUTBOUND_BLOCK_HIGH_SHIFT),
        4
    );
    if (status != OS_EOK) {
        return status;
    }

    status = BcmPciWrite(
        bus,
        BCM_PCIE_OUTBOUND_BASE_HIGH + index * BCM_PCIE_OUTBOUND_STRIDE + BCM_PCIE_REGISTER_HIGH_OFFSET,
        (uint32_t)(limit >> BCM_PCIE_OUTBOUND_BLOCK_HIGH_SHIFT),
        4
    );
    if (status != OS_EOK) {
        return status;
    }

    status = BcmPciWrite(
        bus,
        BCM_PCIE_OUTBOUND_BASE_LIMIT + index * BCM_PCIE_OUTBOUND_BASE_LIMIT_STRIDE,
        ((uint32_t)base & BCM_PCIE_OUTBOUND_BLOCK_LOW_MASK) << BCM_PCIE_OUTBOUND_BASE_SHIFT |
            ((uint32_t)limit & BCM_PCIE_OUTBOUND_BLOCK_LOW_MASK) << BCM_PCIE_OUTBOUND_LIMIT_SHIFT,
        4
    );
    if (status != OS_EOK) {
        return status;
    }
    return OS_EOK;
}

// Steps:
// 1. Turn off all four outbound windows (__BcmClearOutbound).
// 2. Install each firmware window (__BcmInstallOutbound).
// Clearing first means settings left by earlier firmware cannot overlap the
// new windows.
static oserr_t
__BcmWindows(
    _In_ PciHost_t*               bus,
    _In_ const struct FdtPciHost* firmware)
{
    oserr_t status;

    TRACE("__BcmWindows(segment=%u, windows=%u)", firmware->Segment, firmware->WindowCount);

    status = __BcmClearOutbound(bus);
    if (status != OS_EOK) {
        return status;
    }

    // Outbound ranges must pass __BcmValidateOutbound before programming them.
    // Each range translates CPU physical addresses to PCI bus addresses when
    // the CPU reads or writes device memory.
    for (uint32_t index = 0; index < firmware->WindowCount; index++) {
        status = __BcmInstallOutbound(bus, &firmware->Windows[index], index);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

const struct BcmPciVariant*
BcmPciGetVariant(
    _In_ enum FdtPciHostType type)
{
    // Select the register layout that matches the host type reported by firmware.
    switch (type) {
        case FdtPciHostBcm2711:
            return &g_bcm2711PciVariant;
        case FdtPciHostBcm2712:
            return &g_bcm2712PciVariant;
        default:
            return NULL;
    }
}

// Checks the arguments, the host state, the register mapping and the
// firmware ranges. Stores the variant and the Pi 4 DMA size order. Changes
// nothing in the host or the hardware.
static oserr_t
__BcmCheckInitialize(
    _In_  PciHost_t*                   bus,
    _In_  struct BcmPciHost*           controller,
    _In_  const struct FdtPciHost*     firmware,
    _Out_ const struct BcmPciVariant** variant,
    _Out_ unsigned int*                dmaOrder)
{
    oserr_t status;

    // Check inputs and firmware ranges before changing the bus, so a bad
    // description cannot leave the controller partly configured.
    if (bus == NULL || controller == NULL || firmware == NULL) {
        ERROR("__BcmCheckInitialize missing host, controller or firmware");
        return OS_EINVALPARAMS;
    }

    *variant = BcmPciGetVariant(firmware->Type);
    if (*variant == NULL) {
        WARNING("__BcmCheckInitialize unsupported controller type %u", firmware->Type);
        return OS_ENOTSUPPORTED;
    }
    
    if (bus->OpContext != NULL || bus->Operations != NULL) {
        WARNING("__BcmCheckInitialize host is already initialized");
        return OS_EINVALPARAMS;
    }

    if (bus->IoSpace.Type != DeviceIoMemoryBased ||
        bus->IoSpace.Access.Memory.Length < (*variant)->RegisterLength) {
        ERROR("__BcmCheckInitialize missing or truncated register mapping");
        return OS_EINVALPARAMS;
    }

    status = (*variant)->Validate(firmware, dmaOrder);
    if (status != OS_EOK) {
        ERROR("__BcmCheckInitialize variant->Validate failed: %u", status);
        return status;
    }

    status = __BcmValidateOutbound(firmware);
    if (status != OS_EOK) {
        ERROR("__BcmCheckInitialize __BcmValidateOutbound failed: %u", status);
        return status;
    }
    return OS_EOK;
}

// Waits for the link, then sets up the bridge windows and marks the host
// ready. Returns OS_ENOTCONNECTED when the link stays down, which is what an
// empty slot looks like, or the error of the bridge windows. Leaves the
// teardown to the caller.
static oserr_t
__BcmStartLink(
    _In_ PciHost_t*               bus,
    _In_ struct BcmPciHost*       controller,
    _In_ const struct FdtPciHost* firmware)
{
    unsigned int attempt;
    oserr_t      status;

    // Keep configuration accesses disabled until the PCIe link is up. Allow
    // twenty 5 ms waits for the link to start before failing setup.
    for (attempt = 0; attempt <= BCM_PCIE_LINK_POLL_ATTEMPTS; attempt++) {
        if (BcmPciLinkUp(bus)) {
            // Device reset clears non-sticky Type-1 configuration registers on
            // the root port (command, bus numbers, bridge windows, link control,
            // and root control), and Pi 5 clock-request settings must wait for
            // link training to complete. Configure and verify them now before
            // allowing configuration access.
            status = __BcmConfigureRootPort(bus, controller, firmware);
            if (status != OS_EOK) {
                return status;
            }

            controller->State = BcmPciHostReady;
            bus->Operations = &g_pciBcmOperations;
            bus->Firmware = &controller->Firmware;

            TRACE("__BcmStartLink segment %u link ready after %u polls",
                firmware->Segment, attempt + 1);
            return OS_EOK;
        }
        if (attempt == BCM_PCIE_LINK_POLL_ATTEMPTS) {
            break;
        }
        BcmPciDelay(BCM_PCIE_LINK_POLL_MS);
    }

    // No device answered. The caller decides how to report it, as an empty
    // slot is not an error.
    TRACE("__BcmStartLink segment %u link did not come up after %u polls",
        firmware->Segment, BCM_PCIE_LINK_POLL_ATTEMPTS + 1);
    return OS_ENOTCONNECTED;
}

// Steps:
// 1. Check inputs and firmware ranges (__BcmCheckInitialize).
// 2. Install the controller context in the host.
// 3. Prepare the host, install outbound and inbound windows, and start the link.
// 4. Wait for the link and finish setup (__BcmStartLink).
// All checks run before anything changes, so a bad description cannot leave
// the controller partly configured. A failure after step 2 tears the host
// down again.
oserr_t
BcmPciInitialize(
    _InOut_ PciHost_t*               bus,
    _Out_   struct BcmPciHost*       controller,
    _In_    const struct FdtPciHost* firmware)
{
    unsigned int                dmaOrder;
    oserr_t                     status;
    const struct BcmPciVariant* variant;
    int                         lockStatus;

    TRACE("BcmPciInitialize(bus=%p, firmware=%p)", bus, firmware);

    status = __BcmCheckInitialize(bus, controller, firmware, &variant, &dmaOrder);
    if (status != OS_EOK) {
        return status;
    }
    
    memset(controller, 0, sizeof(*controller));
    controller->Firmware = *firmware;
    controller->Variant = variant;
    lockStatus = mtx_init(&controller->ConfigLock, mtx_plain);
    if (lockStatus != thrd_success) {
        ERROR("BcmPciInitialize failed to initialize configuration lock: %i", lockStatus);
        return OS_EOOM;
    }

    bus->OpContext = controller;
    bus->Operations = &g_pciBcmOperations;
    bus->IoResourcePolicy = PciIoResourceMemory;
    bus->IsExtended = 1;
    bus->Identification.BusStart = firmware->BusStart;
    bus->Identification.BusEnd = firmware->BusEnd;
    bus->Identification.Segment = firmware->Segment;

    // Prepare the host before installing its address ranges and memory access.
    status = variant->Prepare(bus, firmware);
    if (status != OS_EOK) {
        ERROR("BcmPciInitialize variant->Prepare failed: %u", status);
        goto failure;
    }

    status = __BcmWindows(bus, firmware);
    if (status != OS_EOK) {
        ERROR("BcmPciInitialize __BcmWindows failed: %u", status);
        goto failure;
    }

    status = variant->ProgramInbound(bus, firmware, dmaOrder);
    if (status != OS_EOK) {
        ERROR("BcmPciInitialize variant->ProgramInbound failed: %u", status);
        goto failure;
    }
    controller->InboundConfigured = 1;

    status = variant->Start(bus, firmware);
    if (status != OS_EOK) {
        ERROR("BcmPciInitialize variant->Start failed: %u", status);
        goto failure;
    }

    status = __BcmStartLink(bus, controller, firmware);
    if (status == OS_EOK) {
        return OS_EOK;
    }

failure:
    // If teardown fails, the context stays installed so the caller can retry it.
    BcmPciDestroy(bus, controller);
    return status;
}

oserr_t
BcmPciDestroy(
    _InOut_ PciHost_t*         bus,
    _InOut_ struct BcmPciHost* controller)
{
    int      lockStatus;
    oserr_t  status;
    oserr_t  result = OS_EOK;
    uint32_t value;

    TRACE("BcmPciDestroy(bus=%p, controller=%p)", bus, controller);

    // Ignore incomplete or stale requests so they cannot stop another host.
    if (bus == NULL || controller == NULL) {
        return OS_EOK;
    }
    if (bus->OpContext != controller) {
        return OS_EOK;
    }

    // Stop configuration accesses while leaving the ready state and stopping
    // the hardware.
    lockStatus = mtx_lock(&controller->ConfigLock);
    if (lockStatus != thrd_success) {
        ERROR("BcmPciDestroy: segment %u failed to lock configuration (%u)",
            controller->Firmware.Segment, (unsigned int)lockStatus);
        return OS_EUNKNOWN;
    }
    if (controller->State != BcmPciHostStopped) {
        controller->State = BcmPciHostStopping;
    }
    controller->InboundConfigured = 0;

    // A failed calibration request must be cleared before releasing its registers.
    if (controller->RescalPendingClear) {
        value = (uint32_t)DeviceIoRead(&controller->RescalIo, BCM_PCIE_RESCAL_START, 4);
        status = DeviceIoWrite(&controller->RescalIo, BCM_PCIE_RESCAL_START, value & ~BCM_PCIE_RESCAL_START_BIT, 4);
        if (status != OS_EOK) {
            ERROR("BcmPciDestroy: segment %u failed to clear calibration register 0x0 (%u)",
                controller->Firmware.Segment, status);
            result = status;
        } else {
            controller->RescalPendingClear = 0;
        }
    }
    if (!controller->RescalPendingClear) {
        status = DmIoRelease(&controller->RescalIo, &controller->RescalAcquired);
        if (status != OS_EOK) {
            ERROR("BcmPciDestroy: segment %u failed to release calibration registers (%u)",
                controller->Firmware.Segment, status);
        }
        result = status;
    }

    // Always stop partial controller setup, even if calibration cleanup failed.
    if (controller->State != BcmPciHostStopped) {
        status = controller->Variant->Stop(bus);
        if (status != OS_EOK) {
            ERROR("BcmPciDestroy: segment %u controller type %u failed to stop (%u)",
                controller->Firmware.Segment, controller->Firmware.Type, status);
            if (result == OS_EOK) {
                result = status;
            }
        } else {
            controller->State = BcmPciHostStopped;
        }
    }

    // Keep the context and mutex installed after failure so teardown can be retried.
    if (result == OS_EOK) {
        bus->Operations = NULL;
        bus->OpContext = NULL;
        bus->Firmware = NULL;
    }
    
    lockStatus = mtx_unlock(&controller->ConfigLock);
    if (lockStatus != thrd_success) {
        ERROR("BcmPciDestroy failed to unlock configuration: %i", lockStatus);
    }
    if (result == OS_EOK) {
        mtx_destroy(&controller->ConfigLock);
    }
    return result;
}
