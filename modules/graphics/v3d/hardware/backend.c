/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Creation and teardown of the backend, the entry points of the module,
 * Advance, the identity callback and the trivial context callbacks.
 *
 * Advance moves every state machine forward: the reset steps, the interrupt
 * bits the module handed in, the MMU flush and the job queue. It runs at the
 * end of every entry point of the module and of the callbacks Start, Poll,
 * Bind and Unbind. Only the timer entry point lets it run a power cycle.
 */
#include "private.h"
#include <os/syslog.h>
#include <stdlib.h>

oserr_t
GraphicsV3dWrite(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ DeviceIo_t*                block,
    _In_ size_t                     offset,
    _In_ uint32_t                   value)
{
    oserr_t status;

    status = DeviceIoWrite(block, offset, value, sizeof(uint32_t));
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: %s: writing register 0x%zx failed (%i)", backend->Variant->Name,
            offset, (int)status);
    }
    return status;
}

uint32_t
GraphicsV3dRead(
    _In_ DeviceIo_t* block,
    _In_ size_t      offset)
{
    return (uint32_t)DeviceIoRead(block, offset, sizeof(uint32_t));
}

void
GraphicsV3dDeadlineStart(
    _Out_ struct GraphicsV3dDeadline* deadline,
    _In_  uint64_t                    length,
    _In_  uint64_t                    now)
{
    deadline->Length = length;
    deadline->At = now == GRAPHICS_V3D_TIME_UNKNOWN ? 0 : now + length;
}

bool
GraphicsV3dDeadlinePassed(
    _InOut_ struct GraphicsV3dDeadline* deadline,
    _In_    uint64_t                    now)
{
    if (now == GRAPHICS_V3D_TIME_UNKNOWN) {
        return false;
    }
    if (deadline->At == 0) {
        // Started by a call without a time: the wait counts from here.
        deadline->At = now + deadline->Length;
        return false;
    }
    return now >= deadline->At;
}

/** @brief Report the MMU faults the hub raised. Runs while the GPU runs. */
static void
__HandleHub(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint32_t                   hubBits)
{
    if ((hubBits & V3D_HUB_INTERRUPTS) == 0) {
        return;
    }
    // The access went to the scratch page and the job goes on. It ends with
    // an error once the GPU has stopped it.
    GraphicsV3dQueueFailRunning(backend, OS_EDEVFAULT);
    if (GraphicsV3dMmuReportFault(backend, GraphicsV3dQueueRunning(backend)) != OS_EOK) {
        GraphicsV3dResetStart(backend, OS_EDEVFAULT, "a register write failed");
    }
}

void
GraphicsV3dAdvance(
    _In_ struct GraphicsV3dBackend*  backend,
    _In_ uint64_t                    now,
    _In_ enum GraphicsV3dPowerPolicy policy)
{
    uint32_t coreBits;
    uint32_t hubBits;
    oserr_t  status;

    if (backend->State == GraphicsV3dDeviceResetting) {
        GraphicsV3dResetAdvance(backend, now, policy);
    }
    if (backend->State == GraphicsV3dDeviceFailed) {
        GraphicsV3dQueueFailQueued(backend);
        return;
    }
    if (backend->State != GraphicsV3dDeviceRunning) {
        return;
    }

    // Bits that came while the GPU was being reset reach a queue whose head
    // job the GPU has not started. That step reads no bits, so they are
    // dropped there.
    // Each step tests the bits it knows, so other bits need no masking here.
    coreBits = backend->PendingCore;
    hubBits = backend->PendingHub;
    backend->PendingCore = 0;
    backend->PendingHub = 0;
    __HandleHub(backend, hubBits);

    // The flush comes before the queue, so a job whose mappings were just
    // flushed starts in the same call.
    if (backend->State == GraphicsV3dDeviceRunning) {
        status = GraphicsV3dFlushAdvance(backend, now);
        if (status != OS_EOK) {
            GraphicsV3dResetStart(backend, OS_EDEVFAULT, status == OS_ETIMEOUT ?
                "the MMU flush missed its deadline" : "a register write failed");
        }
    }
    GraphicsV3dQueueAdvance(backend, coreBits, now);
}

