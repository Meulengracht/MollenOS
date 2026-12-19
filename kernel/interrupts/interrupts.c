/**
 * MollenOS
 *
 * Copyright 2011, Philip Meulengracht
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
 *
 * Shared kernel interrupt interface for all architectures.
 */

#define __MODULE "INIF"
//#define __TRACE

#include <arch/interrupts.h>
#include <arch/platform.h>
#include <arch/thread.h>
#include <arch/utils.h>
#include <assert.h>
#include <component/cpu.h>
#include <component/ic.h>
#include <os/types/interrupt.h>
#include <deviceio.h>
#include <debug.h>
#include <ds/sparse_array.h>
#include <heap.h>
#include <handles/global.h>
#include <memoryspace.h>
#include <spinlock.h>
#include <interrupts/interrupts.h>
#include <interrupts/chain.h>
#include <interrupts/resources.h>
#include <threading.h>
#include <string.h>

// All handlers sharing one interrupt table slot, plus the counts used to decide
// whether the slot can be reserved and whether hardware delivery is needed.
// The entry is 24 bytes with 64-bit pointers and 16 bytes on i386.
typedef struct InterruptTableEntry {
    _Atomic(SystemInterrupt_t*) Descriptor;
    int                         Penalty;
    int                         Sharable;
    unsigned int                EnabledCount;
} InterruptTableEntry_t;

_Static_assert(sizeof(InterruptTableEntry_t) % SPARSE_ARRAY_ALIGNMENT == 0,
               "interrupt table entries must keep every entry 8-byte aligned in a leaf");

// Interrupt IDs keep the table index in their low 16 bits, and group handles
// keep INTERRUPT_GROUP_TAG there. No table index may reach the tag.
_Static_assert(MAX_SUPPORTED_INTERRUPTS <= INTERRUPT_GROUP_TAG,
               "table indexes must stay below the interrupt group tag");

// The table is a sparse array of MAX_SUPPORTED_INTERRUPTS entries, indexed by
// the table index of an interrupt. Each leaf holds 256 entries. Leaf 0 is
// static, so the first 256 indices (all of them on x86) never allocate.
// Other leaves are allocated on first reservation and kept until reboot, so
// an entry address never changes once it exists.
// Access rules:
// - Interrupt handlers and code holding g_interruptTableLock only call
//   sparse_array_lookup. A missing leaf reads as a zeroed entry: no
//   descriptor, penalty 0, not sharable, enabled count 0.
// - Code that writes an entry calls __ReserveTableEntry before taking the
//   lock, as a missing leaf is allocated there.
#define __INTERRUPT_LEAF_ENTRIES 256U
#define __INTERRUPT_LEAF_COUNT   ((MAX_SUPPORTED_INTERRUPTS + __INTERRUPT_LEAF_ENTRIES - 1U) / __INTERRUPT_LEAF_ENTRIES)

static sparse_array_t        g_interruptTable;
static sparse_array_leaf_t   g_interruptTableLeaves[__INTERRUPT_LEAF_COUNT];
static _Alignas(SPARSE_ARRAY_ALIGNMENT) InterruptTableEntry_t g_interruptTableFirstLeaf[__INTERRUPT_LEAF_ENTRIES];
static Spinlock_t            g_interruptTableLock = OS_SPINLOCK_INIT;
static _Atomic(uuid_t)       g_nextInterruptId    = 0;

/*
 * Count interrupt handlers walking the table so they do not need its lock.
 * Removing an entry first takes it out of the table, then delays freeing it
 * until every walk that could have seen it has finished. Resource cleanup also
 * waits for this count before removing mappings used by running callbacks.
 */
static _Atomic(unsigned int) g_interruptReaders = 0;
static SystemInterrupt_t*    g_retiredInterrupts;
static _Atomic(int)          g_retiredGroupEnabled;

static void
InterruptReadEnter(void)
{
    // Count this walk before loading any table pointer. Cleanup must see that
    // the walk could still be using an entry that it is about to remove.
    atomic_fetch_add(&g_interruptReaders, 1);
}

static void
InterruptReadExit(void)
{
    // The device handler and bus callback must finish before this call.
    // Cleanup can remove their mappings once the reader count reaches zero.
    atomic_fetch_sub(&g_interruptReaders, 1);
}

static void
InterruptRetire(
        _In_ SystemInterrupt_t* Entry)
{
    // The caller must hold the table lock. Queue the removed entry for cleanup
    // after any running handler has finished using it.
    Entry->RetiredLink = g_retiredInterrupts;
    g_retiredInterrupts = Entry;
}

