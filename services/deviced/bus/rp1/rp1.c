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
 * Finds RP1 as a PCI device and reads firmware descriptions of the hardware inside it.
 * 
 */

//#define __TRACE

#include <bus/rp1/rp1.h>
#include <bus/rp1/bus.h>
#include <bus/rp1/child.h>
#include <bus/rp1/dma.h>
#include <bus/rp1/registers.h>
#include <bus/rp1/runtime.h>
#include <bus/rp1/waiting.h>
#include <bus/pci/device.h>
#include <bus/pci/dma.h>
#include <bus/pci/function-handlers.h>
#include <bus/pci/host.h>
#include <os/syslog.h>
#include <dependency/controller/controller.h>
#include <dependency/owners.h>
#include <stdlib.h>
#include <string.h>

struct __Rp1Enumeration {
    struct Rp1Bus*    Bus;
    struct Rp1Child** Tail;
    oserr_t           Status;
};

static void
__Rp1AddChild(
    _In_    const struct FdtRp1Device* firmware,
    _InOut_ void*                      context)
{
    struct __Rp1Enumeration* enumeration = context;
    struct Rp1Child*         child;

    // This callback cannot return an error. Save any memory allocation failure
    // so Rp1BusCreate can report it after reading the firmware descriptions.
    if (enumeration->Status != OS_EOK) {
        return;
    }
    
    child = calloc(1, sizeof(struct Rp1Child));
    if (child == NULL) {
        ERROR("__Rp1AddChild: allocation failed for node %u", firmware->NodeOffset);
        enumeration->Status = OS_EOOM;
        return;
    }
    
    // Copy the description, including its pointers into firmware data. The
    // PCI host keeps that data mapped for as long as this device list exists.
    child->Firmware = *firmware;
    child->Bus = enumeration->Bus;
    
    // Tail points to where the next child belongs. Appending there keeps
    // firmware order without searching for the end of the list each time.
    *enumeration->Tail = child;
    enumeration->Tail = &child->Next;
    enumeration->Bus->ChildCount++;
}

static oserr_t
__Rp1CollectRanges(
    _In_  const struct PciBar* bars,
    _Out_ struct FdtRp1Range*  ranges,
    _Out_ uint32_t*            countOut)
{
    uint32_t count = 0;

    for (unsigned int bar = 0; bar < PCI_BAR_COUNT; bar++) {
        if (bars[bar].Size && bars[bar].Size - 1 > UINT64_MAX - bars[bar].CpuAddress) {
            ERROR("__Rp1CollectRanges: BAR%u extent overflows", bar);
            return OS_EINVALPARAMS;
        }
        
        if (bars[bar].State != PciBarAssigned || !bars[bar].Size) {
            continue;
        }
        
        if (bars[bar].Space != PciAddressMemory32 && bars[bar].Space != PciAddressMemory64) {
            continue;
        }
        
        ranges[count].Base = bars[bar].CpuAddress;
        ranges[count].Length = bars[bar].Size;
        count++;
    }

    *countOut = count;
    return OS_EOK;
}

