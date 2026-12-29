/**
 * MollenOS
 *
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
 * Broadcom L2 interrupt controllers
 * - Starts each controller, runs the handlers of its lines from the parent
 *   interrupt, and masks and unmasks single lines for the interrupt core.
 */

#include <interrupts/controller.h>
#include <os/types/interrupt.h>
#include <os/volatile.h>
#include <heap.h>
#include <interrupts/interrupts.h>
#include <spinlock.h>
#include <debug.h>
#include <string.h>

#include "brcm-l2.h"
#include <arm64/layout.h>
#include <arm64/memory.h>

// Marks a register that a layout does not have.
#define __BRCM_L2_NO_REGISTER UINT32_MAX

// The parent handler logs this many parent interrupts that found no pending
// line, per controller. Later ones are counted but not logged, so a noisy
// line can't flood the log.
#define __BRCM_L2_EMPTY_LOG_LIMIT 8U

// Byte offsets of one register layout. The status register is at
// BRCM_L2_STATUS in both. Length is the number of bytes to map.
struct __BrcmL2Registers {
    const char* Name;
    uint32_t    Clear;
    uint32_t    MaskStatus;
    uint32_t    MaskSet;
    uint32_t    MaskClear;
    uint32_t    Length;
};

static const struct __BrcmL2Registers g_brcmL2Layouts[] = {
    [Arm64BrcmL2LayoutEdge] = {
        .Name = "edge",
        .Clear = BRCM_L2_EDGE_CLEAR,
        .MaskStatus = BRCM_L2_EDGE_MASK_STATUS,
        .MaskSet = BRCM_L2_EDGE_MASK_SET,
        .MaskClear = BRCM_L2_EDGE_MASK_CLEAR,
        .Length = BRCM_L2_EDGE_LENGTH
    },
    [Arm64BrcmL2LayoutLevel] = {
        .Name = "level",
        .Clear = __BRCM_L2_NO_REGISTER,
        .MaskStatus = BRCM_L2_LEVEL_MASK_STATUS,
        .MaskSet = BRCM_L2_LEVEL_MASK_SET,
        .MaskClear = BRCM_L2_LEVEL_MASK_CLEAR,
        .Length = BRCM_L2_LEVEL_LENGTH
    }
};

static const char* const g_brcmL2FlowNames[] = {
    [Arm64BrcmL2FlowEdge] = "edge",
    [Arm64BrcmL2FlowLevel] = "level"
};

/**
 * @brief One started L2 controller. It lives until shutdown.
 */
struct __BrcmL2Controller {
    uintptr_t                       Registers;
    const struct __BrcmL2Registers* Layout;
    enum Arm64BrcmL2Flow            Flow;
    uint32_t                        Phandle;
    uint32_t                        ParentInterrupt;
    uuid_t                          ParentId;
    // Table slot of line 0, which is also its system line. Line n uses
    // FirstSlot + n.
    uint32_t                        FirstSlot;
    // One bit per line the controller has, read from mask status after the
    // start masked every line. A line the block does not have reads 0 there
    // and ignores writes. Set once at start, then only read.
    uint32_t                        PresentLines;
    // Makes a change of EnabledLines and the matching mask write one step,
    // and the check and unmask after a handler of the level flow another.
    // Without it, a disable on another CPU could be undone by that unmask.
    Spinlock_t                      Lock;
    // One bit per line that the interrupt core has enabled. Held by Lock.
    uint32_t                        EnabledLines;
    // Number of parent interrupts that found no pending line.
    _Atomic(uint32_t)               EmptyInterrupts;
};

static uint32_t
__BrcmL2Read(
    _In_ struct __BrcmL2Controller* controller,
    _In_ uint32_t                   offset)
{
    uint32_t value;

    // Read the device, not a cached compiler copy, and order the read before
    // later memory accesses that depend on its result.
    ReadVolatileMemory((const volatile void*)(controller->Registers + offset), &value, sizeof(value));
    mb();
    return value;
}