oserr_t
InterruptTableConstruct(void)
{
    // Runs once during boot, before any interrupt is reserved. Until then
    // the zeroed array has no capacity, and every lookup returns NULL.
    if (sparse_array_construct_static(
            &g_interruptTable,
            sizeof(InterruptTableEntry_t),
            __INTERRUPT_LEAF_ENTRIES,
            MAX_SUPPORTED_INTERRUPTS,
            g_interruptTableLeaves,
            __INTERRUPT_LEAF_COUNT) != 0) {
        ERROR("InterruptTableConstruct: constructing the table of %u entries failed",
              (unsigned int)MAX_SUPPORTED_INTERRUPTS);
        return OS_EINVALPARAMS;
    }

    if (sparse_array_set(&g_interruptTable, 0, g_interruptTableFirstLeaf) != 0) {
        ERROR("InterruptTableConstruct: installing the static first leaf failed");
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Returns the table entry at index, allocating its leaf when it is missing.
// This is the one place that checks a table index against the table size.
// May allocate, so never call it from interrupt context or while holding
// g_interruptTableLock.
static oserr_t
__ReserveTableEntry(
    _In_  uuid_t                  index,
    _Out_ InterruptTableEntry_t** slotOut)
{
    void* element;

    if (index >= MAX_SUPPORTED_INTERRUPTS) {
        ERROR("__ReserveTableEntry: invalid table index %u", index);
        return OS_EINVALPARAMS;
    }

    // With a valid index, the only way the reserve can fail is a failed leaf
    // allocation.
    if (sparse_array_reserve(&g_interruptTable, index, &element) != 0) {
        ERROR("__ReserveTableEntry: allocating the leaf of table index %u failed", index);
        return OS_EOOM;
    }
    *slotOut = element;
    return OS_EOK;
}

// Returns the table entry of a reservation that is linked into the table.
// Its leaf was reserved before the link was made, so NULL means the table is
// broken. That is logged and asserted, and callers stop with an error.
static InterruptTableEntry_t*
__GetLinkedTableEntry(
    _In_ uuid_t id)
{
    InterruptTableEntry_t* slot = sparse_array_lookup(&g_interruptTable, LOWORD(id));

    if (slot == NULL) {
        ERROR("__GetLinkedTableEntry: id %u has no table entry", id);
    }
    assert(slot != NULL);
    return slot;
}

// Must be called with g_interruptTableLock held.
static void
InterruptReleasePenaltyLocked(
        _In_ SystemInterrupt_t* Entry)
{
    InterruptTableEntry_t* tableEntry;

    if (!Entry->HasPenalty) {
        return;
    }

    tableEntry = __GetLinkedTableEntry(Entry->Id);
    if (tableEntry == NULL) {
        return;
    }

    Entry->HasPenalty = 0;
    if (tableEntry->Penalty > 0) {
        tableEntry->Penalty--;
    }
    if (tableEntry->Penalty == 0) {
        tableEntry->Sharable = 0;
    }
}

// Releases the penalty of every retired entry and frees those that have no
// InterruptGet references left. Never waits. Returns OS_EBUSY, with nothing
// changed, when a CPU is inside a handler, as the handler can still use a
// retired entry. Returns OS_EOK when the reclaim ran. Entries that still have
// references then stay on the list without their penalty.
static oserr_t
InterruptReclaimRetired(void)
{
    SystemInterrupt_t* retired;
    SystemInterrupt_t* next;
    SystemInterrupt_t* reclaimable = NULL;
    oserr_t            status;

    // Never reclaim an entry while an interrupt handler can still reference it.
    if (atomic_load(&g_interruptReaders) != 0) {
        return OS_EBUSY;
    }

    // A handler can start between the check above and taking the lock, so
    // check again under the lock.
    SpinlockAcquireIrq(&g_interruptTableLock);
    if (atomic_load(&g_interruptReaders) != 0) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        return OS_EBUSY;
    }

    // Keep descriptors on the retired list while InterruptGet references exist.
    // These references protect the identity fields. The dispatch reader count
    // protects the handler mappings separately.
    retired = g_retiredInterrupts;
    g_retiredInterrupts = NULL;
    while (retired != NULL) {
        next = retired->RetiredLink;
        // No table walk still uses this removed entry, so its reservation no
        // longer needs to count against new users of the slot.
        InterruptReleasePenaltyLocked(retired);
        if (atomic_load(&retired->References) == 0) {
            retired->RetiredLink = reclaimable;
            reclaimable = retired;
        } else {
            retired->RetiredLink = g_retiredInterrupts;
            g_retiredInterrupts = retired;
        }
        retired = next;
    }
    SpinlockReleaseIrq(&g_interruptTableLock);

    while (reclaimable != NULL) {
        next = reclaimable->RetiredLink;
        status = InterruptReleaseResources(reclaimable->Id, &reclaimable->KernelResources);
        if (status != OS_EOK) {
            ERROR("InterruptReclaimRetired: InterruptReleaseResources id %u failed: %u",
                  reclaimable->Id, status);
        }
        kfree(reclaimable);
        reclaimable = next;
    }
    return OS_EOK;
}

oserr_t
InterruptIncreasePenalty(
    _In_ int Source)
{
    InterruptTableEntry_t* slot;
    oserr_t                status;

    // The source must be a valid table index.
    if (Source < 0 || Source >= MAX_SUPPORTED_INTERRUPTS) {
        WARNING("InterruptIncreasePenalty: invalid source %d", Source);
        return INTERRUPT_NONE;
    }

    status = __ReserveTableEntry((uuid_t)Source, &slot);
    if (status != OS_EOK) {
        return status;
    }

    SpinlockAcquireIrq(&g_interruptTableLock);
    slot->Penalty++;
    SpinlockReleaseIrq(&g_interruptTableLock);
    return OS_EOK;
}

oserr_t
InterruptDecreasePenalty(
    _In_ int Source)
{
    InterruptTableEntry_t* slot;
    oserr_t                status;

    // The source must be a valid table index.
    if (Source < 0 || Source >= MAX_SUPPORTED_INTERRUPTS) {
        WARNING("InterruptDecreasePenalty: invalid source %d", Source);
        return INTERRUPT_NONE;
    }

    // Reserve rather than look up, so a decrease on an entry that was never
    // used behaves as it did with a static table.
    status = __ReserveTableEntry((uuid_t)Source, &slot);
    if (status != OS_EOK) {
        return status;
    }

    SpinlockAcquireIrq(&g_interruptTableLock);
    slot->Penalty--;
    SpinlockReleaseIrq(&g_interruptTableLock);
    return OS_EOK;
}

int
InterruptGetPenalty(
    _In_ int Source)
{
    InterruptTableEntry_t* slot;
    int                    penalty = 0;

    // The source must be a valid table index.
    if (Source < 0 || Source >= MAX_SUPPORTED_INTERRUPTS) {
        WARNING("InterruptGetPenalty: invalid source %d", Source);
        return INTERRUPT_NONE;
    }

    // A missing leaf means penalty 0, which any caller may use.
    SpinlockAcquireIrq(&g_interruptTableLock);
    slot = sparse_array_lookup(&g_interruptTable, (size_t)Source);
    if (slot != NULL) {
        penalty = slot->Penalty;
        if (slot->Sharable == 0 && penalty > 0) {
            penalty = INTERRUPT_NONE;
        }
    }
    SpinlockReleaseIrq(&g_interruptTableLock);
    return penalty;
}

int
InterruptGetLeastLoaded(
    _In_ int interruptVectors[],
    _In_ int count)
{
    int SelectedPenality = INTERRUPT_NONE;
    int SelectedIrq      = INTERRUPT_NONE;
    int Penalty;
    int i;

    TRACE("InterruptGetLeastLoaded(count=%d)", count);

    // Select from the interrupt vectors supported by the device.
    for (i = 0; i < count; i++) {
        if (interruptVectors[i] == INTERRUPT_NONE) {
            break;
        }

        Penalty = InterruptGetPenalty(interruptVectors[i]);

        // Skip vectors that cannot be reserved.
        if (Penalty == INTERRUPT_NONE) {
            continue;
        }
        TRACE("InterruptGetLeastLoaded: selected vector %d, penalty %d", SelectedIrq, SelectedPenality);

        // Store the lowest penalty
        if (SelectedIrq == INTERRUPT_NONE || Penalty < SelectedPenality) {
            SelectedIrq = interruptVectors[i];
            SelectedPenality = Penalty;
        }
    }
    return SelectedIrq;
}

// Release the kernel I/O descriptions and mappings created for a callback.
static oserr_t
__InterruptCleanupIoResources(
    _In_    uuid_t                    id,
    _InOut_ InterruptResourceTable_t* Resources)
{
    oserr_t Status;

    TRACE("InterruptCleanupIoResources(id=%u)", id);
    // Clear an entry only after release succeeds. A retry then skips resources
    // already released and still knows which resource failed.
    for (int i = 0; i < INTERRUPT_MAX_IO_RESOURCES; i++) {
        if (Resources->IoResources[i] != NULL) {
            Status = ReleaseKernelSystemDeviceIo(Resources->IoResources[i]);
            if (Status != OS_EOK) {
                ERROR("InterruptCleanupIoResources: ReleaseKernelSystemDeviceIo id %u, resource %d failed: %u",
                      id, i, Status);
                return Status;
            }
            Resources->IoResources[i] = NULL;
        }
    }
    return OS_EOK;
}

// Give the callback kernel-accessible descriptions and mappings for its I/O.
static oserr_t
__InterruptResolveIoResources(
    _In_    uuid_t                    id,
    _In_    InterruptResourceTable_t* Source,
    _InOut_ InterruptResourceTable_t* Destination)
{
    oserr_t Status;
    oserr_t cleanupStatus;

    TRACE("InterruptResolveIoResources(id=%u)", id);
    // The callback needs kernel I/O descriptions. Record each one as it is
    // created so cleanup can find it if a later resource fails.
    for (int i = 0; i < INTERRUPT_MAX_IO_RESOURCES; i++) {
        if (Source->IoResources[i] != NULL) {
            Status = CreateKernelSystemDeviceIo(Source->IoResources[i], &Destination->IoResources[i]);
            if (Status != OS_EOK) {
                ERROR("InterruptResolveIoResources: CreateKernelSystemDeviceIo id %u, resource %d failed: %u",
                      id, i, Status);
                goto error;
            }
        }
    }
    
    return OS_EOK;

error:
    cleanupStatus = __InterruptCleanupIoResources(id, Destination);
    if (cleanupStatus != OS_EOK) {
        ERROR("InterruptResolveIoResources: InterruptCleanupIoResources id %u failed: %u",
              id, cleanupStatus);
    }
    return OS_EUNKNOWN;
}

// Remove the kernel mappings recorded for the callback's memory resources.
static oserr_t
__InterruptCleanupMemoryResources(
    _In_    uuid_t                    id,
    _InOut_ InterruptResourceTable_t* Resources)
{
    oserr_t   Status;
    size_t    Length;

    TRACE("InterruptCleanupMemoryResources(id=%u)", id);
    // The recorded address can be inside a page. MemorySpaceUnmap rounds the
    // range out to whole pages, which matches the pages the clone mapped.
    for (int i = 0; i < INTERRUPT_MAX_MEMORY_RESOURCES; i++) {
        if (Resources->MemoryResources[i].Address != 0) {
            Length = Resources->MemoryResources[i].Length;

            Status = MemorySpaceUnmap(GetCurrentMemorySpace(),
                Resources->MemoryResources[i].Address, Length);
            if (Status != OS_EOK) {
                ERROR("InterruptCleanupMemoryResources: MemorySpaceUnmap id %u, resource %d, address 0x%" PRIxIN ", length %zu failed: %u",
                      id, i, Resources->MemoryResources[i].Address, Length, Status);
                return Status;
            }
            // Clear the address only after unmapping succeeds, so a retry can
            // still find any mappings left behind.
            Resources->MemoryResources[i].Address = 0;
        }
    }
    return OS_EOK;
}

// Map the callback's existing buffers at addresses it can use inside the kernel.
static oserr_t
__InterruptResolveMemoryResources(
    _In_    uuid_t                    id,
    _In_    InterruptResourceTable_t* Source,
    _InOut_ InterruptResourceTable_t* Destination)
{
    InterruptResourceTable_t* source = Source;
    InterruptResourceTable_t* destination = Destination;
    oserr_t                   oserr;
    oserr_t                   cleanupStatus;
    uintptr_t                 updatedMapping;
    size_t                    length;
    unsigned int              pageFlags;
    unsigned int              placementFlags;

    TRACE("InterruptResolveMemoryResources(id=%u)", id);
    // Map the existing buffers into the kernel without copying their contents.
    // The clone returns the address of the first buffer byte, even when the
    // buffer starts inside a page, so the callback sees the same offset.
    for (int i = 0; i < INTERRUPT_MAX_MEMORY_RESOURCES; i++) {
        if (source->MemoryResources[i].Address != 0) {
            length         = source->MemoryResources[i].Length;
            pageFlags      = MAPPING_COMMIT | MAPPING_PERSISTENT;
            placementFlags = MAPPING_VIRTUAL_GLOBAL | MAPPING_PHYSICAL_FIXED;
            if (source->MemoryResources[i].Flags & INTERRUPT_RESOURCE_DISABLE_CACHE) {
                pageFlags |= MAPPING_NOCACHE;
            }

            oserr = MemorySpaceCloneMapping(
                GetCurrentMemorySpace(),
                GetCurrentMemorySpace(),
                source->MemoryResources[i].Address,
                &updatedMapping,
                length,
                pageFlags,
                placementFlags
            );
            if (oserr != OS_EOK) {
                ERROR("InterruptResolveMemoryResources: MemorySpaceCloneMapping id %u, resource %d, address 0x%" PRIxIN ", length %zu failed: %u",
                      id, i, source->MemoryResources[i].Address, length, oserr);
                goto error;
            }
            TRACE("InterruptResolveMemoryResources: id %u, resource %d remapped from 0x%" PRIxIN " to 0x%" PRIxIN,
                  id, i, source->MemoryResources[i].Address, updatedMapping);
            destination->MemoryResources[i].Address = updatedMapping;
            destination->MemoryResources[i].Length  = source->MemoryResources[i].Length;
            destination->MemoryResources[i].Flags   = source->MemoryResources[i].Flags;
        }
    }

    return OS_EOK;

error:
    cleanupStatus = __InterruptCleanupMemoryResources(id, Destination);
    if (cleanupStatus != OS_EOK) {
        ERROR("InterruptResolveMemoryResources: InterruptCleanupMemoryResources id %u failed: %u",
              id, cleanupStatus);
    }
    return OS_EUNKNOWN;
}

oserr_t
InterruptResolveResources(
    _In_    uuid_t                    id,
    _In_    InterruptResourceTable_t* Source,
    _InOut_ InterruptResourceTable_t* Destination)
{
    unsigned int PlacementFlags;
    unsigned int PageFlags;
    oserr_t      Status;
    oserr_t      cleanupStatus;
    uintptr_t    Virtual;
    size_t       Length;

    TRACE("InterruptResolveResources(id=%u, handler=0x%" PRIxIN ")",
          id, (uintptr_t)Source->Handler);

    // Validate access while the driver is current. The reference keeps the
    // event alive when interrupts arrive in another process or during cleanup.
    if (Source->HandleResource != UUID_INVALID) {
        Status = AcquireHandleReference(Source->HandleResource, HandleTypeUserEvent, NULL);
        if (Status != OS_EOK) {
            return Status;
        }
        Destination->HandleResource = Source->HandleResource;
    }

    // Device handlers and bus callbacks must fit within this code window and
    // use the supplied function table for external calls. The window is one
    // page long and starts at the entry point. The clone returns the address
    // of the entry point, with its page offset kept.
    Length         = GetMemorySpacePageSize();
    PageFlags      = MAPPING_COMMIT | MAPPING_EXECUTABLE | MAPPING_READONLY;
    PlacementFlags = MAPPING_VIRTUAL_GLOBAL;
    
    Status         = MemorySpaceCloneMapping(
        GetCurrentMemorySpace(),
        GetCurrentMemorySpace(),
        (vaddr_t) Source->Handler,
        &Virtual,
        Length,
        PageFlags,
        PlacementFlags
    );
    if (Status != OS_EOK) {
        ERROR("InterruptResolveResources: MemorySpaceCloneMapping handler 0x%" PRIxIN ", length %zu failed: %u",
              (uintptr_t)Source->Handler, Length, Status);
        goto error;
    }

    TRACE("InterruptResolveResources: handler remapped from 0x%" PRIxIN " to 0x%" PRIxIN,
          (uintptr_t)Source->Handler, Virtual);
    // Record the code mapping before mapping data. Release uses Handler as the
    // marker that cleanup is still required, including after a later failure.
    Destination->Handler = (InterruptHandler_t)Virtual;

    Status = __InterruptResolveIoResources(id, Source, Destination);
    if (Status != OS_EOK) {
        ERROR("InterruptResolveResources: InterruptResolveIoResources id %u failed: %u",
              id, Status);
        goto error;
    }

    Status = __InterruptResolveMemoryResources(id, Source, Destination);
    if (Status != OS_EOK) {
        ERROR("InterruptResolveResources: InterruptResolveMemoryResources id %u failed: %u",
              id, Status);
        goto error;
    }
    return OS_EOK;

error:
    // Cleanup can fail too. Return the original mapping error while keeping
    // any remaining mappings in Destination for an explicit release retry.
    cleanupStatus = InterruptReleaseResources(id, Destination);
    if (cleanupStatus != OS_EOK) {
        ERROR("InterruptResolveResources: InterruptReleaseResources id %u failed: %u",
              id, cleanupStatus);
    }
    return Status;
}

static void
__InterruptReleaseEvent(
    _InOut_ InterruptResourceTable_t* resources)
{
    if (resources->HandleResource != UUID_INVALID) {
        ReleaseGlobalHandle(resources->HandleResource);
        resources->HandleResource = UUID_INVALID;
    }
}

// Release mappings and the event used by a device handler or bus callback.
oserr_t
InterruptReleaseResources(
    _In_    uuid_t                    id,
    _InOut_ InterruptResourceTable_t* Resources)
{
    InterruptResourceTable_t* resources = Resources;
    oserr_t                   osStatus;
    size_t                    Length;

    TRACE("InterruptReleaseResources(id=%u)", id);
    // A kernel handler or a failed code mapping can leave only the event.
    if ((uintptr_t)resources->Handler == 0) {
        __InterruptReleaseEvent(resources);
        return OS_EOK;
    }

    // Release data mappings first and the handler last. Keeping Handler set
    // until the end lets a failed cleanup retry the remaining resources.
    osStatus = __InterruptCleanupIoResources(id, Resources);
    if (osStatus != OS_EOK) {
        return osStatus;
    }
    
    osStatus = __InterruptCleanupMemoryResources(id, Resources);
    if (osStatus != OS_EOK) {
        return osStatus;
    }
    
    // Unmap the same one-page code window that InterruptResolveResources cloned.
    Length = GetMemorySpacePageSize();
    
    osStatus = MemorySpaceUnmap(GetCurrentMemorySpace(),
        (uintptr_t)resources->Handler, Length);
    if (osStatus != OS_EOK) {
        ERROR("InterruptReleaseResources: MemorySpaceUnmap handler id %u, address 0x%" PRIxIN ", length %zu failed: %u",
              id, (uintptr_t)resources->Handler, Length, osStatus);
        return osStatus;
    }
    
    resources->Handler = NULL;
    __InterruptReleaseEvent(resources);
    return OS_EOK;
}

static int
__MatchesMessageVector(
    _In_ const InterruptDescriptor_t* descriptor,
    _In_ unsigned int                 flags,
    _In_ uuid_t                       index)
{
    if (flags & INTERRUPT_VECTOR) {
        for (int i = 0; i < INTERRUPT_MAXVECTORS; i++) {
            if (descriptor->Vectors[i] == INTERRUPT_NONE) {
                break;
            }
            if ((uuid_t)descriptor->Vectors[i] == index) {
                return 1;
            }
        }
        return 0;
    }
    return descriptor->Line == INTERRUPT_NONE || (uuid_t)descriptor->Line == index;
}

static oserr_t
__ReserveInterrupt(
    _InOut_ InterruptDescriptor_t*       descriptor,
    _In_    unsigned int                 flags,
    _In_    SystemInterruptController_t* controller,
    _In_    uint32_t                     ordinal,
    _Out_   uuid_t*                      idOut)
{
    SystemInterrupt_t*     entry;
    InterruptTableEntry_t* slot;
    uuid_t                 index;
    oserr_t                status;
    oserr_t                releaseStatus;

    TRACE("__ReserveInterrupt(line=%d, flags=0x%x, controller=%p, ordinal=%u)",
          descriptor->Line, flags, controller, ordinal);
    // Free retired entries before reserving another interrupt. Do not wait for
    // running handlers here, as a reservation may run where waiting is wrong.
    // If the reclaim backs off, the slot check below decides on its own.
    status = InterruptReclaimRetired();
    if (status != OS_EOK) {
        TRACE("__ReserveInterrupt: a handler is running, retired entries are kept");
    }

    entry = kmalloc(sizeof(SystemInterrupt_t));
    if (entry == NULL) {
        ERROR("__ReserveInterrupt: descriptor allocation failed");
        return OS_EOOM;
    }

    memset(entry, 0, sizeof(SystemInterrupt_t));
    
    if (controller != NULL) {
        status = InterruptControllerAllocateMessage(controller, ordinal, flags, &entry->Routing);
    } else {
        status = InterruptControllerResolve(descriptor, flags, &entry->Routing);
    }
    if (status != OS_EOK) {
        kfree(entry);
        return status;
    }
    
    // Check the index and make sure its table entry exists before taking the
    // lock, as its leaf may have to be allocated. A new leaf stays even if
    // this call fails.
    index = entry->Routing.TableIndex;
    status = __ReserveTableEntry(index, &slot);
    if (status != OS_EOK) {
        goto rollback;
    }
    
    if (controller != NULL && !__MatchesMessageVector(descriptor, flags, index)) {
        TRACE("__ReserveInterrupt: table index %u does not match the requested vectors", index);
        status = OS_EBUSY;
        goto rollback;
    }
    
    atomic_init(&entry->References, 0);
    atomic_init(&entry->Enabled, 0);
    atomic_init(&entry->Link, NULL);
    entry->Id = (atomic_fetch_add(&g_nextInterruptId, 1) << 16U) | index;
    entry->Owner = (flags & INTERRUPT_KERNEL) ? UUID_INVALID : InterruptCurrentOwner();
    entry->Thread = ThreadCurrentHandle();
    entry->Flags = flags;
    entry->Context = descriptor->Context;

    SpinlockAcquireIrq(&g_interruptTableLock);
    
    // Retired handlers may still be running. Keep their reservation counted
    // until they finish, so another caller cannot reserve the line exclusively.
    if (slot->Penalty > 0 && ((flags & INTERRUPT_EXCLUSIVE) || !slot->Sharable)) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        TRACE("__ReserveInterrupt: table index %u is already claimed", index);
        status = OS_EBUSY;
        goto rollback;
    }
    
    if (slot->Penalty == 0) {
        slot->Sharable = !(flags & INTERRUPT_EXCLUSIVE);
    }
    slot->Penalty++;
    
    entry->HasPenalty = 1;
    atomic_store(&entry->Link, atomic_load(&slot->Descriptor));
    atomic_store(&slot->Descriptor, entry);
    
    // Store the ID before releasing the table lock.
    *idOut = entry->Id;
    SpinlockReleaseIrq(&g_interruptTableLock);

    if (controller != NULL) {
        descriptor->Line = entry->Routing.Line;
        descriptor->MsiAddress = entry->Routing.Message.Address;
        descriptor->MsiValue = entry->Routing.Message.Data;
    }
    TRACE("__ReserveInterrupt: reserved id %u, index %u, owner %u", *idOut, index, entry->Owner);
    return OS_EOK;

rollback:
    // No handler or device has received this resource yet. The platform must
    // release it if another caller reserves the handler-table slot first.
    releaseStatus = InterruptControllerRelease(&entry->Routing, 0);
    if (releaseStatus != OS_EOK) {
        ERROR("__ReserveInterrupt: InterruptControllerRelease index %u failed during rollback: %u",
              index, releaseStatus);
    }
    assert(releaseStatus == OS_EOK);
    (void)releaseStatus;
    kfree(entry);
    return status;
}

