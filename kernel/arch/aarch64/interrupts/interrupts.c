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

#include <arch/types.h>
#include <arch/cpu.h>
#include <arm64/layout.h>
#include <arch/interrupts.h>
#include <arch/irqstate.h>
#include <interrupts/controller.h>
#include <interrupts/interrupts.h>
#include <component/cpu.h>
#include <debug.h>
#include <machine.h>
#include <string.h>

#include <arm64/board.h>
#include <arm64/cpu.h>
#include <arm64/gic.h>
#include <arm64/gic-ids.h>
#include <arm64/interrupts.h>
#include <arm64/platform.h>
#include <arm64/timer.h>
#include "gic-table.h"

// Vali interrupt IDs use the low 16 bits.
#define ARM64_INTERRUPT_VECTOR_MASK 0xffffU

static const struct Arm64GicOperations* g_gic;
static Spinlock_t                       g_gicLock;

static oserr_t
__CreateLineController(
    _In_ uuid_t id);

/**
 * @brief Check a device interrupt line.
 *
 * A device interrupt line is the GIC ID of a PPI or an SPI (extended SPIs
 * included). SGIs are never device lines, as the kernel hands those out itself.
 * LPIs (IDs from INTERRUPT_LPI_BASE) are never device lines either. An LPI is
 * a message interrupt, and only a message controller reserves it. The line
 * must also be allowed a handler in the interrupt table, or no handler can
 * ever be called for it. Its table index is the GIC ID.
 *
 * @param line GIC interrupt ID taken from the interrupt descriptor.
 * @return OS_EOK if the line is a valid device line, otherwise OS_EINVALPARAMS.
 */