oserr_t
GraphicsV3dBackendCheckVersion(
    _In_ const struct GraphicsV3dVariant* variant,
    _In_ DeviceIo_t*                      hub)
{
    uint32_t identity = GraphicsV3dRead(hub, V3D_HUB_IDENTITY1);
    uint32_t version = V3D_HUB_IDENTITY1_MAJOR(identity) * 10U + V3D_HUB_IDENTITY1_MINOR(identity);

    if (version != variant->Version) {
        ERROR("graphics-v3d-hardware: %s expects V3D version %u, the GPU reports %u (identity 0x%x)",
            variant->Name, variant->Version, version, identity);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

uint64_t
GraphicsV3dBackendAddressLimit(
    _In_ DeviceIo_t* hub)
{
    uint32_t width = V3D_MMU_DEBUG_BUS_WIDTH(GraphicsV3dRead(hub, V3D_MMU_DEBUG_INFO));

    if (width >= 36) {
        return GRAPHICS_V3D_BUS_LIMIT;
    }
    return (UINT64_C(1) << width) - 1;
}

void
GraphicsV3dReadIdentity(
    _In_ struct GraphicsV3dBackend* backend)
{
    backend->Identity.UifConfig = GraphicsV3dRead(backend->Hub, V3D_HUB_UIF_CONFIG);
    backend->Identity.HubIdent1 = GraphicsV3dRead(backend->Hub, V3D_HUB_IDENTITY1);
    backend->Identity.HubIdent2 = GraphicsV3dRead(backend->Hub, V3D_HUB_IDENTITY2);
    backend->Identity.HubIdent3 = GraphicsV3dRead(backend->Hub, V3D_HUB_IDENTITY3);
    backend->Identity.Core0Ident0 = GraphicsV3dRead(backend->Core, V3D_CORE_IDENTITY0);
    backend->Identity.Core0Ident1 = GraphicsV3dRead(backend->Core, V3D_CORE_IDENTITY1);
    backend->Identity.Core0Ident2 = GraphicsV3dRead(backend->Core, V3D_CORE_IDENTITY2);
}

/** @brief Read the GPU address width, which sets the fault address shift. */
static void
__ReadFaultShift(
    _In_ struct GraphicsV3dBackend* backend)
{
    uint32_t width;

    // The fault address register holds the top 32 bits of a GPU address.
    width = V3D_MMU_DEBUG_GPU_WIDTH(GraphicsV3dRead(backend->Hub, V3D_MMU_DEBUG_INFO));
    backend->FaultShift = width > 32 ? width - 32 : 0;
}

/**
 * @brief Allocate one block of device memory that the device sees as one
 *        segment, aligned to a page.
 * @param bufferOut Receives the buffer.
 * @param addressOut Receives its bus address.
 */
static oserr_t
__AllocateBlock(
    _In_  struct GraphicsV3dBackend* backend,
    _In_  size_t                     length,
    _In_  const char*                name,
    _Out_ struct DMABuffer**         bufferOut,
    _Out_ uint64_t*                  addressOut)
{
    struct DMARequirements   requirements = {
        .Length = length,
        .Alignment = V3D_PAGE_SIZE,
        .Boundary = 0,
        .Contiguous = true
    };
    const struct DMASegment* segments;
    uint32_t                 segmentCount = 0;
    oserr_t                  status;

    status = DMAAllocate(backend->Dma, &requirements, bufferOut);
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: allocating the %s failed (%i)", name, (int)status);
        return status;
    }
    segments = DMABufferSegments(*bufferOut, &segmentCount);
    if (segmentCount != 1 || segments[0].Length < length || (segments[0].Address % V3D_PAGE_SIZE) != 0 ||
        segments[0].Address > GRAPHICS_V3D_BUS_LIMIT) {
        ERROR("graphics-v3d-hardware: the %s is not one block the GPU can reach", name);
        return OS_EINVALPARAMS;
    }
    *addressOut = segments[0].Address;
    return OS_EOK;
}

/** @brief Check the setup before anything is touched. */
static oserr_t
__CheckSetup(
    _In_ const struct GraphicsV3dBackendSetup* setup)
{
    const struct GraphicsV3dVariant* variant = setup->Variant;

    if (variant == NULL || setup->Hub == NULL || setup->Core == NULL || setup->Dma == NULL ||
        setup->PowerCycle == NULL) {
        return OS_EINVALPARAMS;
    }
    if ((variant->Sms == GraphicsV3dSmsPresent) != (setup->Sms != NULL)) {
        return OS_EINVALPARAMS;
    }
    if (setup->MaxSessions == 0 || setup->MaxSessions > GRAPHICS_V3D_BACKEND_MAX_SESSIONS ||
        setup->Limits.MaxJobs == 0 || setup->Limits.MaxJobs > GRAPHICS_V3D_BACKEND_MAX_JOBS ||
        setup->Limits.MaxBuffers == 0 || setup->Limits.MaxBuffers > GRAPHICS_MAX_BUFFERS ||
        setup->Limits.MaxJobAccesses > GRAPHICS_MAX_JOB_ACCESSES) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

/** @brief Give back what creation or teardown has not given back yet. */
static oserr_t
__Release(
    _In_ struct GraphicsV3dBackend* backend)
{
    oserr_t status;

    // Each step is done once. A failure stops here, and the next call goes
    // on from the step that failed.
    if (backend->Teardown == GraphicsV3dTeardownNone) {
        backend->Teardown = GraphicsV3dTeardownOverflow;
    }
    if (backend->Teardown == GraphicsV3dTeardownOverflow) {
        status = GraphicsV3dOverflowDestroy(backend);
        if (status != OS_EOK) {
            return status;
        }
        backend->Teardown = GraphicsV3dTeardownScratch;
    }
    if (backend->Teardown == GraphicsV3dTeardownScratch) {
        status = DMAFree(&backend->Scratch);
        if (status != OS_EOK) {
            ERROR("graphics-v3d-hardware: freeing the scratch page failed (%i)", (int)status);
            return status;
        }
        backend->Teardown = GraphicsV3dTeardownPageTable;
    }
    status = DMAFree(&backend->PageTable);
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: freeing the page table failed (%i)", (int)status);
        return status;
    }
    free(backend->Jobs);
    free(backend->Mappings);
    free(backend);
    return OS_EOK;
}

/**
 * @brief Allocate the pools and the memory of the GPU: page table, scratch
 *        page and overflow chunks.
 */
static oserr_t
__Allocate(
    _In_ struct GraphicsV3dBackend*            backend,
    _In_ const struct GraphicsV3dBackendSetup* setup)
{
    oserr_t status;

    status = GraphicsV3dQueueCreate(backend, setup->MaxSessions * setup->Limits.MaxJobs);
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: allocating the job records failed");
        return status;
    }
    status = GraphicsV3dMemoryCreate(backend, setup->MaxSessions * setup->Limits.MaxBuffers);
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: allocating the mapping records failed");
        return status;
    }
    // The page table must be one block, because the GPU takes only its start.
    status = __AllocateBlock(backend, (size_t)GRAPHICS_V3D_PAGE_TABLE_BYTES, "page table",
        &backend->PageTable, &backend->PageTableAddress);
    if (status != OS_EOK) {
        return status;
    }
    backend->Entries = DMABufferData(backend->PageTable);
    status = __AllocateBlock(backend, V3D_PAGE_SIZE, "scratch page", &backend->Scratch, &backend->ScratchAddress);
    if (status != OS_EOK) {
        return status;
    }
    return GraphicsV3dOverflowCreate(backend);
}