oserr_t
InterruptGetMessageCapacity(
    _In_  uuid_t    domain,
    _In_  int       kernelHandlers,
    _Out_ uint32_t* capacityOut)
{
    SystemInterruptController_t* controller;
    oserr_t                      status;

    TRACE("InterruptGetMessageCapacity(domain=%u, kernel=%d)", domain, kernelHandlers);
    if (capacityOut == NULL || (kernelHandlers != 0 && kernelHandlers != 1)) {
        WARNING("InterruptGetMessageCapacity: missing output or invalid kernel flag %d", kernelHandlers);
        return OS_EINVALPARAMS;
    }

    status = InterruptMessageControllerLookup(domain, kernelHandlers, &controller);
    if (status != OS_EOK) {
        return status;
    }
    *capacityOut = InterruptMessageControllerCapacity(controller);
    TRACE("InterruptGetMessageCapacity: domain %u capacity %u", domain, *capacityOut);
    return OS_EOK;
}

oserr_t
InterruptReserveMessage(
    _In_  uuid_t              domain,
    _In_  uint32_t            ordinal,
    _In_  unsigned int        flags,
    _Out_ uuid_t*             idOut,
    _Out_ InterruptMessage_t* messageOut)
{
    SystemInterruptController_t* controller;
    InterruptDescriptor_t        descriptor = { 0 };
    oserr_t                      status;

    TRACE("InterruptReserveMessage(domain=%u, ordinal=%u, flags=0x%x)", domain, ordinal, flags);
    if (idOut == NULL || messageOut == NULL) {
        WARNING("InterruptReserveMessage: missing reservation or message output");
        return OS_EINVALPARAMS;
    }

    *idOut = UUID_INVALID;
    if (flags & (INTERRUPT_SOFT | INTERRUPT_VECTOR)) {
        WARNING("InterruptReserveMessage: incompatible flags 0x%x", flags);
        return OS_EINVALPARAMS;
    }
    
    status = InterruptMessageControllerLookup(domain, !!(flags & INTERRUPT_KERNEL), &controller);
    if (status != OS_EOK) {
        return status;
    }
    
    descriptor.Line = INTERRUPT_NONE;
    descriptor.Pin = INTERRUPT_NONE;
    flags |= INTERRUPT_MSI | INTERRUPT_EXCLUSIVE;
    status = __ReserveInterrupt(&descriptor, flags, controller, ordinal, idOut);
    if (status != OS_EOK) {
        return status;
    }
    messageOut->Address = descriptor.MsiAddress;
    messageOut->Data = (uint32_t)descriptor.MsiValue;
    return OS_EOK;
}