static void
__BrcmL2Write(
    _In_ struct __BrcmL2Controller* controller,
    _In_ uint32_t                   offset,
    _In_ uint32_t                   value)
{
    // Order device writes before later memory accesses. A mask or clear must
    // reach the controller before the handlers of the line run.
    WriteVolatileMemory((volatile void*)(controller->Registers + offset), &value, sizeof(value));
    mb();
}

// Edge flow: end the pending state, then run the handlers. A new request
// that arrives while they run sets the bit again and is not lost. Only the
// edge layout uses this flow, and it has a clear register.
static void
__BrcmL2RunEdge(
    _In_ struct __BrcmL2Controller* controller,
    _In_ uint32_t                   line)
{
    __BrcmL2Write(controller, controller->Layout->Clear, 1U << line);
    InterruptHandleDirect(controller->FirstSlot + line);
}

// Level flow: mask the line so it can't raise the parent again while its
// handlers silence the device, and clear it when the layout has a clear
// register. Unmask it afterwards only if it is still enabled.
static void
__BrcmL2RunLevel(
    _In_ struct __BrcmL2Controller* controller,
    _In_ uint32_t                   line)
{
    uint32_t bit = 1U << line;

    __BrcmL2Write(controller, controller->Layout->MaskSet, bit);
    if (controller->Layout->Clear != __BRCM_L2_NO_REGISTER) {
        __BrcmL2Write(controller, controller->Layout->Clear, bit);
    }

    // Never hold the lock while handlers run. A handler may disable a line,
    // which calls __BrcmL2SetEnabled and takes it.
    InterruptHandleDirect(controller->FirstSlot + line);

    SpinlockAcquireIrq(&controller->Lock);
    if (controller->EnabledLines & bit) {
        __BrcmL2Write(controller, controller->Layout->MaskClear, bit);
    }
    SpinlockReleaseIrq(&controller->Lock);
}

// Logs a parent interrupt that found no pending line, up to
// __BRCM_L2_EMPTY_LOG_LIMIT times per controller.
static void
__BrcmL2ReportEmpty(
    _In_ struct __BrcmL2Controller* controller,
    _In_ uint32_t                   status,
    _In_ uint32_t                   mask)
{
    uint32_t count = atomic_fetch_add(&controller->EmptyInterrupts, 1) + 1;

    if (count > __BRCM_L2_EMPTY_LOG_LIMIT) {
        return;
    }

    WARNING("BRCM L2 %u: parent interrupt %u found no pending line (status 0x%08x, mask status 0x%08x)%s",
            controller->Phandle, controller->ParentInterrupt, status, mask,
            count == __BRCM_L2_EMPTY_LOG_LIMIT ? ", later ones are not logged" : "");
}

static irqstatus_t
__BrcmL2Interrupt(
    _In_ InterruptFunctionTable_t* functions,
    _In_ void*                     context)
{
    struct __BrcmL2Controller* controller = context;
    uint32_t                   status;
    uint32_t                   mask;
    uint32_t                   pending;
    uint32_t                   line;

    (void)functions;

    // A masked line can still be pending. Leave it alone until its owner
    // enables it again. A line the controller does not have reads 0 in mask
    // status, so it would look unmasked. It can't be reserved and has no
    // handler, so a status bit for it is dropped here.
    status = __BrcmL2Read(controller, BRCM_L2_STATUS);
    mask = __BrcmL2Read(controller, controller->Layout->MaskStatus);
    pending = status & ~mask & controller->PresentLines;
    if (pending == 0) {
        __BrcmL2ReportEmpty(controller, status, mask);
        return IRQSTATUS_NOT_HANDLED;
    }

    // Run each pending line once, lowest first, as Linux does. Do not read
    // the status again here: a busy device could keep the CPU in this loop.
    // A level parent stays asserted for lines that are still pending. Whether
    // the rising-edge parent of the Pi 4 raises a new edge for them is not
    // known (docs/brcm-l2-interrupts-design.md, section 6.4).
    for (line = 0; line < BRCM_L2_LINE_COUNT; line++) {
        if (!(pending & (1U << line))) {
            continue;
        }

        if (controller->Flow == Arm64BrcmL2FlowEdge) {
            __BrcmL2RunEdge(controller, line);
        } else {
            __BrcmL2RunLevel(controller, line);
        }
    }
    return IRQSTATUS_HANDLED;
}