// Gives every child its dependency record. The clocks, pin states and GPIO
// lines that the children name get their owners later,
// when the rp1 driver enables the clock block and the GPIO block as
// controllers. Changes no hardware.
static oserr_t
__Rp1CollectDependencies(
    _InOut_ struct Rp1Bus* bus)
{
    struct Rp1Child* child;
    oserr_t          status;

    for (child = bus->Children; child != NULL; child = child->Next) {
        status = Rp1ChildDependenciesCollect(child);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
Rp1BusCreate(
    _In_  const struct FdtPciHost* host,
    _In_  const struct PciBar*     bars,
    _Out_ struct Rp1Bus**          busOut)
{
    struct __Rp1Enumeration enumeration = { 0 };
    struct FdtRp1Range      ranges[PCI_BAR_COUNT];
    uint32_t                rangeCount;
    struct Rp1Bus*          bus;
    oserr_t                 status;
    oserr_t                 cleanupStatus;

    TRACE("Rp1BusCreate(host=%p)", host);
    if (host == NULL || bars == NULL || busOut == NULL) {
        ERROR("Rp1BusCreate: missing host, BARs or output");
        return OS_EINVALPARAMS;
    }
    
    // Once the arguments are valid, leave the output empty until setup succeeds.
    *busOut = NULL;
    
    // RP1's peripheral-control registers (APBS) are inside the PCI memory range
    // described by BAR1. Check that this range is assigned and large enough
    // before reading the descriptions of RP1's internal devices.
    if (bars[RP1_PCIE_APBS_BAR].State != PciBarAssigned ||
        (bars[RP1_PCIE_APBS_BAR].Space != PciAddressMemory32 &&
         bars[RP1_PCIE_APBS_BAR].Space != PciAddressMemory64) ||
        bars[RP1_PCIE_APBS_BAR].Size < RP1_PCIE_APBS_OFFSET + RP1_PCIE_APBS_LENGTH) {
        ERROR("Rp1BusCreate: BAR1 does not contain assigned APBS memory");
        return OS_EINVALPARAMS;
    }
    
    status = __Rp1CollectRanges(bars, ranges, &rangeCount);
    if (status != OS_EOK) {
        return status;
    }

    bus = calloc(1, sizeof(struct Rp1Bus));
    if (bus == NULL) {
        ERROR("Rp1BusCreate: bus allocation failed");
        return OS_EOOM;
    }
    bus->Host = host;
    usched_mtx_init(&bus->Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&bus->Idle);
    atomic_init(&bus->HostBusReferences, 0);

    // Keep the complete PCI address list. Each child's register addresses must
    // fit within memory assigned to this RP1 device.
    memcpy(bus->Bars, bars, sizeof(bus->Bars));
    enumeration.Bus = bus;
    enumeration.Tail = &bus->Children;
    enumeration.Status = OS_EOK;
    
    status = FdtEnumerateRp1Children(
        host,
        ranges,
        rangeCount,
        __Rp1AddChild,
        &enumeration
    );
    if (status != OS_EOK) {
        WARNING("Rp1BusCreate: firmware enumeration failed (%u)", status);
        goto error;
    }

    status = enumeration.Status;
    if (status != OS_EOK) {
        ERROR("Rp1BusCreate: child inventory construction failed (%u)", status);
        goto error;
    }

    status = __Rp1CollectDependencies(bus);
    if (status != OS_EOK) {
        goto error;
    }
    
    DmWaitingRegisterBus(&bus->WaitingListener, Rp1WaitingReleaseCallback, bus);

    *busOut = bus;
    TRACE("Rp1BusCreate: created %u children", bus->ChildCount);
    return OS_EOK;

error:
    // Destroy the partial inventory before returning an error.
    cleanupStatus = Rp1BusDestroy(bus);
    if (cleanupStatus != OS_EOK) {
        ERROR("Rp1BusCreate: partial inventory cleanup failed (%u)", cleanupStatus);
    }
    return status;
}

// Ends the controller of every child that works as one, the clock block and
// the GPIO block, so no request goes to their driver any more. A record whose
// clocks, pin states or GPIO lines are still held stays on its child, ended,
// until the users have left. The registry has normally ended them already,
// when it released the children (child.c).
static void
__Rp1EndControllers(
    _InOut_ struct Rp1Bus* bus)
{
    struct Rp1Child* child;

    usched_mtx_lock(&bus->Lock);
    DmDependencyLock();
    for (child = bus->Children; child != NULL; child = child->Next) {
        DmControllerEnd(&child->Consumer);
    }
    DmDependencyUnlock();
    usched_mtx_unlock(&bus->Lock);
}

// Frees the ended controller records that have no users left, and refuses
// while a child still has one. A record points into its child, so the
// children must stay until every record is gone. The users that remain are
// devices of another bus, as the children of this bus have released theirs.
static oserr_t
__Rp1CheckControllersFreed(
    _InOut_ struct Rp1Bus* bus)
{
    struct Rp1Child* child;
    oserr_t          status = OS_EOK;

    usched_mtx_lock(&bus->Lock);
    DmDependencyLock();
    DmControllerCollect();
    for (child = bus->Children; child != NULL; child = child->Next) {
        if (child->Consumer.Controller != NULL) {
            WARNING("__Rp1CheckControllersFreed: child node %u keeps its controller, other devices still use it (%u)",
                    child->Firmware.NodeOffset, OS_EBUSY);
            status = OS_EBUSY;
            break;
        }
    }
    DmDependencyUnlock();
    usched_mtx_unlock(&bus->Lock);
    return status;
}

oserr_t
Rp1BusDestroy(
    _In_ struct Rp1Bus* bus)
{
    struct Rp1Child* child;
    oserr_t          status;

    TRACE("Rp1BusDestroy(bus=%p)", bus);
    if (bus == NULL) {
        return OS_EOK;
    }

    // Child resource users may outlive their registry IDs. Their contexts and
    // firmware pointers must remain valid until they release their parent references.
    if (atomic_load(&bus->HostBusReferences) != 0) {
        WARNING("Rp1BusDestroy: child resource references still hold bus %p", bus);
        return OS_EBUSY;
    }

    for (child = bus->Children; child != NULL; child = child->Next) {
        // The registration group still needs this stored ID to remove the
        // device-manager entry. Keep the list until every entry has been removed.
        if (child->DeviceId != UUID_INVALID) {
            WARNING("Rp1BusDestroy: child node %u is still published", child->Firmware.NodeOffset);
            return OS_EBUSY;
        }
    }
    
    usched_mtx_lock(&bus->Lock);
    status = Rp1RuntimeStop(bus);
    usched_mtx_unlock(&bus->Lock);
    if (status != OS_EOK) {
        ERROR("Rp1BusDestroy: Rp1RuntimeStop bus %p failed: %u; inventory kept", bus, status);
        return status;
    }

    // Steps, each of which keeps the inventory when it fails. A repeated call
    // does the finished steps again without effect.
    // 1. End the controllers of the children, so the releases below send
    //    nothing to the rp1 driver.
    // 2. Every child gives back its clocks, pin states and GPIO lines.
    // 3. The controller records are freed. They point into the children.
    __Rp1EndControllers(bus);
    for (child = bus->Children; child != NULL; child = child->Next) {
        status = Rp1ChildResourcesDestroy(child);
        if (status != OS_EOK) {
            ERROR("Rp1BusDestroy: child node %u device %u resource destruction failed (%u)",
                  child->Firmware.NodeOffset, child->DeviceId, status);
            return status;
        }
    }

    status = __Rp1CheckControllersFreed(bus);
    if (status != OS_EOK) {
        return status;
    }

    DmWaitingUnregisterBus(&bus->WaitingListener);

    while (bus->Children != NULL) {
        child = bus->Children;
        bus->Children = child->Next;
        free(child);
    }
    free(bus);
    return OS_EOK;
}

// Removes one child that is not published yet and frees it. A child holds only
// its dependency plan at this point. The bus lock keeps a release pass of
// waiting.c, which walks the list, away from the change.
static void
__Rp1RemoveChild(
    _InOut_ struct Rp1Bus*    bus,
    _InOut_ struct Rp1Child** link)
{
    struct Rp1Child* child = *link;

    usched_mtx_lock(&bus->Lock);
    *link = child->Next;
    bus->ChildCount--;
    usched_mtx_unlock(&bus->Lock);

    DmConsumerPlanFree(&child->Consumer);
    free(child);
}

// Checks one child against the other children and the DMA of the PCI host.
// sourceUses holds how many interrupts of the bus name each source, with one
// entry for each of the FDT_RP1_INTERRUPT_COUNT sources of the RP1. Returns
// nonzero when the child can be published, or logs the reason and returns zero.
static int
__Rp1ChildIsUsable(
    _In_     const struct Rp1Bus*   bus,
    _In_     const struct Rp1Child* child,
    _In_     const unsigned int*    sourceUses,
    _In_Opt_ const FdtDmaMap_t*     hostMap)
{
    FdtDmaMap_t map = { 0 };
    oserr_t     status;

    for (uint32_t i = 0; i < child->Firmware.InterruptCount; i++) {
        uint32_t source = child->Firmware.Interrupts[i].Number;

        if (source >= FDT_RP1_INTERRUPT_COUNT) {
            ERROR("__Rp1ChildIsUsable: child %s (%u) is left out, the RP1 has no interrupt source %u",
                  child->Firmware.Name, child->Firmware.NodeOffset, source);
            return 0;
        }
        if (sourceUses[source] > 1) {
            ERROR("__Rp1ChildIsUsable: child %s (%u) is left out, its interrupt source %u is named more than once",
                  child->Firmware.Name, child->Firmware.NodeOffset, source);
            return 0;
        }
    }

    if (hostMap == NULL) {
        return 1;
    }

    // Children behind a valid #iommu-cells = <0> IOMMU (such as BCM2712
    // iommu5) use translated DMA instead of direct FdtComposeRp1Dma ranges.
    if (Rp1ChildHasTranslatedDma(bus->Host, child->Firmware.NodeOffset) == OS_EOK) {
        return 1;
    }

    // The map is never empty after OS_EOK. FdtDmaCompose answers OS_ENOENT for
    // an empty one.
    status = FdtComposeRp1Dma(bus->Host, child->Firmware.NodeOffset, hostMap, &map);
    if (status != OS_EOK || map.Count == 0) {
        ERROR("__Rp1ChildIsUsable: child %s (%u) is left out, it has no usable DMA path (%u, %u ranges)",
              child->Firmware.Name, child->Firmware.NodeOffset, status, map.Count);
        return 0;
    }
    return 1;
}

// Leaves out the children that cannot share the RP1 with the others, before
// any child is published:
// - Children that name the same interrupt source. A source has one handler and
//   one trigger type in the RP1, and nothing says which child it belongs to.
//   So every child that names it is left out, and the source stays masked.
// - A child that names a source the RP1 does not have.
// - A child whose DMA path through the RP1 does not resolve.
// A missing DMA description of the PCI host is no fault of a child. The DMA
// paths are not checked then, and Rp1RuntimeStart refuses the whole bus.
static void
__Rp1LeaveOutChildren(
    _InOut_ struct Rp1Bus* bus)
{
    unsigned int             sourceUses[FDT_RP1_INTERRUPT_COUNT] = { 0 };
    struct PciDmaDescription hostDma;
    struct Rp1Child**        link;
    struct Rp1Child*         child;
    oserr_t                  status;

    // A number that is too high is not counted. __Rp1ChildIsUsable leaves its
    // child out.
    for (child = bus->Children; child != NULL; child = child->Next) {
        for (uint32_t i = 0; i < child->Firmware.InterruptCount; i++) {
            uint32_t source = child->Firmware.Interrupts[i].Number;

            if (source < FDT_RP1_INTERRUPT_COUNT) {
                sourceUses[source]++;
            }
        }
    }

    status = PciHostGetDmaDescription(bus->Parent->Host, &hostDma);
    if (status != OS_EOK) {
        WARNING("__Rp1LeaveOutChildren: bus %p host DMA is unavailable, no DMA path is checked (%u)",
                bus, status);
    }

    link = &bus->Children;
    while (*link != NULL) {
        if (__Rp1ChildIsUsable(bus, *link, sourceUses, status == OS_EOK ? &hostDma.Map : NULL)) {
            link = &(*link)->Next;
        } else {
            __Rp1RemoveChild(bus, link);
        }
    }
}

static int
__Rp1Match(
    _In_ const struct PciDevice* device)
{
    // Only RP1 endpoints use this handler. PCI bridges have separate handling.
    return !device->IsBridge && device->Header->VendorId == RP1_VENDOR_ID &&
        device->Header->DeviceId == RP1_DEVICE_ID;
}

static oserr_t
__Rp1Attach(
    _In_  struct PciDevice*                  device,
    _In_  const struct PciFunctionResources* resources,
    _Out_ void**                            attachmentOut)
{
    const struct PciHostIdentification* identification = PciHostGetIdentification(device->Host);
    struct Rp1Bus*   bus;
    struct Rp1Child* child;
    oserr_t          status;

    TRACE("__Rp1Attach: %u:%u:%u.%u", identification->Segment,
        device->Bus, device->Slot, device->Function);
    // Return no RP1 device list if setup fails.
    *attachmentOut = NULL;

    // The PCI revision ID does not tell the RP1 revision (C0 parts report 0).
    // The runtime reads the SYSINFO chip ID once memory decoding is on, and
    // refuses anything but C0 there (Rp1PciMessagesStart).
    TRACE("__Rp1Attach: %u:%u:%u.%u PCI revision %u", identification->Segment,
        device->Bus, device->Slot, device->Function, device->Header->Revision);
    
    // PCI vendor and device IDs identify RP1 but do not describe the hardware
    // inside it. Firmware must supply those devices' registers and interrupts.
    if (resources->Firmware == NULL) {
        WARNING("__Rp1Attach: RP1 has no firmware description");
        return OS_ENOENT;
    }
    
    // Firmware does not identify RP1 by its PCI bus, slot, and function numbers.
    // Check RP1's expected location: the next bus after the host, slot 0,
    // function 0. This avoids selecting another device with the same IDs.
    if (device->Bus != (unsigned int)identification->BusStart + 1 ||
        device->Slot != 0 || device->Function != 0) {
        WARNING("__Rp1Attach: RP1 is not at the supported host-relative PCI location");
        return OS_ENOENT;
    }
    
    // Build and check all child descriptions before returning their list to
    // the PCI code. Adding device-manager entries and finding drivers happen later.
    status = Rp1BusCreate(resources->Firmware, resources->Bars, &bus);
    if (status != OS_EOK) {
        WARNING("__Rp1Attach: %u:%u:%u.%u child enumeration failed (%u); "
                "assigned BARs and matching firmware required",
                identification->Segment, device->Bus, device->Slot, device->Function, status);
        return status;
    }
    
    // Child resource users take parent references while using the bus. Keeping
    // a permanent reference here would prevent the PCI device from being destroyed.
    bus->Parent = device;
    *attachmentOut = bus;

    __Rp1LeaveOutChildren(bus);

    for (child = bus->Children; child != NULL; child = child->Next) {
        TRACE("RP1 %u:%u:%u.%u child %s (%s), %u registers, %u local interrupts; activation pending MSI/DMA",
            identification->Segment, device->Bus, device->Slot, device->Function,
            child->Firmware.Name, child->Firmware.Compatible,
            child->Firmware.RegisterCount, child->Firmware.InterruptCount);
    }
    return OS_EOK;
}

static oserr_t
__Rp1DestroyAttachment(
    _In_ void* attachment)
{
    oserr_t status;

    // PCI must keep the parent device alive if the RP1 bus cannot be destroyed.
    status = Rp1BusDestroy(attachment);
    if (status != OS_EOK) {
        WARNING("__Rp1DestroyAttachment: attachment %p kept (%u)", attachment, status);
        return status;
    }
    return OS_EOK;
}

static oserr_t
__Rp1PublishAttachment(
    _In_    void*                      attachment,
    _In_    const struct PciDevice*    device,
    _InOut_ struct DmPublicationGroup* group)
{
    oserr_t status;

    status = Rp1BusPublish(attachment, device, group);
    if (status != OS_EOK) {
        WARNING("__Rp1PublishAttachment: attachment %p publication failed (%u)", attachment, status);
        return status;
    }
    return OS_EOK;
}

static void
__Rp1PrepareHardware(
    _In_  void*              attachment,
    _Out_ DmStartupResult_t* result)
{
    struct Rp1Bus* bus = attachment;
    oserr_t        status;

    // The PCI code holds the lock of the DMA service and the PCI critical
    // section here (PrepareHardware in function-handlers.h). The DMA service
    // has allowed the RP1 function, the DMA host of the children
    // (__Rp1BusDescribeDma), to start, on every startup retry as well.
    usched_mtx_lock(&bus->Lock);
    status = Rp1RuntimeStart(bus);
    __DmStartupFromStatus(status, result);
    if (status != OS_EOK) {
        ERROR("__Rp1PrepareHardware: bus %p runtime startup failed (%u)",
              bus, status);
        if (bus->Runtime != NULL) {
            // Partial runtime resources must finish cleanup before startup can stop.
            __DmStartupRetryResult(status, result);
        }
    }
    usched_mtx_unlock(&bus->Lock);
}

static oserr_t
__Rp1PrepareRemoval(
    _In_ void* attachment)
{
    struct Rp1Bus* bus = attachment;
    oserr_t        status;

    usched_mtx_lock(&bus->Lock);
    status = Rp1RuntimePrepareRemoval(bus);
    usched_mtx_unlock(&bus->Lock);
    if (status != OS_EOK) {
        ERROR("__Rp1PrepareRemoval: bus %p runtime removal preparation failed (%u)",
              bus, status);
        return status;
    }
    return OS_EOK;
}

const struct PciFunctionHandler g_rp1PciHandler = {
    .Match = __Rp1Match,
    .LockPciSettings = 1,
    .Attach = __Rp1Attach,
    .Destroy = __Rp1DestroyAttachment,
    .Publish = __Rp1PublishAttachment,
    .PrepareHardware = __Rp1PrepareHardware,
    .PrepareRemoval = __Rp1PrepareRemoval
};