static oserr_t
__ValidateDeviceLine(
    _In_ int line)
{
    if (line < (int)ARM64_GIC_PPI_BASE || !Arm64GicHasTableSlot((unsigned int)line)) {
        return OS_EINVALPARAMS;
    }

    // Arm64GicHasTableSlot accepts LPIs once they are on, as they reach the
    // handler table on the dispatch path. A driver that named an LPI as its
    // line would take a table slot that the message controller hands out.
    if (line >= INTERRUPT_LPI_BASE) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

oserr_t
Arm64InterruptsInitializeCore(void)
{
    ArchCpuCoreBlock_t* core = CpuCorePlatformBlock(CpuCoreCurrent());
    oserr_t                 status = g_gic->InitializeCore();

    // Enable the timer PPI for this core before timer setup starts, and only
    // mark the CPU ready for IPIs once its GIC interface works. The release
    // store pairs with the acquire load done by the sender.
    if (status == OS_EOK) {
        g_gic->EnablePrivate(g_arm64Platform.TimerInterrupt);
        __atomic_store_n(&core->Gic.Ready, 1, __ATOMIC_RELEASE);
    }
    return status;
}

oserr_t
ArchInterruptInitialize(void)
{
    const struct Arm64GicOperations* driver;
    struct Arm64GicInterruptCounts   counts;
    oserr_t                          status;

    if (g_arm64Platform.Gic.Version == 2) {
        driver = &g_arm64GicV2;
    } else if (g_arm64Platform.Gic.Version == 3) {
        driver = &g_arm64GicV3;
    } else {
        ERROR("ArchInterruptInitialize: unsupported GIC version %u", g_arm64Platform.Gic.Version);
        return OS_ENOTSUPPORTED;
    }

    SpinlockConstruct(&g_gicLock);
    status = driver->Initialize(&counts);
    if (status != OS_EOK) {
        ERROR("ArchInterruptInitialize: GIC v%u initialization failed: %u", g_arm64Platform.Gic.Version, status);
        return status;
    }

    g_gic = driver;

    // Record which IDs may have a handler before this CPU is marked ready, as
    // the interrupt handler checks every interrupt it receives against it.
    status = Arm64GicTableInitialize(&counts);
    if (status != OS_EOK) {
        ERROR("ArchInterruptInitialize: failed to record the GIC interrupt counts: %u", status);
        return status;
    }

    // Register the GIC line controller only after g_gic and the interrupt table
    // are set up, so no line operation can dereference a NULL g_gic. This must
    // run before Arm64BoardInterruptInitialize because board drivers (such as
    // BCM2711 MSI and Broadcom L2) reserve parent SPIs on the GIC.
    status = __CreateLineController(g_arm64Platform.Gic.GicId);
    if (status != OS_EOK) {
        ERROR("ArchInterruptInitialize: failed to create GIC line controller %u: %u",
              g_arm64Platform.Gic.GicId, status);
        return status;
    }

    __atomic_store_n(
        &CpuCorePlatformBlock(
            CpuCoreCurrent()
        )->Gic.Ready,
        1,
        __ATOMIC_RELEASE
    );
    return Arm64BoardInterruptInitialize(g_arm64Platform.Gic.GicId, counts.InterruptCount);
}

oserr_t
ArchInterruptTranslateLine(
    _InOut_ int*          line,
    _InOut_ unsigned int* acpiConform,
    _Out_   uint32_t*     tableIndexOut)
{
    oserr_t status;

    // Firmware gives the GIC ID itself, so no line moves and its flags stay. The
    // table index of a device line is its GIC ID.
    (void)acpiConform;
    status = __ValidateDeviceLine(*line);
    if (status != OS_EOK) {
        return status;
    }
    *tableIndexOut = (uint32_t)*line;
    return OS_EOK;
}

void
ArchInterruptGetSoftwareRange(
    _Out_ uint32_t* firstIndexOut,
    _Out_ uint32_t* countOut)
{
    *firstIndexOut = ARM64_GIC_ALLOCATABLE_SGI_BASE;
    *countOut = ARM64_GIC_ALLOCATABLE_SGI_COUNT;
}

oserr_t
ArchInterruptValidateFixedLine(
    _In_ int line)
{
    // Fixed device lines are GIC shared peripheral interrupts (SPIs), classic
    // or extended. SGIs and PPIs belong to a single CPU. Whether this GIC has
    // the line is checked by ArchInterruptTranslateLine.
    if (line < 0 || !Arm64GicIsSpiId((uint32_t)line)) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

oserr_t
Arm64GicConfigureLine(
    _In_ const InterruptControllerResource_t* interrupt,
    _In_ int                                  enable)
{
    oserr_t status;

    // Only program GIC IDs that ArchInterruptTranslateLine accepts. The GIC
    // drivers turn the ID into register offsets, and an SGI or an ID that the GIC
    // does not have would change registers of something else. Both callers
    // have checked their IDs before: a line of the GIC when it was reserved, and
    // the IDs of the MIP controller when mip-firmware.c read them from the device
    // tree. So this refuses only a kernel bug, and it is the one place that does.
    status = __ValidateDeviceLine(interrupt->Line);
    if (status != OS_EOK) {
        return status;
    }

    // A trigger register is shared by several interrupts, so the read/modify/write
    // is done under a lock. IRQs are disabled while we hold it, so a local IRQ
    // never ends up waiting on the lock.
    SpinlockAcquireIrq(&g_gicLock);
    status = g_gic->Configure(interrupt, enable);
    SpinlockReleaseIrq(&g_gicLock);
    return status;
}

// SetEnabled of the GIC line controller. The GIC has one set of registers, which
// g_gic knows, so its operations use no context.
static oserr_t
__GicSetEnabled(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    (void)context;
    return Arm64GicConfigureLine(resource, enable);
}

static oserr_t
__GicCheckOneShot(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource)
{
    // A one-shot line must be an SPI, classic or extended. A PPI is private to
    // one CPU, and an unmask from the acknowledge would reach the redistributor
    // of the calling CPU, which may be another one. ArchInterruptTranslateLine
    // has checked that this GIC has the line.
    // The trigger is the one Configure programs: level only with
    // INTERRUPT_ACPICONFORM_TRIGGERMODE. An edge that arrives while masked
    // needs no hold, and no user needs it (O7).
    (void)context;
    if (!Arm64GicIsSpiId((uint32_t)resource->Line)) {
        return OS_ENOTSUPPORTED;
    }

    if (!(resource->AcpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE)) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static void
__GicMask(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource)
{
    oserr_t status;

    // The same lock as Arm64GicConfigureLine, so a mask from interrupt context
    // never runs in the middle of a trigger change on another CPU.
    (void)context;
    SpinlockAcquireIrq(&g_gicLock);
    status = g_gic->Mask((unsigned int)resource->Line);
    SpinlockReleaseIrq(&g_gicLock);
    if (status != OS_EOK) {
        ERROR("__GicMask: masking GIC line %d failed: %u", resource->Line, status);
    }
}

static void
__GicUnmask(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource)
{
    oserr_t status;

    (void)context;
    SpinlockAcquireIrq(&g_gicLock);
    status = g_gic->Unmask((unsigned int)resource->Line);
    SpinlockReleaseIrq(&g_gicLock);
    if (status != OS_EOK) {
        ERROR("__GicUnmask: unmasking GIC line %d failed: %u", resource->Line, status);
    }
}

// Resolve and Release stay NULL. ArchInterruptTranslateLine gives the table slot,
// firmware names a line by its GIC ID, and nothing is kept for a reservation.
static const struct InterruptLineOperations g_gicLineOperations = {
    .SetEnabled   = __GicSetEnabled,
    .CheckOneShot = __GicCheckOneShot,
    .Mask         = __GicMask,
    .Unmask       = __GicUnmask
};

static oserr_t
__CreateLineController(
    _In_ uuid_t id)
{
    return InterruptControllerCreate(
        id,
        0,
        ARM64_GIC_LINE_COUNT,
        &g_gicLineOperations,
        NULL
    );
}

Context_t*
Arm64HandleInterrupt(
    _In_ Context_t* context)
{
    struct Arm64CpuLocal* local = &g_arm64CpuLocals[ArchProcessorCoreId()];
    uint32_t              token;
    uint32_t              line;

    // Reading IAR marks the highest-priority eligible interrupt active on this
    // CPU. Read it once and save the token, as we must return that same token
    // when the handler finishes.
    token = g_gic->Acknowledge();

    // Only GICv2 has sender bits in the token. GICv3 returns the full interrupt
    // ID, and masking that to 10 bits would make an LPI look like some other
    // device interrupt.
    line = g_gic->Decode(token);
    if (line >= ARM64_GIC_SPECIAL_ID_BASE && line <= ARM64_GIC_SPECIAL_ID_LAST) {
        return context;
    }

    // The table index of a GIC interrupt is its ID. An ID that may not have a
    // handler, such as one the GIC did not report or an LPI past the block
    // the GIC backend reported, never reaches the handler table.
    if (!Arm64GicHasTableSlot(line)) {
        // The interrupt became active when IAR was read, even though we cannot
        // handle the ID. Complete it before reporting the error.
        __asm__ volatile("dsb sy" ::: "memory");
        g_gic->Complete(token);
        FATAL(FATAL_SCOPE_KERNEL, "Unsupported GIC interrupt %u", line);
        return context;
    }

    // Save the full token on the receiving CPU so ArchInterruptAcknowledge can
    // return it unchanged to EOIR, including the sender bits for software
    // interrupts. IRQ nesting is disabled in this port, so another handler
    // cannot replace this CPU's token before the current one is completed.
    local->InterruptToken = token;

    // The shared kernel calls the scheduler interrupt INTERRUPT_SCHEDULER. On ARM
    // this is an SGI, handled here without going through the device-handler list.
    // The physical timer has its own registered handler.
    if (line == INTERRUPT_SCHEDULER) {
        // Register the interrupted context before scheduling, so the scheduler
        // can save the outgoing thread and choose a different context to resume.
        CpuCoreEnterInterrupt(context);

        // Account time already spent running and update the next timer deadline.
        // Zero selects request-driven scheduling rather than timer preemption.
        Arm64TimerAdvance(0);

        // Complete the GIC interrupt even if scheduling selected another
        // thread. EOIR must receive the saved token before that thread resumes.
        ArchInterruptAcknowledge(INTERRUPT_SCHEDULER);

        // Finish interrupt bookkeeping and return the selected context, which
        // need not belong to the thread that received this scheduling request.
        return CpuCoreExitInterrupt(context);
    }

    // The shared dispatcher handles the remaining IDs, including the physical
    // timer. It records the context, runs the handlers and calls
    // ArchInterruptAcknowledge, so we must not repeat those steps here.
    return InterruptHandle(context, line);
}

void
ArchInterruptAcknowledge(
    _In_ uint32_t tableIndex)
{
    struct Arm64CpuLocal* local = &g_arm64CpuLocals[ArchProcessorCoreId()];

    // The table index is the GIC ID without the sender bits. The GIC needs the
    // saved IAR token instead, which has the sending CPU for GICv2 SGIs. IRQs
    // cannot nest here, so the token is still current. Complete it even if no
    // registered handler handled the interrupt.
    (void)tableIndex;

    // Finish the handler's earlier memory and device-register writes before
    // telling the interrupt controller that handling is complete. A level-
    // triggered device must have its request cleared by the handler, as writing
    // EOIR does not clear the device's interrupt-status register.
    __asm__ volatile("dsb sy" ::: "memory");

    // Return the full token to EOIR. With the combined EOI mode used here, this
    // drops the running priority and clears the active state. A pending request
    // can then be delivered again once priority and CPU IRQ masking allow it.
    g_gic->Complete(local->InterruptToken);

    // Complete the EOIR write before returning to exception exit, which may
    // resume the interrupted thread or a different thread chosen by scheduling.
    __asm__ volatile("dsb sy" ::: "memory");
}

irqstate_t
ArchIrqStateSave(void)
{
    uint64_t state;

    __asm__ volatile("mrs %0, daif" : "=r"(state));
    return state;
}

irqstate_t
ArchIrqStateDisable(void)
{
    irqstate_t state = ArchIrqStateSave();

    // DAIFSet immediate bit one masks IRQs without masking other exceptions.
    __asm__ volatile("msr daifset, %0" :: "i"(ARM64_DAIF_IRQ) : "memory");
    return state;
}

irqstate_t
ArchIrqStateEnable(void)
{
    irqstate_t state = ArchIrqStateSave();

    // DAIFClr immediate bit one unmasks IRQs only.
    __asm__ volatile("msr daifclr, %0" :: "i"(ARM64_DAIF_IRQ) : "memory");
    return state;
}

irqstate_t
ArchIrqStateRestore(
    _In_ irqstate_t state)
{
    // The saved value is the whole DAIF register, but only the IRQ bit is put
    // back. ArchIrqStateDisable and ArchIrqStateEnable never change the masks of the
    // other exceptions, so the current ones stay.
    if (state & ARM64_DAIF_IRQ_MASK) {
        return ArchIrqStateDisable();
    }
    return ArchIrqStateEnable();
}

int
ArchIrqStateIsDisabled(void)
{
    return (ArchIrqStateSave() & ARM64_DAIF_IRQ_MASK) != 0;
}

oserr_t
ArchProcessorSendInterrupt(
    _In_ uuid_t coreId,
    _In_ uuid_t interruptId)
{
    SystemCpuCore_t* core;
    unsigned int     line = interruptId & ARM64_INTERRUPT_VECTOR_MASK;

    if (coreId >= ARM64_CPU_COUNT || line >= ARM64_GIC_PPI_BASE) {
        return OS_EINVALPARAMS;
    }
    
    core = GetProcessorCore(coreId);
    if (!core || !__atomic_load_n(&CpuCorePlatformBlock(core)->Gic.Ready, __ATOMIC_ACQUIRE)) {
        return OS_ENOENT;
    }
    
    // Publish shared stores before the SGI makes the target CPU observe them.
    __asm__ volatile("dsb ishst" ::: "memory");
    return g_gic->Send(CpuCorePlatformBlock(core), line);
}