static oserr_t
__BrcmL2Resolve(
    _In_  void*   context,
    _In_  int     controllerLine,
    _Out_ uuid_t* tableIndexOut)
{
    struct __BrcmL2Controller* controller = context;

    if (controllerLine < 0 || controllerLine >= (int)BRCM_L2_LINE_COUNT) {
        ERROR("BRCM L2 %u: line %d does not exist", controller->Phandle, controllerLine);
        return OS_EINVALPARAMS;
    }

    // A driver's request for a line reaches the controller here first. A
    // line the controller does not have can't be masked, so it is refused
    // before it gets a slot. Enable and release only see lines that passed.
    if (!(controller->PresentLines & (1U << controllerLine))) {
        ERROR("BRCM L2 %u: line %d is not one of the controller's lines (lines 0x%08x)",
              controller->Phandle, controllerLine, controller->PresentLines);
        return OS_EINVALPARAMS;
    }

    *tableIndexOut = controller->FirstSlot + (uint32_t)controllerLine;
    return OS_EOK;
}

static oserr_t
__BrcmL2SetEnabled(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    struct __BrcmL2Controller* controller = context;
    int                        line = resource->ControllerLine;
    uint32_t                   bit;

    if (line < 0 || line >= (int)BRCM_L2_LINE_COUNT) {
        ERROR("BRCM L2 %u: line %d does not exist", controller->Phandle, line);
        return OS_EINVALPARAMS;
    }
    bit = 1U << line;

    // The interrupt core calls this with interrupts off while it holds its
    // dispatch lock. This lock is always taken after that one, and the
    // parent handler takes only this one, so the order is the same
    // everywhere. A pending line stays pending across disable and enable.
    SpinlockAcquireIrq(&controller->Lock);
    if (enable) {
        controller->EnabledLines |= bit;
        __BrcmL2Write(controller, controller->Layout->MaskClear, bit);
    } else {
        controller->EnabledLines &= ~bit;
        __BrcmL2Write(controller, controller->Layout->MaskSet, bit);
    }
    SpinlockReleaseIrq(&controller->Lock);
    return OS_EOK;
}