oserr_t
InterruptReserve(
    _InOut_ InterruptDescriptor_t* descriptor,
    _In_    unsigned int           flags,
    _Out_   uuid_t*                idOut)
{
    SystemInterruptController_t* controller;
    uint32_t                     ordinal;
    uint32_t                     capacity;
    oserr_t                      status;

    TRACE("InterruptReserve(descriptor=%p, flags=0x%x)", descriptor, flags);
    if (descriptor == NULL || idOut == NULL) {
        WARNING("InterruptReserve: missing descriptor or output");
        return OS_EINVALPARAMS;
    }
    
    *idOut = UUID_INVALID;
    if (!(flags & INTERRUPT_MSI)) {
        return __ReserveInterrupt(descriptor, flags, NULL, 0, idOut);
    }
    if (flags & INTERRUPT_SOFT) {
        WARNING("InterruptReserve: MSI cannot use software interrupt flags 0x%x", flags);
        return OS_EINVALPARAMS;
    }

    status = InterruptMessageControllerLookup(UUID_INVALID, !!(flags & INTERRUPT_KERNEL), &controller);
    if (status != OS_EOK) {
        return status;
    }
    
    capacity = InterruptMessageControllerCapacity(controller);
    if (capacity == 0) {
        TRACE("InterruptReserve: controller %u has no message vectors", controller->Id);
        return OS_ENOTSUPPORTED;
    }
    
    flags |= INTERRUPT_EXCLUSIVE;
    for (ordinal = 0; ordinal < capacity; ordinal++) {
        status = __ReserveInterrupt(descriptor, flags, controller, ordinal, idOut);
        if (status != OS_EBUSY) {
            return status;
        }
    }
    TRACE("InterruptReserve: all %u message vectors are unavailable", capacity);
    return OS_EBUSY;
}

