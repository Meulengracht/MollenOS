/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * NVMe controller registers: CAP and VS, enable, disable, normal shutdown,
 * the admin queue registers and the teardown. See nvme.h for the interface
 * and docs/nvme-driver-design.md, "Controller bring-up", for the order.
 *
 * Logging: each failure is logged here once, with the deviced ID of the
 * controller. The worker adds the name of the bring-up step.
 */

#define __TRACE
#include <ddk/devices/resources.h>
#include <ddk/io.h>
#include <ddk/time.h>
#include <ddk/utils.h>
#include <errno.h>
#include <os/usched/job.h>
#include <string.h>

#include "nvme.h"

// A register window must hold the registers and the two admin doorbells at
// the smallest stride (4 bytes).
#define __MINIMUM_REGISTER_WINDOW (NVME_REG_DOORBELLS + 8U)

// Which status bits a wait checks for a fatal controller error.
enum __FatalCheck {
    __FatalIgnored,
    __FatalChecked
};

static uint32_t
__ReadRegister32(
    _In_ NvmeController_t* controller,
    _In_ size_t            offset)
{
    return (uint32_t)DeviceIoRead(&controller->Registers, offset, sizeof(uint32_t));
}

static oserr_t
__WriteRegister32(
    _In_ NvmeController_t* controller,
    _In_ size_t            offset,
    _In_ uint32_t          value)
{
    oserr_t status;

    status = DeviceIoWrite(&controller->Registers, offset, value, sizeof(uint32_t));
    if (status != OS_EOK) {
        ERROR("NVMe %u: writing register 0x%x failed: %u", controller->Device->Base.Id, (uint32_t)offset, status);
    }
    return status;
}

static oserr_t
__WriteRegister64(
    _In_ NvmeController_t* controller,
    _In_ size_t            offset,
    _In_ uint64_t          value)
{
    oserr_t status;

    status = DeviceIoWriteLowHigh64(&controller->Registers, offset, value);
    if (status != OS_EOK) {
        ERROR("NVMe %u: writing register 0x%x failed: %u", controller->Device->Base.Id, (uint32_t)offset, status);
    }
    return status;
}

// Reads CSTS until (CSTS & mask) == value. Each read that does not match
// is followed by a sleep of NVME_POLL_INTERVAL_US with the module lock
// released. A sleep can last longer than asked, so the wait ends at a
// deadline on the monotonic clock, timeoutUs after the start. With
// __FatalChecked, CSTS.CFS ends the wait at once.
static oserr_t
__WaitForStatus(
    _In_  NvmeController_t* controller,
    _In_  uint32_t          mask,
    _In_  uint32_t          value,
    _In_  uint64_t          timeoutUs,
    _In_  enum __FatalCheck fatalCheck,
    _Out_ uint32_t*         statusOut)
{
    uint64_t deadline;
    uint64_t now;
    uint32_t status;
    int      result;

    now = DDKGetTimeUs(OSTimeSource_MONOTONIC);
    deadline = now + timeoutUs;

    for (;;) {
        status = __ReadRegister32(controller, NVME_REG_CSTS);
        
        *statusOut = status;
        
        if (fatalCheck == __FatalChecked && (status & NVME_CSTS_CFS)) {
            return OS_EDEVFAULT;
        }
        
        if ((status & mask) == value) {
            return OS_EOK;
        }
        
        if (now >= deadline) {
            return OS_ETIMEOUT;
        }

        usched_mtx_unlock(controller->Lock);
        result = usched_job_sleep_us(NVME_POLL_INTERVAL_US);
        usched_mtx_lock(controller->Lock);
        if (result != 0) {
            ERROR("NVMe %u: sleeping for %u us failed: %i", controller->Device->Base.Id,
                NVME_POLL_INTERVAL_US, errno);
            return OS_EUNKNOWN;
        }

        now = DDKGetTimeUs(OSTimeSource_MONOTONIC);
    }
}