oserr_t
GraphicsV3dBackendCreate(
    _In_  const struct GraphicsV3dBackendSetup* setup,
    _In_  uint64_t                              now,
    _Out_ struct GraphicsV3dBackend**           backendOut)
{
    struct GraphicsV3dBackend* backend;
    oserr_t                    status;
    oserr_t                    undo;

    status = __CheckSetup(setup);
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: the setup is not complete");
        return status;
    }
    // On a machine without this GPU core0 must never be touched.
    status = GraphicsV3dBackendCheckVersion(setup->Variant, setup->Hub);
    if (status != OS_EOK) {
        return status;
    }

    backend = calloc(1, sizeof(*backend));
    if (backend == NULL) {
        return OS_EOOM;
    }
    backend->State = GraphicsV3dDeviceStopped;
    backend->Variant = setup->Variant;
    backend->Hub = setup->Hub;
    backend->Core = setup->Core;
    backend->Sms = setup->Sms;
    backend->Dma = setup->Dma;
    backend->PowerCycle = setup->PowerCycle;
    backend->PowerContext = setup->PowerContext;
    GraphicsV3dStorageSetUp(backend);
    __ReadFaultShift(backend);

    status = __Allocate(backend, setup);
    if (status != OS_EOK) {
        undo = __Release(backend);
        if (undo != OS_EOK) {
            // What was not given back stays with the process. The backend
            // cannot be reached any more.
            ERROR("graphics-v3d-hardware: undoing a failed creation failed (%i)", (int)undo);
        }
        return status;
    }

    TRACE("graphics-v3d-hardware: %s, page table at 0x%llx, bring-up starts", setup->Variant->Name,
        (unsigned long long)backend->PageTableAddress);
    GraphicsV3dResetBringUp(backend);
    GraphicsV3dAdvance(backend, now, GraphicsV3dPowerCycleNotAllowed);
    *backendOut = backend;
    return OS_EOK;
}