// Start one update and keep the entry allocated while the table lock is released.
// Reap means the kernel cleans up after a process that ended
// (InterruptReleaseProcess). It is the same flag in __ReleaseInterrupt and
// InterruptDetachBusHandler. A reap skips the check that the caller holds the
// reservation, as the janitor thread runs in no process.
static oserr_t
__BeginInterruptUpdate(
    _In_  uuid_t              id,
    _In_  int                 reap,
    _Out_ SystemInterrupt_t** entryOut)
{
    InterruptTableEntry_t* slot;
    SystemInterrupt_t*     entry = NULL;
    uint16_t               index = LOWORD(id);

    if (id == UUID_INVALID || index >= MAX_SUPPORTED_INTERRUPTS) {
        WARNING("__BeginInterruptUpdate: invalid interrupt id %u", id);
        return OS_EINVALPARAMS;
    }

    SpinlockAcquireIrq(&g_interruptTableLock);

    // The low bits select a table slot, which can contain several shared-line
    // handlers. Compare the full ID to find this exact reservation. A missing
    // leaf holds no reservations.
    slot = sparse_array_lookup(&g_interruptTable, index);
    if (slot != NULL) {
        entry = atomic_load(&slot->Descriptor);
    }
    while (entry != NULL && entry->Id != id) {
        entry = atomic_load(&entry->Link);
    }
    
    // Ordinary process callers can change only their own reservation. Report
    // another owner's entry as absent, just like an unknown handle.
    if (entry == NULL || (!reap && !(entry->Flags & INTERRUPT_KERNEL) &&
                         entry->Owner != InterruptCurrentOwner())) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        TRACE("__BeginInterruptUpdate: id %u not found for the current owner", id);
        return OS_ENOENT;
    }

    // Only one update may run at a time.
    if (entry->Updating) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        TRACE("__BeginInterruptUpdate: id %u is already being updated", id);
        return OS_EBUSY;
    }
    
    // Updating blocks other changes. References keeps the entry allocated while
    // we release the lock to map resources or wait for handlers.
    entry->Updating = 1;
    atomic_fetch_add(&entry->References, 1);
    SpinlockReleaseIrq(&g_interruptTableLock);
    
    *entryOut = entry;
    return OS_EOK;
}

uuid_t
InterruptCurrentOwner(void)
{
    MSContextSecurity_t* security = MemorySpaceGetSecurityContext();

    // Use the process ID from the security context. Threads have separate local
    // address spaces, and another thread in the same process may need to update
    // the interrupt or bus callback.
    return security != NULL ? security->GlobalHandleID : UUID_INVALID;
}

// End the update and release the interrupt reference.
static void
__EndInterruptUpdate(
    _In_ SystemInterrupt_t* entry)
{
    SpinlockAcquireIrq(&g_interruptTableLock);
    entry->Updating = 0;
    SpinlockReleaseIrq(&g_interruptTableLock);
    
    InterruptPut(entry);
}

// Waits until no CPU runs a device handler or bus callback, then reclaims the
// retired entries. Stop new calls to the affected handler before calling this.
// Must be called outside interrupt context to avoid waiting for ourselves.
static void
__SynchronizeInterrupts(void)
{
    oserr_t status;

    // One pass is not enough. A handler can start on another CPU after the
    // wait and before the reclaim takes the table lock. The reclaim then backs
    // off, and the slot of a just released entry would keep its penalty. Wait
    // and try again until the reclaim has run.
    do {
        while (atomic_load(&g_interruptReaders) != 0) {
            ArchThreadYield();
        }
        status = InterruptReclaimRetired();
    } while (status == OS_EBUSY);
}