static oserr_t
__FindRegisterWindow(
    _In_  NvmeController_t* controller,
    _Out_ DeviceIo_t*       windowOut)
{
    struct DeviceResources resources;
    const DeviceIo_t*      bar0 = &controller->Device->IoSpaces[0];
    oserr_t                status;
    uint32_t               i;

    status = DeviceGetResources(controller->Device->Base.Id, &resources);
    if (status != OS_EOK) {
        ERROR("NVMe %u: reading the device resources failed: %u", controller->Device->Base.Id, status);
        return status;
    }

    // BAR0 is used only when deviced lists it as a resource of this device,
    // which means the driver may map it.
    for (i = 0; i < resources.Count && i < DEVICE_MAX_REGISTERS; i++) {
        if (resources.Registers[i].Id == bar0->Id) {
            *windowOut = resources.Registers[i];
            return OS_EOK;
        }
    }
    ERROR("NVMe %u: BAR0 is not among the %u device resources", controller->Device->Base.Id, resources.Count);
    return OS_ENOENT;
}

oserr_t
NvmeControllerMapRegisters(
    _In_ NvmeController_t* controller)
{
    oserr_t status;

    status = DeviceSetStage(controller->Device->Base.Id, DevicePrepare);
    if (status != OS_EOK) {
        ERROR("NVMe %u: DevicePrepare failed: %u", controller->Device->Base.Id, status);
        return status;
    }
    controller->Setup = NvmeSetupPrepared;

    status = __FindRegisterWindow(controller, &controller->Registers);
    if (status != OS_EOK) {
        return status;
    }
    if (controller->Registers.Type != DeviceIoMemoryBased ||
        controller->Registers.Access.Memory.Length < __MINIMUM_REGISTER_WINDOW) {
        ERROR("NVMe %u: BAR0 is not a memory window of at least 0x%x bytes (type %u)",
            controller->Device->Base.Id, __MINIMUM_REGISTER_WINDOW, controller->Registers.Type);
        return OS_ENOTSUPPORTED;
    }

    status = DeviceIoAcquire(&controller->Registers);
    if (status != OS_EOK) {
        ERROR("NVMe %u: mapping BAR0 failed: %u", controller->Device->Base.Id, status);
        return status;
    }
    controller->Setup = NvmeSetupRegisters;
    return OS_EOK;
}