static oserr_t
__BrcmL2Release(
    _In_ void*                                context,
    _In_ const InterruptControllerResource_t* resource)
{
    struct __BrcmL2Controller* controller = context;
    int                        line = resource->ControllerLine;

    // The line is masked already. A request still latched in the status is
    // kept, as Linux keeps it when a handler is freed. Nothing else is held
    // per line.
    if (line < 0 || line >= (int)BRCM_L2_LINE_COUNT) {
        ERROR("BRCM L2 %u: line %d does not exist", controller->Phandle, line);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// CheckOneShot, Mask and Unmask stay NULL, so a line can't be a one-shot line.
// Resolve is set, so a device tree counts the lines from 0.
static const struct InterruptLineOperations g_brcmL2Operations = {
    .Resolve = __BrcmL2Resolve,
    .SetEnabled = __BrcmL2SetEnabled,
    .Release = __BrcmL2Release
};

// Counts the set bits of a line set. Used for the start line only.
static uint32_t
__BrcmL2CountLines(
    _In_ uint32_t lines)
{
    uint32_t count = 0;

    while (lines != 0) {
        lines &= lines - 1;
        count++;
    }
    return count;
}

// Masks every line, clears the pending ones, and reads mask status back to
// learn which lines the controller has (PresentLines). Returns the mask
// status found before, which is what the firmware left.
static oserr_t
__BrcmL2MaskAll(
    _In_  struct __BrcmL2Controller* controller,
    _In_  const char*                name,
    _Out_ uint32_t*                  firmwareMaskOut)
{
    uint32_t mask;

    *firmwareMaskOut = __BrcmL2Read(controller, controller->Layout->MaskStatus);

    // Mask first, then clear, as Linux does. No line has an owner yet, so a
    // request the firmware left must not reach a later driver.
    __BrcmL2Write(controller, controller->Layout->MaskSet, BRCM_L2_ALL_LINES);
    if (controller->Layout->Clear != __BRCM_L2_NO_REGISTER) {
        __BrcmL2Write(controller, controller->Layout->Clear, BRCM_L2_ALL_LINES);
    }

    // Not every controller has 32 lines. A line the block does not have
    // reads 0 in mask status and ignores the write, so the read now shows
    // the lines it has, and each of them is masked. The boards of
    // 2026-12-19 read 0xfff, 0xffff, 0x7fffff, 0xf, 0x3 and 0xffffffff.
    // Linux reads nothing back. The read stays as a check that the block
    // answers: when no line took the mask, this is not the block the tree
    // names or the writes do not land, and the parent must not be enabled.
    mask = __BrcmL2Read(controller, controller->Layout->MaskStatus);
    if (mask == 0) {
        WARNING("BRCM L2 %s: refused, no line reads masked after masking every line (mask status 0x%08x before)",
                name, *firmwareMaskOut);
        return OS_EUNKNOWN;
    }
    controller->PresentLines = mask;
    return OS_EOK;
}

// Steps, in this order:
// 1. Map the registers, mask every line and clear the pending ones.
// 2. Reserve the parent as a kernel interrupt that no one else may share,
//    with the trigger from the tree, and bind the parent handler.
// 3. Enable the parent. Every line is masked, so nothing runs yet.
// 4. Register the line controller. From then on drivers can reserve its lines,
//    and each enable unmasks one line.
static oserr_t
__BrcmL2Start(
    _In_ const struct Arm64BrcmL2Description* description,
    _In_ uint32_t                             firstSlot)
{
    struct __BrcmL2Controller* controller;
    InterruptDescriptor_t      parent = { 0 };
    uint32_t                   firmwareMask;
    oserr_t                    status;
    oserr_t                    undoStatus;

    controller = kmalloc(sizeof(*controller));
    if (controller == NULL) {
        ERROR("BRCM L2 %s: refused, out of memory", description->Node->Name);
        return OS_EOOM;
    }

    memset(controller, 0, sizeof(struct __BrcmL2Controller));
    SpinlockConstruct(&controller->Lock);
    controller->Layout = &g_brcmL2Layouts[description->Layout];
    controller->Flow = description->Flow;
    controller->Phandle = description->Phandle;
    controller->ParentInterrupt = description->ParentInterrupt;
    controller->ParentId = UUID_INVALID;
    controller->FirstSlot = firstSlot;

    // Mappings of device registers are never removed, also not when the
    // controller is refused below.
    controller->Registers = Arm64MapDevice(description->RegisterBase, controller->Layout->Length);
    if (!controller->Registers) {
        ERROR("BRCM L2 %s: refused, registers at 0x%llx can't be mapped",
              description->Node->Name, description->RegisterBase);
        status = OS_EOOM;
        goto fail;
    }

    status = __BrcmL2MaskAll(controller, description->Node->Name, &firmwareMask);
    if (status != OS_EOK) {
        goto fail;
    }

    parent.Line = (int)description->ParentInterrupt;
    parent.Pin = INTERRUPT_NONE;
    parent.Vectors[0] = INTERRUPT_NONE;
    parent.AcpiConform = description->ParentFlags;
    parent.Context = controller;
    parent.ResourceTable.Handler = __BrcmL2Interrupt;

    status = InterruptReserve(&parent, INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE, &controller->ParentId);
    if (status != OS_EOK) {
        ERROR("BRCM L2 %s: refused, parent interrupt %u can't be reserved: %u",
              description->Node->Name, description->ParentInterrupt, status);
        goto fail;
    }

    status = InterruptBind(controller->ParentId, &parent.ResourceTable, NULL);
    if (status != OS_EOK) {
        ERROR("BRCM L2 %s: refused, parent interrupt %u can't be bound: %u",
              description->Node->Name, description->ParentInterrupt, status);
        goto unregister;
    }

    status = InterruptSetEnabled(controller->ParentId, 1);
    if (status != OS_EOK) {
        ERROR("BRCM L2 %s: refused, parent interrupt %u can't be enabled: %u",
              description->Node->Name, description->ParentInterrupt, status);
        goto unregister;
    }

    status = InterruptControllerCreate(
        description->Phandle,
        (int)firstSlot,
        (int)BRCM_L2_LINE_COUNT,
        &g_brcmL2Operations,
        controller
    );
    if (status != OS_EOK) {
        ERROR("BRCM L2 %s: refused, the line controller can't be registered: %u",
              description->Node->Name, status);
        goto disable;
    }

    DEBUG("BRCM L2 %s: started, phandle %u, address 0x%llx, parent interrupt %u (%s), layout %s, flow %s, "
          "first slot %u, lines 0x%08x (%u), mask status at start 0x%08x",
          description->Node->Name, description->Phandle, description->RegisterBase,
          description->ParentInterrupt,
          (description->ParentFlags & INTERRUPT_ACPICONFORM_TRIGGERMODE) ? "level high" : "rising edge",
          controller->Layout->Name, g_brcmL2FlowNames[controller->Flow], firstSlot,
          controller->PresentLines, __BrcmL2CountLines(controller->PresentLines), firmwareMask);
    return OS_EOK;

disable:
    // Every line is still masked, so the parent handler can only have found
    // nothing pending. Disabling waits for a handler that is still running.
    undoStatus = InterruptSetEnabled(controller->ParentId, 0);
    if (undoStatus != OS_EOK) {
        // The handler may still run, so its context must stay.
        ERROR("BRCM L2 %s: parent interrupt %u can't be disabled again: %u",
              description->Node->Name, description->ParentInterrupt, undoStatus);
        return status;
    }

unregister:
    undoStatus = InterruptUnregister(controller->ParentId);
    if (undoStatus != OS_EOK) {
        // The reservation still points at the context, so it must stay.
        ERROR("BRCM L2 %s: parent interrupt %u can't be unregistered: %u",
              description->Node->Name, description->ParentInterrupt, undoStatus);
        return status;
    }

fail:
    kfree(controller);
    return status;
}

void
Arm64BrcmL2Initialize(
    _In_ const DeviceTree_t* tree,
    _In_ uint32_t            gicId,
    _In_ uint32_t            interruptCount)
{
    struct Arm64BrcmL2Description description;
    const DeviceTreeNode_t*       node;
    const DeviceTreeNode_t*       gic;
    uint32_t                      started = 0;
    oserr_t                       status;

    gic = DeviceTreeFindPhandle(tree, gicId);
    if (gic == NULL) {
        ERROR("Arm64BrcmL2Initialize: the GIC node %u is not in the device tree", gicId);
        return;
    }

    for (node = tree->Nodes; node != NULL; node = node->NextNode) {
        // OS_ENOENT is a node that is not an enabled L2 controller. The
        // reader logged every other failure.
        status = Arm64BrcmL2ReadNode(tree, node, gic, interruptCount, &description);
        if (status != OS_EOK) {
            continue;
        }

        if (started == BRCM_L2_CONTROLLER_COUNT) {
            WARNING("BRCM L2 %s: refused, all %u controller slots are in use",
                    node->Name, BRCM_L2_CONTROLLER_COUNT);
            continue;
        }

        // A refused controller gives its slots to the next one. __BrcmL2Start
        // logged why it was refused.
        status = __BrcmL2Start(&description, INTERRUPT_CASCADE_BASE + started * BRCM_L2_LINE_COUNT);
        if (status == OS_EOK) {
            started++;
        }
    }
}