oserr_t
InterruptValidateResources(
    _In_ InterruptResourceTable_t* resources)
{
    FastInterruptMemoryResource_t* memory;

    if (resources == NULL || resources->Handler == NULL) {
        WARNING("__ValidateInterruptResources: missing resource table or handler");
        return OS_EINVALPARAMS;
    }
    
    for (unsigned int i = 0; i < INTERRUPT_MAX_MEMORY_RESOURCES; i++) {
        memory = &resources->MemoryResources[i];
        // A completely empty slot is optional. Partially filled slots are errors
        // because the mapper would otherwise silently skip an intended resource.
        if (memory->Address == 0 && memory->Length == 0 && memory->Flags == 0) {
            continue;
        }

        if (memory->Address == 0 || memory->Length == 0) {
            WARNING("__ValidateInterruptResources: resource %u has address 0x%" PRIxIN ", length %zu",
                    i, memory->Address, memory->Length);
            return OS_EINVALPARAMS;
        }

        // Check before adding length to address. An overflow could make an
        // invalid range appear valid.
        if (memory->Length > UINTPTR_MAX - memory->Address) {
            WARNING("__ValidateInterruptResources: resource %u address range overflows", i);
            return OS_EINVALPARAMS;
        }

        if (memory->Flags & ~INTERRUPT_RESOURCE_DISABLE_CACHE) {
            WARNING("__ValidateInterruptResources: resource %u has unsupported flags 0x%x", i, memory->Flags);
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

// Bind resources to a reserved interrupt vector.
oserr_t
InterruptBind(
    _In_ uuid_t                    id,
    _In_ InterruptResourceTable_t* resources)
{
    InterruptResourceTable_t mapped = { 0 };
    SystemInterrupt_t*       entry;
    oserr_t                  status;

    TRACE("InterruptBind(id=%u, resources=%p)", id, resources);
    if (InterruptGetActiveStatus()) {
        WARNING("InterruptBind: id %u cannot bind in interrupt context", id);
        return OS_EINVALPARAMS;
    }

    // A process can call the syscall directly, so validate resources here even
    // when libddk has already checked them.
    status = InterruptValidateResources(resources);
    if (status != OS_EOK) {
        return status;
    }
    
    // Prevent a concurrent enable or release while resources are being mapped.
    status = __BeginInterruptUpdate(id, 0, &entry);
    if (status != OS_EOK) {
        return status;
    }
    
    if (entry->Bound || atomic_load(&entry->Enabled) || entry->ControllerReleased) {
        WARNING("InterruptBind: id %u is already bound, enabled or permanently retired", id);
        __EndInterruptUpdate(entry);
        return OS_EBUSY;
    }
    
    // Kernel handlers receive their context, not the resource table, so they
    // cannot use an event handle.
    if ((entry->Flags & INTERRUPT_KERNEL) && resources->HandleResource != UUID_INVALID) {
        WARNING("InterruptBind: id %u is a kernel handler and cannot use an event handle", id);
        __EndInterruptUpdate(entry);
        return OS_EINVALPARAMS;
    }

    if (!(entry->Flags & INTERRUPT_KERNEL)) {
        status = InterruptResolveResources(id, resources, &mapped);
        if (status != OS_EOK) {
            ERROR("InterruptBind: InterruptResolveResources id %u failed: %u", id, status);
            if (mapped.Handler != NULL) {
                // Mark the remaining mappings as bound so InterruptUnbind can
                // retry cleanup. Unbinding prevents this incomplete handler
                // from being enabled.
                entry->KernelResources = mapped;
                entry->Bound = 1;
                entry->Unbinding = 1;
                WARNING("InterruptBind: id %u retains mappings for cleanup retry", id);
            }
            
            __EndInterruptUpdate(entry);
            return status;
        }
    }
    
    entry->KernelResources = mapped;
    entry->Handler = resources->Handler;
    entry->Bound = 1;

    // Record the whole handler before ending the update. Delivery stays disabled
    // until the caller enables the interrupt.
    __EndInterruptUpdate(entry);
    return OS_EOK;
}

static oserr_t
__SetInterruptEnabledLocked(
    _In_ SystemInterrupt_t* entry,
    _In_ int                enable)
{
    InterruptTableEntry_t* slot;
    oserr_t                status;

    if (atomic_load(&entry->Enabled) == enable) {
        return OS_EOK;
    }

    slot = __GetLinkedTableEntry(entry->Id);
    if (slot == NULL) {
        return OS_EUNKNOWN;
    }

    if (enable) {
        if (!entry->Bound || entry->Unbinding || entry->ControllerReleased) {
            WARNING("__SetInterruptEnabledLocked: id %u is unbound, awaiting cleanup or permanently retired",
                    entry->Id);
            return OS_EINVALPARAMS;
        }

        // Set Enabled before starting hardware delivery, as an interrupt may
        // arrive immediately. Start a shared line when its first handler is
        // enabled, and stop it only when its last handler is disabled.
        atomic_store(&entry->Enabled, 1);
        if (slot->EnabledCount == 0) {
            status = InterruptControllerSetEnabled(&entry->Routing, 1);
            if (status != OS_EOK) {
                ERROR("__SetInterruptEnabledLocked: InterruptControllerSetEnabled id %u, enable 1 failed: %u",
                      entry->Id, status);
                atomic_store(&entry->Enabled, 0);
                return status;
            }
        }
        slot->EnabledCount++;
    } else {
        if (slot->EnabledCount == 1) {
            status = InterruptControllerSetEnabled(&entry->Routing, 0);
            if (status != OS_EOK) {
                ERROR("__SetInterruptEnabledLocked: InterruptControllerSetEnabled id %u, enable 0 failed: %u",
                      entry->Id, status);
                return status;
            }
        }
        atomic_store(&entry->Enabled, 0);
        slot->EnabledCount--;
    }
    return OS_EOK;
}

oserr_t
InterruptSetEnabled(
    _In_ uuid_t id,
    _In_ int    enable)
{
    SystemInterrupt_t* entry;
    oserr_t            status;

    TRACE("InterruptSetEnabled(id=%u, enable=%d)", id, enable);
    if ((enable != 0 && enable != 1) || InterruptGetActiveStatus()) {
        WARNING("InterruptSetEnabled: id %u has invalid enable %d or interrupt context", id, enable);
        return OS_EINVALPARAMS;
    }
    
    // Prevent other updates while changing the interrupt state.
    status = __BeginInterruptUpdate(id, 0, &entry);
    if (status != OS_EOK) {
        return status;
    }
    
    // Update the line state under the table lock.
    SpinlockAcquireIrq(&g_interruptTableLock);
    status = __SetInterruptEnabledLocked(entry, enable);
    SpinlockReleaseIrq(&g_interruptTableLock);
    if (!enable || status != OS_EOK) {
        // Clearing Enabled stops new calls but does not finish a call already
        // running on another CPU. Wait before the caller can clean up resources.
        __SynchronizeInterrupts();
    }
    
    __EndInterruptUpdate(entry);
    return status;
}

// Unbind resources while keeping the interrupt reserved.
oserr_t
InterruptUnbind(
    _In_ uuid_t id)
{
    SystemInterrupt_t* entry;
    oserr_t            status;

    TRACE("InterruptUnbind(id=%u)", id);
    if (InterruptGetActiveStatus()) {
        WARNING("InterruptUnbind: id %u cannot unbind in interrupt context", id);
        return OS_EINVALPARAMS;
    }

    status = __BeginInterruptUpdate(id, 0, &entry);
    if (status != OS_EOK) {
        return status;
    }
    
    if (atomic_load(&entry->Enabled)) {
        WARNING("InterruptUnbind: id %u is still enabled", id);
        __EndInterruptUpdate(entry);
        return OS_EBUSY;
    }
    
    // The group may share a callback with other vectors. Wait for this entry's
    // device handler and bus callback before clearing pointers or mappings.
    __SynchronizeInterrupts();
    if (entry->Bound) {
        // A failed unmap can leave only part of the table valid. Allow cleanup
        // retries, but prevent enabling until all mappings have been released.
        entry->Unbinding = 1;
        status = InterruptReleaseResources(entry->Id, &entry->KernelResources);
        if (status != OS_EOK) {
            ERROR("InterruptUnbind: InterruptReleaseResources id %u failed, cleanup remains retryable: %u",
                  id, status);
            __EndInterruptUpdate(entry);
            return status;
        }
    }

    memset(&entry->KernelResources, 0, sizeof(entry->KernelResources));
    entry->Handler = NULL;
    
    // The group keeps its callback reference after this pointer is cleared.
    // A later bind may use the same callback.
    entry->BusHandler = NULL;
    entry->Bound = 0;
    entry->Unbinding = 0;
    __EndInterruptUpdate(entry);
    return OS_EOK;
}

uuid_t
InterruptRegister(
    _In_ InterruptDescriptor_t* descriptor,
    _In_ unsigned int           flags)
{
    uuid_t  id;
    oserr_t status;
    oserr_t cleanupStatus;

    TRACE("InterruptRegister(descriptor=%p, flags=0x%x)", descriptor, flags);
    status = InterruptReserve(descriptor, flags, &id);
    if (status != OS_EOK) {
        ERROR("InterruptRegister: InterruptReserve failed: %u", status);
        return UUID_INVALID;
    }
    
    status = InterruptBind(id, &descriptor->ResourceTable);
    if (status != OS_EOK) {
        ERROR("InterruptRegister: InterruptBind id %u failed: %u", id, status);
        goto error;
    }

    status = InterruptSetEnabled(id, 1);
    if (status != OS_EOK) {
        ERROR("InterruptRegister: InterruptSetEnabled id %u failed: %u", id, status);
        goto error;
    }
    return id;

error:
    cleanupStatus = InterruptUnregister(id);
    if (cleanupStatus != OS_EOK) {
        ERROR("InterruptRegister: InterruptUnregister id %u failed during rollback: %u", id, cleanupStatus);
    }
    return UUID_INVALID;
}

/**
 * @brief Release one reservation while other enabled handlers keep running.
 * The removed entry goes on the retired list. A call outside interrupt context
 * waits until a reclaim has run, so on return the slot's penalty is released
 * and the entry is freed. An entry that still has InterruptGet references is
 * freed by a reclaim after its last InterruptPut. A kernel source that
 * releases itself from its own handler cannot wait. Its entry and penalty
 * stay until a later reclaim.
 * A reap (see __BeginInterruptUpdate) may also release a bound or enabled
 * reservation, and removes the bindings itself.
 */
static oserr_t
__ReleaseInterrupt(
    _In_ uuid_t id,
    _In_ int    retire,
    _In_ int    reap)
{
    SystemInterrupt_t*     entry;
    SystemInterrupt_t*     previous = NULL;
    SystemInterrupt_t*     iterator;
    InterruptTableEntry_t* slot;
    oserr_t                status;

    TRACE("InterruptRelease(id=%u, retire=%d)", id, retire);
    status = __BeginInterruptUpdate(id, reap, &entry);
    if (status != OS_EOK) {
        return status;
    }

    if (retire) {
        if (!(entry->Flags & INTERRUPT_MSI)) {
            WARNING("InterruptRelease: id %u cannot retire a non-message reservation", id);
            __EndInterruptUpdate(entry);
            return OS_EINVALPARAMS;
        }

        // A live owner must stop and unbind before retiring its message. When
        // the kernel cleans up after a process that ended, this function does
        // those steps itself.
        if (!reap && (entry->Bound || atomic_load(&entry->Enabled))) {
            WARNING("InterruptRelease: id %u cannot retire a bound or enabled reservation", id);
            __EndInterruptUpdate(entry);
            return OS_EINVALPARAMS;
        }
    }

    if (InterruptGetActiveStatus() && !(entry->Flags & INTERRUPT_KERNEL)) {
        // User mappings require ordinary execution context for cleanup. Kernel
        // sources can still retire themselves from their own interrupt handler.
        WARNING("InterruptRelease: id %u cannot release user mappings in interrupt context", id);
        __EndInterruptUpdate(entry);
        return OS_EBUSY;
    }
    
    SpinlockAcquireIrq(&g_interruptTableLock);
    status = __SetInterruptEnabledLocked(entry, 0);
    if (status != OS_EOK) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        ERROR("InterruptRelease: disabling id %u failed: %u", id, status);
        __EndInterruptUpdate(entry);
        return status;
    }
    SpinlockReleaseIrq(&g_interruptTableLock);
    
    if (entry->Bound && !(entry->Flags & INTERRUPT_KERNEL)) {
        // Keep the disabled reservation until cleanup succeeds. A
        // failed unmap must not turn into an orphaned allocation or mapping.
        __SynchronizeInterrupts();
        entry->Unbinding = 1;
        
        status = InterruptReleaseResources(entry->Id, &entry->KernelResources);
        if (status != OS_EOK) {
            ERROR("InterruptRelease: InterruptReleaseResources id %u failed, reservation retained: %u", id, status);
            __EndInterruptUpdate(entry);
            return status;
        }
        entry->BusHandler = NULL;
        entry->Bound = 0;
        entry->Unbinding = 0;
    }
    
    if (!InterruptGetActiveStatus()) {
        __SynchronizeInterrupts();
    }

    if (!entry->ControllerReleased) {
        status = InterruptControllerRelease(&entry->Routing, retire);
        if (status != OS_EOK) {
            ERROR("InterruptRelease: InterruptControllerRelease id %u failed, reservation retained: %u", id, status);
            __EndInterruptUpdate(entry);
            return status;
        }
        entry->ControllerReleased = 1;
    }
    
    if (retire) {
        // Keep this slot disabled and unavailable for reuse so late messages
        // cannot reach a different handler. Replace the pointer into the group
        // with a permanent disabled flag before the group itself can be freed.
        entry->GroupEnabled = &g_retiredGroupEnabled;
        TRACE("InterruptRelease: id %u permanently retired", id);
        __EndInterruptUpdate(entry);
        return OS_EOK;
    }

    SpinlockAcquireIrq(&g_interruptTableLock);
    slot = __GetLinkedTableEntry(id);
    if (slot == NULL) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        __EndInterruptUpdate(entry);
        return OS_EUNKNOWN;
    }

    iterator = atomic_load(&slot->Descriptor);
    while (iterator != entry) {
        previous = iterator;
        iterator = atomic_load(&iterator->Link);
    }
    
    if (previous == NULL) {
        atomic_store(&slot->Descriptor, atomic_load(&entry->Link));
    } else {
        atomic_store(&previous->Link, atomic_load(&entry->Link));
    }
    
    // A table walk may have loaded the old link before removal. Wait for those
    // walks to finish before freeing the entry.
    InterruptRetire(entry);
    SpinlockReleaseIrq(&g_interruptTableLock);
    
    InterruptPut(entry);
    if (!InterruptGetActiveStatus()) {
        __SynchronizeInterrupts();
    }
    TRACE("InterruptRelease: id %u released", id);
    return OS_EOK;
}

oserr_t
InterruptRelease(
    _In_ uuid_t id,
    _In_ int    retire)
{
    return __ReleaseInterrupt(id, retire, 0);
}

oserr_t
InterruptReap(
    _In_ uuid_t id,
    _In_ int    retire)
{
    // Use the normal release order to disable, wait for handlers, and clean up.
    // Only InterruptReleaseProcess reaps, while the process's pages still exist.
    return __ReleaseInterrupt(id, retire, 1);
}

oserr_t
InterruptDetachBusHandler(
    _In_  uuid_t id,
    _Out_ int*   detachedOut)
{
    SystemInterrupt_t* entry;
    oserr_t            status;

    TRACE("InterruptDetachBusHandler(id=%u)", id);
    *detachedOut = 0;
    if (InterruptGetActiveStatus()) {
        WARNING("InterruptDetachBusHandler: id %u cannot detach in interrupt context", id);
        return OS_EINVALPARAMS;
    }

    // The bus process has ended, so this is a reap: the caller is the kernel
    // and not the process that holds the reservation.
    status = __BeginInterruptUpdate(id, 1, &entry);
    if (status != OS_EOK) {
        return status;
    }

    // Stop hardware delivery, so a level line without a running handler
    // cannot fire again and again.
    SpinlockAcquireIrq(&g_interruptTableLock);
    status = __SetInterruptEnabledLocked(entry, 0);
    SpinlockReleaseIrq(&g_interruptTableLock);

    // Wait even if the controller refused. The caller has closed the group's
    // shared enable flag, so no new call starts, and after this wait no CPU
    // runs the callback any more.
    __SynchronizeInterrupts();
    entry->BusHandler = NULL;
    *detachedOut = 1;
    __EndInterruptUpdate(entry);
    return status;
}

oserr_t
InterruptUnregister(
    _In_ uuid_t id)
{
    return InterruptRelease(id, 0);
}

SystemInterrupt_t*
InterruptGet(
        _In_ uuid_t Source)
{
    InterruptTableEntry_t* Slot;
    SystemInterrupt_t*     Iterator = NULL;
    uint16_t               TableIndex = LOWORD(Source);

    if (TableIndex >= MAX_SUPPORTED_INTERRUPTS) {
        return NULL;
    }

    SpinlockAcquireIrq(&g_interruptTableLock);
    Slot = sparse_array_lookup(&g_interruptTable, TableIndex);
    if (Slot != NULL) {
        Iterator = atomic_load(&Slot->Descriptor);
    }

    while (Iterator != NULL) {
        if (Iterator->Id == Source) {
            atomic_fetch_add(&Iterator->References, 1);
            SpinlockReleaseIrq(&g_interruptTableLock);
            return Iterator;
        }
        Iterator = atomic_load(&Iterator->Link);
    }
    SpinlockReleaseIrq(&g_interruptTableLock);
    return NULL;
}

void
InterruptPut(
        _In_ SystemInterrupt_t* Interrupt)
{
    oserr_t status;

    if (Interrupt == NULL) {
        return;
    }

    // This can run in interrupt context, so it never waits. If the reclaim
    // backs off, the next reclaim frees the entry.
    atomic_fetch_sub(&Interrupt->References, 1);
    status = InterruptReclaimRetired();
    if (status != OS_EOK) {
        TRACE("InterruptPut: a handler is running, retired entries are kept");
    }
}

void
InterruptSetActiveStatus(
    _In_ int Active)
{
    SystemCpuCore_t* core = CpuCoreCurrent();
    SystemCpuState_t cpuState = CpuCoreState(core);
    cpuState &= ~(CpuStateInterruptActive);
    if (Active) {
        cpuState |= CpuStateInterruptActive;
    }
    CpuCoreSetState(core, cpuState);
}

int
InterruptGetActiveStatus(void)
{
    SystemCpuState_t State = CpuCoreState(CpuCoreCurrent());
    return (State & CpuStateInterruptActive) == 0 ? 0 : 1;
}

static inline bool
__IsSystemInterruptEnabled(
    _In_ SystemInterrupt_t* interrupt)
{
    // A vector can be ready before the rest of its group. Require both flags
    // so no handler runs while group enable is only partly complete.
    if (!atomic_load(&interrupt->Enabled)) {
        return false;
    }
    if (interrupt->GroupEnabled != NULL && !atomic_load(interrupt->GroupEnabled)) {
        return false;
    }
    return true;
}

static int
__HandleInterrupt(
    _In_ int tableIndex)
{
    int                    interruptSource = INTERRUPT_NONE;
    irqstatus_t            interruptStatus;
    InterruptTableEntry_t* slot;
    SystemInterrupt_t*     entry = NULL;

    // Count this table walk before reading pointers. Normal removal and unbinding
    // then wait for the whole walk, including bus callbacks, before cleanup.
    // This avoids taking the table lock on every interrupt. The lookup takes
    // no lock and never allocates. A missing leaf means no handlers.
    InterruptReadEnter();
    slot = sparse_array_lookup(&g_interruptTable, (size_t)tableIndex);
    if (slot != NULL) {
        entry = atomic_load(&slot->Descriptor);
    }
    
    while (entry != NULL) {
        // A disabled reservation may share a line with enabled devices. Keep
        // its line available for acknowledgement, but never call its handler.
        interruptSource = entry->Routing.Source;
        if (!__IsSystemInterruptEnabled(entry)) {
            entry = atomic_load(&entry->Link);
            continue;
        }
        
        if (entry->Flags & INTERRUPT_KERNEL) {
            interruptStatus = entry->Handler(GetFastInterruptTable(), entry->Context);
        } else {
            interruptStatus = entry->KernelResources.Handler(GetFastInterruptTable(), &entry->KernelResources);
        }

        // The bus may need to acknowledge a delayed interrupt even when the
        // device reports no work. Run the bus callback before leaving the reader
        // count. Use the device's result to decide whether to try the next handler.
        InterruptBusHandlerInvoke(entry->BusHandler);

        if (interruptStatus == IRQSTATUS_HANDLED) {
            interruptSource = entry->Routing.Source;
            break;
        }
        entry = atomic_load(&entry->Link);
    }
    InterruptReadExit();
    return interruptSource;
}

void
InterruptHandleDirect(
    _In_ uint32_t tableIndex)
{
    // The upstream handler must already be in interrupt context and will
    // acknowledge its controller. Only dispatch the requested child here.
    assert(InterruptGetActiveStatus());
    assert(tableIndex < MAX_SUPPORTED_INTERRUPTS);
    (void)__HandleInterrupt((int)tableIndex);
}

Context_t*
InterruptHandle(
    _In_ Context_t* context,
    _In_ int        tableIndex)
{
    uint32_t initialPriority = InterruptsGetPriority();
    int      interruptSource;

    InterruptsSetPriority(tableIndex);
    CpuCoreEnterInterrupt(context, initialPriority);
    
    interruptSource = __HandleInterrupt(tableIndex);

    // Finish the device handler and bus callback before acknowledging
    // the CPU-facing controller, which may then allow the next interrupt.
    InterruptsAcknowledge(interruptSource, tableIndex);
    return CpuCoreExitInterrupt(context, initialPriority);
}