oserr_t
NvmeControllerReadCapabilities(
    _In_ NvmeController_t* controller)
{
    uint64_t capabilities;
    uint32_t timeoutUnits;
    size_t   lastDoorbell;

    capabilities = DeviceIoReadLowHigh64(&controller->Registers, NVME_REG_CAP);
    controller->Capabilities = capabilities;
    controller->Version = __ReadRegister32(controller, NVME_REG_VS);
    controller->DoorbellStride = 4U << NVME_CAP_DSTRD(capabilities);

    // CAP.TO is never 0 on a working controller. A 0 is read as one unit, so
    // a wait still gives the controller some time.
    timeoutUnits = NVME_CAP_TO(capabilities);
    if (timeoutUnits == 0) {
        timeoutUnits = 1;
    }
    controller->ReadyTimeoutUs = (uint64_t)timeoutUnits * NVME_TIMEOUT_UNIT_US;

    NOTICE("NVMe %u: CAP 0x%llx (MQES %u, TO %u ms, DSTRD %u, CSS 0x%x, MPSMIN %u), version %u.%u.%u",
        controller->Device->Base.Id, (unsigned long long)capabilities, NVME_CAP_MQES(capabilities) + 1U,
        (uint32_t)(controller->ReadyTimeoutUs / 1000U), NVME_CAP_DSTRD(capabilities),
        NVME_CAP_CSS(capabilities), NVME_CAP_MPSMIN(capabilities),
        NVME_VS_MAJOR(controller->Version), NVME_VS_MINOR(controller->Version),
        NVME_VS_TERTIARY(controller->Version));

    // The driver uses 4 KiB memory pages (CC.MPS = 0), which needs MPSMIN 0.
    if (NVME_CAP_MPSMIN(capabilities) != 0) {
        ERROR("NVMe %u: the smallest memory page is %u KiB, the driver needs 4 KiB",
            controller->Device->Base.Id, 4U << NVME_CAP_MPSMIN(capabilities));
        return OS_ENOTSUPPORTED;
    }
    if (!(NVME_CAP_CSS(capabilities) & NVME_CAP_CSS_NVM)) {
        ERROR("NVMe %u: the controller does not support the NVM command set (CSS 0x%x)",
            controller->Device->Base.Id, NVME_CAP_CSS(capabilities));
        return OS_ENOTSUPPORTED;
    }

    lastDoorbell = NvmeQueueDoorbellOffset(0, NvmeRingCompletion, controller->DoorbellStride);
    if (lastDoorbell + sizeof(uint32_t) > controller->Registers.Access.Memory.Length) {
        ERROR("NVMe %u: the admin doorbells at stride %u lie outside BAR0 (0x%x bytes)",
            controller->Device->Base.Id, controller->DoorbellStride,
            (uint32_t)controller->Registers.Access.Memory.Length);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

oserr_t
NvmeControllerDisable(
    _In_ NvmeController_t* controller)
{
    uint32_t configuration;
    uint32_t status;
    oserr_t  oserr;

    configuration = __ReadRegister32(controller, NVME_REG_CC);
    status = __ReadRegister32(controller, NVME_REG_CSTS);

    // CC.EN should only change once CSTS.RDY has followed it. A controller
    // that is still becoming ready gets CAP.TO to finish. If it does not,
    // CC.EN is cleared anyway, as that is the only way to stop it. A
    // controller with a fatal error will not become ready, so it is not
    // waited for.
    if ((configuration & NVME_CC_EN) && !(status & NVME_CSTS_RDY) && !(status & NVME_CSTS_CFS)) {
        oserr = __WaitForStatus(controller, NVME_CSTS_RDY, NVME_CSTS_RDY, controller->ReadyTimeoutUs,
            __FatalIgnored, &status);
        if (oserr != OS_EOK) {
            WARNING("NVMe %u: the controller did not finish becoming ready (CSTS 0x%x), stopping it anyway",
                controller->Device->Base.Id, status);
        }
    }

    if (configuration & NVME_CC_EN) {
        oserr = __WriteRegister32(controller, NVME_REG_CC, configuration & ~NVME_CC_EN);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    oserr = __WaitForStatus(controller, NVME_CSTS_RDY, 0, controller->ReadyTimeoutUs, __FatalIgnored, &status);
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: the controller did not stop within %u ms (CSTS 0x%x)",
            controller->Device->Base.Id, (uint32_t)(controller->ReadyTimeoutUs / 1000U), status);
        return oserr;
    }
    return OS_EOK;
}

static uint64_t
__DeviceAddress(
    _In_ struct DMABuffer* buffer)
{
    const struct DMASegment* segments;
    uint32_t                 count;

    // Every allocation here is contiguous, so it has one segment.
    segments = DMABufferSegments(buffer, &count);
    return segments[0].Address;
}

static oserr_t
__AllocatePage(
    _In_  NvmeController_t*  controller,
    _In_  size_t             length,
    _In_  const char*        name,
    _Out_ struct DMABuffer** bufferOut)
{
    struct DMARequirements requirements = {
        .Length = length,
        .Alignment = NVME_PAGE_SIZE,
        .Contiguous = true
    };
    oserr_t status;

    status = DMAAllocate(controller->DmaContext, &requirements, bufferOut);
    if (status != OS_EOK) {
        ERROR("NVMe %u: allocating the %s (%u bytes) failed: %u",
            controller->Device->Base.Id, name, (uint32_t)length, status);
    }
    return status;
}

// Sets the admin and I/O queues up as empty over their memory, and programs
// AQA, ASQ and ACQ. The controller is disabled, so it reads these only once
// it is enabled.
static oserr_t
__ProgramQueues(
    _In_ NvmeController_t* controller)
{
    uint32_t ioDepth;
    oserr_t  status;

    NvmeQueueInitialize(
        &controller->AdminQueue,
        0,
        NVME_ADMIN_QUEUE_DEPTH,
        controller->DoorbellStride,
        DMABufferData(controller->AdminSubmissionMemory),
        DMABufferData(controller->AdminCompletionMemory)
    );

    // CAP.MQES counts from zero and is at least 1, so the depth is at least
    // 2. One entry of the submission queue always stays free, so there is one
    // command slot less than entries.
    ioDepth = NVME_CAP_MQES(controller->Capabilities) + 1U;
    if (ioDepth > NVME_IO_QUEUE_DEPTH_MAXIMUM) {
        ioDepth = NVME_IO_QUEUE_DEPTH_MAXIMUM;
    }
    NvmeQueueInitialize(
        &controller->IoQueue,
        NVME_IO_QUEUE_ID,
        (uint16_t)ioDepth,
        controller->DoorbellStride,
        DMABufferData(controller->IoSubmissionMemory),
        DMABufferData(controller->IoCompletionMemory)
    );
    controller->SlotCount = (uint16_t)(ioDepth - 1U);

    status = __WriteRegister32(controller, NVME_REG_AQA, NVME_AQA(NVME_ADMIN_QUEUE_DEPTH, NVME_ADMIN_QUEUE_DEPTH));
    if (status != OS_EOK) {
        return status;
    }

    status = __WriteRegister64(controller, NVME_REG_ASQ, __DeviceAddress(controller->AdminSubmissionMemory));
    if (status != OS_EOK) {
        return status;
    }
    return __WriteRegister64(controller, NVME_REG_ACQ, __DeviceAddress(controller->AdminCompletionMemory));
}

oserr_t
NvmeControllerSetupAdminQueue(
    _In_ NvmeController_t* controller)
{
    oserr_t status;

    status = DMAOpen(controller->Device->Base.Id, UINT64_MAX, &controller->DmaContext);
    if (status != OS_EOK) {
        // A context that only exists for cleanup can come back with the
        // error. The teardown closes it.
        ERROR("NVMe %u: opening the DMA context failed: %u", controller->Device->Base.Id, status);
        if (controller->DmaContext != NULL) {
            controller->Setup = NvmeSetupDma;
        }
        return status;
    }
    controller->Setup = NvmeSetupDma;

    // Each queue is its own contiguous, page aligned allocation, as ASQ and
    // ACQ need. The Identify buffer is one page, so one PRP entry covers it.
    // From here on the teardown frees whichever buffers exist.
    controller->Setup = NvmeSetupMemory;
    status = __AllocatePage(controller, NVME_ADMIN_QUEUE_DEPTH * sizeof(NvmeCommand_t),
        "admin submission queue", &controller->AdminSubmissionMemory);
    if (status != OS_EOK) {
        return status;
    }
    status = __AllocatePage(controller, NVME_ADMIN_QUEUE_DEPTH * sizeof(NvmeCompletion_t),
        "admin completion queue", &controller->AdminCompletionMemory);
    if (status != OS_EOK) {
        return status;
    }
    status = __AllocatePage(controller, sizeof(NvmeIdentifyController_t), "Identify buffer",
        &controller->IdentifyMemory);
    if (status != OS_EOK) {
        return status;
    }

    // The I/O queues get memory for the largest depth, and every command
    // slot its own PRP list. The PRP lists are one contiguous allocation, so
    // list n starts n KiB into it.
    status = __AllocatePage(controller, NVME_IO_QUEUE_DEPTH_MAXIMUM * sizeof(NvmeCommand_t),
        "I/O submission queue", &controller->IoSubmissionMemory);
    if (status != OS_EOK) {
        return status;
    }
    status = __AllocatePage(controller, NVME_IO_QUEUE_DEPTH_MAXIMUM * sizeof(NvmeCompletion_t),
        "I/O completion queue", &controller->IoCompletionMemory);
    if (status != OS_EOK) {
        return status;
    }
    status = __AllocatePage(controller, NVME_IO_QUEUE_DEPTH_MAXIMUM * NVME_PRP_LIST_SIZE, "PRP lists",
        &controller->PrpListMemory);
    if (status != OS_EOK) {
        return status;
    }

    return __ProgramQueues(controller);
}

oserr_t
NvmeControllerResetQueues(
    _In_ NvmeController_t* controller)
{
    struct DMABuffer* queues[] = {
        controller->AdminSubmissionMemory,
        controller->AdminCompletionMemory,
        controller->IoSubmissionMemory,
        controller->IoCompletionMemory
    };
    size_t i;

    // The controller is disabled, so it no longer uses the queues. Old
    // completion entries must not be taken for new ones, so the memory is
    // cleared before the phase starts at 1 again.
    for (i = 0; i < sizeof(queues) / sizeof(queues[0]); i++) {
        memset(DMABufferData(queues[i]), 0, DMABufferSize(queues[i]));
    }
    return __ProgramQueues(controller);
}

uint32_t
NvmeControllerReadStatus(
    _In_ NvmeController_t* controller)
{
    return __ReadRegister32(controller, NVME_REG_CSTS);
}

oserr_t
NvmeControllerStart(
    _In_ NvmeController_t* controller)
{
    oserr_t status;

    status = DeviceSetStage(controller->Device->Base.Id, DeviceStart);
    if (status != OS_EOK) {
        ERROR("NVMe %u: DeviceStart failed: %u", controller->Device->Base.Id, status);
        return status;
    }
    controller->Setup = NvmeSetupStarted;
    return OS_EOK;
}

oserr_t
NvmeControllerEnable(
    _In_ NvmeController_t* controller)
{
    uint32_t configuration;
    uint32_t status;
    oserr_t  oserr;

    // The settings are written first, with CC.EN still clear, and CC.EN is
    // set in a second write.
    configuration = NVME_CC_CSS_NVM | NVME_CC_MPS_4K | NVME_CC_AMS_ROUND_ROBIN |
        NVME_CC_IOSQES(NVME_SUBMISSION_ENTRY_SHIFT) | NVME_CC_IOCQES(NVME_COMPLETION_ENTRY_SHIFT);
    oserr = __WriteRegister32(controller, NVME_REG_CC, configuration);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // From this write on, the controller may use its queue memory until
    // CSTS.RDY = 0 is seen again.
    controller->Setup = NvmeSetupEnabled;
    oserr = __WriteRegister32(controller, NVME_REG_CC, configuration | NVME_CC_EN);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __WaitForStatus(controller, NVME_CSTS_RDY, NVME_CSTS_RDY, controller->ReadyTimeoutUs,
        __FatalChecked, &status);
    if (oserr == OS_EDEVFAULT) {
        ERROR("NVMe %u: the controller reported a fatal error while it was enabled (CSTS 0x%x)",
            controller->Device->Base.Id, status);
    } else if (oserr != OS_EOK) {
        ERROR("NVMe %u: the controller did not become ready within %u ms (CSTS 0x%x)",
            controller->Device->Base.Id, (uint32_t)(controller->ReadyTimeoutUs / 1000U), status);
    }
    return oserr;
}

oserr_t
NvmeControllerShutdown(
    _In_ NvmeController_t* controller)
{
    uint64_t timeoutUs = NVME_SHUTDOWN_DEFAULT_US;
    uint32_t configuration;
    uint32_t status;
    oserr_t  oserr;

    // Only a ready controller without a fatal error can shut down. Any
    // other one is only disabled.
    status = __ReadRegister32(controller, NVME_REG_CSTS);
    if (!(status & NVME_CSTS_RDY) || (status & NVME_CSTS_CFS)) {
        TRACE("NVMe %u: no shutdown, the controller is not running (CSTS 0x%x)",
            controller->Device->Base.Id, status);
        return OS_EOK;
    }

    if (controller->Identity.ShutdownLatencyUs != 0) {
        timeoutUs = controller->Identity.ShutdownLatencyUs;
    }

    configuration = __ReadRegister32(controller, NVME_REG_CC);
    configuration = (configuration & ~NVME_CC_SHN_MASK) | NVME_CC_SHN_NORMAL;
    oserr = __WriteRegister32(controller, NVME_REG_CC, configuration);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __WaitForStatus(controller, NVME_CSTS_SHST_MASK, NVME_CSTS_SHST_COMPLETE, timeoutUs,
        __FatalIgnored, &status);
    if (oserr != OS_EOK) {
        WARNING("NVMe %u: the shutdown did not complete within %u ms (CSTS 0x%x)",
            controller->Device->Base.Id, (uint32_t)(timeoutUs / 1000U), status);
        return oserr;
    }
    TRACE("NVMe %u: shutdown complete", controller->Device->Base.Id);
    return OS_EOK;
}

static oserr_t
__StopController(
    _In_ NvmeController_t* controller)
{
    oserr_t status;

    // A shutdown that does not complete is only logged. The disable below
    // still stops the controller, and only its result decides about the
    // memory.
    status = NvmeControllerShutdown(controller);
    if (status != OS_EOK) {
        TRACE("NVMe %u: going on with the disable after the shutdown failed: %u",
            controller->Device->Base.Id, status);
    }

    status = NvmeControllerDisable(controller);
    if (status != OS_EOK) {
        NvmeControllerStopUnresponsive(controller);
        return status;
    }
    controller->Setup = NvmeSetupInterrupts;
    return OS_EOK;
}

void
NvmeControllerStopUnresponsive(
    _In_ NvmeController_t* controller)
{
    oserr_t status;

    controller->State = NvmeControllerUnresponsive;
    ERROR("NVMe %u: the controller did not stop, so bus mastering is turned off and its queue memory, PRP lists "
        "and client buffers are kept for good", controller->Device->Base.Id);

    // A device that honours bus mastering off no longer reaches memory. One
    // that does not finds every buffer still allocated.
    status = DeviceSetStage(controller->Device->Base.Id, DeviceStop);
    if (status != OS_EOK) {
        ERROR("NVMe %u: DeviceStop failed: %u", controller->Device->Base.Id, status);
    }
    NvmeRequestFailKept(controller);
    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
}

static oserr_t
__FreeMemory(
    _In_ NvmeController_t* controller)
{
    struct DMABuffer** buffers[] = {
        &controller->PrpListMemory,
        &controller->IoCompletionMemory,
        &controller->IoSubmissionMemory,
        &controller->IdentifyMemory,
        &controller->AdminCompletionMemory,
        &controller->AdminSubmissionMemory
    };
    oserr_t status;
    size_t  i;

    for (i = 0; i < sizeof(buffers) / sizeof(buffers[0]); i++) {
        status = DMAFree(buffers[i]);
        if (status != OS_EOK) {
            ERROR("NVMe %u: freeing queue memory failed: %u", controller->Device->Base.Id, status);
            return status;
        }
    }
    controller->Setup = NvmeSetupDma;
    return OS_EOK;
}

oserr_t
NvmeControllerDestroy(
    _In_ NvmeController_t* controller)
{
    oserr_t status;

    // Memory the controller may still write is never released.
    if (controller->State == NvmeControllerUnresponsive) {
        return OS_ETIMEOUT;
    }

    // Each step returns at once when it has nothing left to do, so a retry
    // after a failure continues with the first step that did not finish.
    // The I/O queues are not deleted with admin commands first. The normal
    // shutdown lets the drive finish and store its cache, and clearing CC.EN
    // deletes every I/O queue. The removal has already ended the admin wait
    // (NvmeControllerRemoving), so the delete commands could not be awaited.
    if (controller->Setup >= NvmeSetupEnabled) {
        status = __StopController(controller);
        if (status != OS_EOK) {
            return status;
        }
    }

    // The controller no longer reads or writes memory, so the buffers of the
    // requests it still had can go back to their clients.
    status = NvmeRequestEndAll(controller, OS_ECANCELLED);
    if (status != OS_EOK) {
        return status;
    }

    if (controller->Setup >= NvmeSetupInterrupts) {
        status = NvmeInterruptDestroy(controller);
        if (status != OS_EOK) {
            return status;
        }
        controller->Setup = NvmeSetupStarted;
    }

    // DeviceStop turns bus mastering off. Asking for it twice changes
    // nothing, so the prepared step below may ask again.
    if (controller->Setup >= NvmeSetupStarted) {
        status = DeviceSetStage(controller->Device->Base.Id, DeviceStop);
        if (status != OS_EOK) {
            ERROR("NVMe %u: DeviceStop failed: %u", controller->Device->Base.Id, status);
            return status;
        }
        controller->Setup = NvmeSetupMemory;
    }

    if (controller->Setup >= NvmeSetupMemory) {
        status = __FreeMemory(controller);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (controller->Setup >= NvmeSetupDma) {
        status = DMAClose(&controller->DmaContext);
        if (status != OS_EOK) {
            ERROR("NVMe %u: closing the DMA context failed: %u", controller->Device->Base.Id, status);
            return status;
        }
        controller->Setup = NvmeSetupRegisters;
    }

    if (controller->Setup >= NvmeSetupRegisters) {
        status = DeviceIoRelease(&controller->Registers);
        if (status != OS_EOK) {
            ERROR("NVMe %u: releasing BAR0 failed: %u", controller->Device->Base.Id, status);
            return status;
        }
        controller->Setup = NvmeSetupPrepared;
    }

    if (controller->Setup >= NvmeSetupPrepared) {
        status = DeviceSetStage(controller->Device->Base.Id, DeviceStop);
        if (status != OS_EOK) {
            ERROR("NVMe %u: DeviceStop failed: %u", controller->Device->Base.Id, status);
            return status;
        }
        controller->Setup = NvmeSetupNone;
    }
    NvmeNamespaceFreeAll(controller);
    return OS_EOK;
}