/** @brief Mask every interrupt of a block and clear what is pending. */
static void
__MaskInterrupts(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ DeviceIo_t*                block)
{
    // The GPU is powered off after teardown anyway, so a failed write is
    // only logged (by GraphicsV3dWrite) and teardown goes on.
    if (GraphicsV3dWrite(backend, block, V3D_INT_MASK_SET, 0xFFFFFFFFU) != OS_EOK) {
        return;
    }
    (void)GraphicsV3dWrite(backend, block, V3D_INT_CLEAR, 0xFFFFFFFFU);
}

oserr_t
GraphicsV3dBackendDestroy(
    _In_ struct GraphicsV3dBackend* backend)
{
    if (backend->LiveJobs != 0 || backend->LiveMappings != 0) {
        ERROR("graphics-v3d-hardware: teardown with %u jobs and %u mappings still in use",
            backend->LiveJobs, backend->LiveMappings);
        return OS_EBUSY;
    }
    // No job runs, so the GPU reads no memory. With the interrupts masked it
    // has nothing to report either.
    if (backend->State == GraphicsV3dDeviceRunning) {
        __MaskInterrupts(backend, backend->Core);
        __MaskInterrupts(backend, backend->Hub);
    }
    backend->State = GraphicsV3dDeviceStopped;
    return __Release(backend);
}

void
GraphicsV3dBackendInterrupt(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint32_t                   coreBits,
    _In_ uint32_t                   hubBits,
    _In_ uint64_t                   now)
{
    backend->PendingCore |= coreBits;
    backend->PendingHub |= hubBits;
    GraphicsV3dAdvance(backend, now, GraphicsV3dPowerCycleNotAllowed);
}

void
GraphicsV3dBackendTimer(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint64_t                   now)
{
    GraphicsV3dAdvance(backend, now, GraphicsV3dPowerCycleAllowed);
}

enum GraphicsV3dDeviceState
GraphicsV3dBackendState(
    _In_ const struct GraphicsV3dBackend* backend)
{
    return backend->State;
}

/**
 * Contexts carry nothing on this hardware: all sessions share one address
 * space and one queue. Create hands out the backend itself, so it needs no
 * allocation and cannot fail.
 */
static oserr_t
__CreateContext(
    _In_  void*    device,
    _In_  uint32_t flags,
    _Out_ void**   contextOut)
{
    (void)flags;
    *contextOut = device;
    return OS_EOK;
}

static oserr_t
__DestroyContext(
    _In_    void* device,
    _InOut_ void* context)
{
    (void)device;
    (void)context;
    return OS_EOK;
}

static const struct GraphicsContextOps g_contexts = {
    .Create = __CreateContext,
    .Destroy = __DestroyContext
};

struct GraphicsBackend
GraphicsV3dBackendCallbacks(
    _In_ struct GraphicsV3dBackend* backend)
{
    struct GraphicsBackend callbacks = {
        .Contexts = &g_contexts,
        .Device = backend,
        .Storage = &backend->Storage,
        .Jobs = &g_graphicsV3dJobs,
        .Memory = &g_graphicsV3dMemory
    };

    return callbacks;
}

/**
 * The identity was read when the GPU was programmed, so this touches no
 * register. Before bring-up has finished there is nothing to report.
 */
static oserr_t
__ReadIdentity(
    _In_  void*                       device,
    _Out_ struct GraphicsV3dIdentity* identityOut)
{
    struct GraphicsV3dBackend* backend = device;

    if (backend->Identity.HubIdent1 == 0) {
        return OS_EBUSY;
    }
    *identityOut = backend->Identity;
    return OS_EOK;
}

static const struct GraphicsV3dHardwareOps g_hardware = {
    .ReadIdentity = __ReadIdentity,
    .PrepareCommandList = GraphicsV3dPrepareCommandList
};

struct GraphicsV3dHardware
GraphicsV3dBackendHardware(
    _In_ struct GraphicsV3dBackend* backend)
{
    // The forms come from the storage setup (GraphicsV3dStorageSetUp), so
    // they always match the storage the core gets from
    // GraphicsV3dBackendCallbacks.
    struct GraphicsV3dHardware hardware = {
        .Ops = &g_hardware,
        .Device = backend,
        .Forms = backend->Forms
    };

    return hardware;
}
