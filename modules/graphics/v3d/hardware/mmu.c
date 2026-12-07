/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The MMU of the GPU: page table entries, the programming after each power
 * on, the flush state machine and the fault report.
 *
 * The page table is one block of 4 MiB with one 32-bit entry for each 4 KiB
 * page of the 4 GiB GPU address space. The GPU reads it at any time. After
 * any change the MMU must flush its cache and then clear its TLB. Each of the
 * two steps is a register write followed by a wait for a busy bit, at most
 * 100 ms. The flush is a state machine, so no callback waits for it.
 */
#include "private.h"
#include <os/syslog.h>

// Names of the MMU clients, by the number V3D_MMU_FAULT_CLIENT reports.
static const char* const g_mmuClients[] = {
    "L2T", "PTB", "PSE", "TLB", "CLE", "TFU", "MMU", "GMP"
};

oserr_t
GraphicsV3dMmuEnter(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint32_t                   firstGranule,
    _In_ const struct DMASegment*   segments,
    _In_ uint32_t                   segmentCount,
    _In_ uint64_t                   bytes)
{
    uint32_t firstPage = firstGranule * GRAPHICS_V3D_PAGES_PER_GRANULE;
    uint64_t pages = bytes / V3D_PAGE_SIZE;
    uint64_t written = 0;
    uint32_t i;

    for (i = 0; i < segmentCount; i++) {
        uint64_t address = segments[i].Address;
        uint64_t end;

        // Each entry maps one whole page and holds a page number of 24 bits,
        // so every page must end at or below GRAPHICS_V3D_BUS_LIMIT. The
        // address is checked first, so the subtraction cannot wrap.
        if (address > GRAPHICS_V3D_BUS_LIMIT || segments[i].Length == 0 ||
            (address % V3D_PAGE_SIZE) != 0 || (segments[i].Length % V3D_PAGE_SIZE) != 0 ||
            segments[i].Length > GRAPHICS_V3D_BUS_LIMIT + 1 - address ||
            segments[i].Length / V3D_PAGE_SIZE > pages - written) {
            GraphicsV3dMmuClear(backend, firstGranule, (uint32_t)written);
            return OS_EINVALPARAMS;
        }
        end = address + segments[i].Length;
        for (; address < end; address += V3D_PAGE_SIZE) {
            backend->Entries[firstPage + written] =
                (uint32_t)(address >> V3D_PAGE_SHIFT) | V3D_PTE_VALID | V3D_PTE_WRITEABLE;
            written++;
        }
    }
    if (written != pages) {
        GraphicsV3dMmuClear(backend, firstGranule, (uint32_t)written);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

void
GraphicsV3dMmuClear(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint32_t                   firstGranule,
    _In_ uint32_t                   pages)
{
    uint32_t firstPage = firstGranule * GRAPHICS_V3D_PAGES_PER_GRANULE;
    uint32_t i;

    for (i = 0; i < pages; i++) {
        backend->Entries[firstPage + i] = 0;
    }
}

/**
 * @brief Clear the pending bits of a set of interrupts and unmask only them.
 * The order matters: a pending bit that was raised before the power on must
 * not raise the line once its interrupt is unmasked.
 */
static oserr_t
__EnableInterrupts(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ DeviceIo_t*                block,
    _In_ uint32_t                   wanted)
{
    oserr_t status;

    status = GraphicsV3dWrite(backend, block, V3D_INT_CLEAR, wanted);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsV3dWrite(backend, block, V3D_INT_MASK_SET, ~wanted);
    if (status != OS_EOK) {
        return status;
    }
    return GraphicsV3dWrite(backend, block, V3D_INT_MASK_CLEAR, wanted);
}

oserr_t
GraphicsV3dMmuProgram(
    _In_ struct GraphicsV3dBackend* backend)
{
    oserr_t status;

    // The texture cache flush covers the whole address space.
    status = GraphicsV3dWrite(backend, backend->Core, V3D_CORE_L2T_FLUSH_START, 0);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsV3dWrite(backend, backend->Core, V3D_CORE_L2T_FLUSH_END, 0xFFFFFFFFU);
    if (status != OS_EOK) {
        return status;
    }

    // The MMU: where the table is, then the MMU on with every fault checked,
    // then where faulting accesses go, and last its cache on.
    status = GraphicsV3dWrite(backend, backend->Hub, V3D_MMU_TABLE_BASE,
        (uint32_t)(backend->PageTableAddress >> V3D_PAGE_SHIFT));
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsV3dWrite(backend, backend->Hub, V3D_MMU_CONTROL, V3D_MMU_CONTROL_SETUP);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsV3dWrite(backend, backend->Hub, V3D_MMU_ILLEGAL_ADDRESS,
        (uint32_t)(backend->ScratchAddress >> V3D_PAGE_SHIFT) | V3D_MMU_ILLEGAL_ADDRESS_ENABLE);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsV3dWrite(backend, backend->Hub, V3D_MMU_CACHE_CONTROL, V3D_MMU_CACHE_ENABLE);
    if (status != OS_EOK) {
        return status;
    }

    status = __EnableInterrupts(backend, backend->Core, V3D_CORE_INTERRUPTS);
    if (status != OS_EOK) {
        return status;
    }
    status = __EnableInterrupts(backend, backend->Hub, V3D_HUB_INTERRUPTS);
    if (status != OS_EOK) {
        return status;
    }

    // The MMU holds nothing it may use yet. The flush that follows every
    // programming is a request like any other.
    (void)GraphicsV3dFlushRequest(backend);
    return OS_EOK;
}

uint64_t
GraphicsV3dFlushRequest(
    _In_ struct GraphicsV3dBackend* backend)
{
    backend->Flush.Requested++;
    return backend->Flush.Requested;
}

bool
GraphicsV3dFlushDone(
    _In_ const struct GraphicsV3dBackend* backend,
    _In_ uint64_t                         ticket)
{
    return backend->Flush.Done >= ticket;
}

bool
GraphicsV3dFlushPending(
    _In_ const struct GraphicsV3dBackend* backend)
{
    return backend->Flush.Done != backend->Flush.Requested;
}

/**
 * @brief Read a busy bit up to polls times.
 * @return True as soon as the bit reads clear.
 */
static bool
__BusyCleared(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ size_t                     offset,
    _In_ uint32_t                   busy,
    _In_ uint32_t                   polls)
{
    uint32_t i;

    for (i = 0; i < polls; i++) {
        if ((GraphicsV3dRead(backend->Hub, offset) & busy) == 0) {
            return true;
        }
    }
    return false;
}

/** @brief Start the first step of a flush: the MMU cache. */
static oserr_t
__StartCacheFlush(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint64_t                   now)
{
    oserr_t status;

    // The new entries must be in memory before the MMU reads the table again.
    dma_wmb();
    status = GraphicsV3dWrite(backend, backend->Hub, V3D_MMU_CACHE_CONTROL,
        V3D_MMU_CACHE_FLUSH | V3D_MMU_CACHE_ENABLE);
    if (status != OS_EOK) {
        return status;
    }
    backend->Flush.Started = backend->Flush.Requested;
    backend->Flush.Step = GraphicsV3dFlushCache;
    GraphicsV3dDeadlineStart(&backend->Flush.Deadline, GRAPHICS_V3D_REGISTER_WAIT_NS, now);
    return OS_EOK;
}

/** @brief Start the second step of a flush: the TLB. */
static oserr_t
__StartTlbClear(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint64_t                   now)
{
    uint32_t control;
    oserr_t  status;

    // The other bits of the register keep their values.
    control = GraphicsV3dRead(backend->Hub, V3D_MMU_CONTROL);
    status = GraphicsV3dWrite(backend, backend->Hub, V3D_MMU_CONTROL, control | V3D_MMU_CONTROL_TLB_CLEAR);
    if (status != OS_EOK) {
        return status;
    }
    backend->Flush.Step = GraphicsV3dFlushTlb;
    GraphicsV3dDeadlineStart(&backend->Flush.Deadline, GRAPHICS_V3D_REGISTER_WAIT_NS, now);
    return OS_EOK;
}

oserr_t
GraphicsV3dFlushAdvance(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint64_t                   now)
{
    uint32_t polls = 1;
    oserr_t  status;

    // Each step runs once its write is done and its busy bit has cleared. A
    // step that was just started reads its busy bit GRAPHICS_V3D_IMMEDIATE_POLLS
    // times, a step that already waited reads it once.
    for (;;) {
        switch (backend->Flush.Step) {
            case GraphicsV3dFlushIdle:
                if (!GraphicsV3dFlushPending(backend)) {
                    return OS_EOK;
                }
                status = __StartCacheFlush(backend, now);
                if (status != OS_EOK) {
                    return status;
                }
                polls = GRAPHICS_V3D_IMMEDIATE_POLLS;
                break;

            case GraphicsV3dFlushCache:
                if (!__BusyCleared(backend, V3D_MMU_CACHE_CONTROL, V3D_MMU_CACHE_FLUSHING, polls)) {
                    return GraphicsV3dDeadlinePassed(&backend->Flush.Deadline, now) ? OS_ETIMEOUT : OS_EOK;
                }
                status = __StartTlbClear(backend, now);
                if (status != OS_EOK) {
                    return status;
                }
                polls = GRAPHICS_V3D_IMMEDIATE_POLLS;
                break;

            case GraphicsV3dFlushTlb:
                if (!__BusyCleared(backend, V3D_MMU_CONTROL, V3D_MMU_CONTROL_TLB_CLEARING, polls)) {
                    return GraphicsV3dDeadlinePassed(&backend->Flush.Deadline, now) ? OS_ETIMEOUT : OS_EOK;
                }
                // Every request made before this flush started is done. A
                // request made while it ran starts the next flush.
                backend->Flush.Done = backend->Flush.Started;
                backend->Flush.Step = GraphicsV3dFlushIdle;
                break;
        }
    }
}

oserr_t
GraphicsV3dMmuReportFault(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ struct GraphicsV3dJob*     job)
{
    uint32_t    control;
    uint32_t    client;
    uint64_t    address;
    const char* name = "unknown";

    // The fault state stays until the control register is written back with
    // the status bits it reported.
    control = GraphicsV3dRead(backend->Hub, V3D_MMU_CONTROL);
    client = GraphicsV3dRead(backend->Hub, V3D_MMU_FAULT_CLIENT) >> V3D_MMU_FAULT_CLIENT_SHIFT;
    address = (uint64_t)GraphicsV3dRead(backend->Hub, V3D_MMU_FAULT_ADDRESS) << backend->FaultShift;
    if (client < sizeof(g_mmuClients) / sizeof(g_mmuClients[0])) {
        name = g_mmuClients[client];
    }

    // A job that walks through unmapped memory can fault thousands of times.
    // Only its first fault is logged here. The job logs the count when it
    // ends.
    if (job != NULL) {
        job->Faults++;
    }
    if (job != NULL && job->Faults > 1) {
        return GraphicsV3dWrite(backend, backend->Hub, V3D_MMU_CONTROL, control);
    }
    ERROR("graphics-v3d-hardware: MMU fault at GPU address 0x%llx by client %u (%s)%s%s%s",
        (unsigned long long)address, client, name,
        (control & V3D_MMU_CONTROL_PAGE_INVALID) ? ", invalid page" : "",
        (control & V3D_MMU_CONTROL_WRITE_VIOLATION) ? ", write to a read-only page" : "",
        (control & V3D_MMU_CONTROL_CAP_EXCEEDED) ? ", past the address cap" : "");
    return GraphicsV3dWrite(backend, backend->Hub, V3D_MMU_CONTROL, control);
}
