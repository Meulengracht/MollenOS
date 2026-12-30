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
 * SDHCI engine, interrupt registration, the fast handler, the deferred path
 * and polled status. See interrupt.h for how the two completion paths share
 * one completion logic, for the fence that separates two requests, and for
 * the wait for running handlers that the fence and the deadline check share.
 *
 * Logging: each failure is logged once, where it is detected, with the
 * device ID. The fast handler cannot log. It counts its failures, and the
 * deferred path reports them.
 */

#define __TRACE
#include <os/barrier.h>
#include <ddk/time.h>
#include <os/syslog.h>

#include "access.h"
#include "board.h"
#include "controller.h"
#include "event.h"
#include "interrupt.h"
#include "registers.h"
#include "worker.h"

// The fast handler finds its resources at these indices of its table.
#define __REGISTERS_IO_INDEX  0
#define __SHARED_MEMORY_INDEX 0

// Saved bits that belong to a watch and not to the request that runs: card
// detect (event.h) and the re-tuning event (tuning.h). SDHCIInterruptTake
// leaves them in Pending, and only their own take functions remove them.
#define __WATCH_BITS (SDHCI_INT_CARD_DETECT | SDHCI_INT_RETUNING)

DDK_IRQ_HANDLER
irqstatus_t
SDHCIFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ void*                     context)
{
    InterruptResourceTable_t* resources = context;
    SDHCIInterruptShared_t*   shared;
    DeviceIo_t*               registers;
    uint32_t                  status;
    uint32_t                  signal;
    oserr_t                   signalStatus;
    unsigned int              failures = 0;

    // This handler runs in kernel interrupt context. It can reach only its
    // registered resources and the function table, so it uses no driver
    // globals, no library calls and no string literals. The atomic
    // operations compile to inline instructions: AArch64 builds pass
    // -mno-outline-atomics (cmake/aarch64PlatformConfig.cmake). Without that
    // flag the compiler may turn them into calls to library helpers.
    registers = INTERRUPT_IOSPACE(resources, __REGISTERS_IO_INDEX);
    shared = (SDHCIInterruptShared_t*)INTERRUPT_RESOURCE(resources, __SHARED_MEMORY_INDEX);

    // Count this call before reading the signal enable register. The fence
    // clears that register first and then waits for the count to reach zero,
    // so a call that still saw signals on has saved its bits before the
    // fence discards them. The barrier keeps the count ahead of the read.
    atomic_fetch_add(&shared->Running, 1);
    mb();

    // Only bits that may raise the line count. On a shared line, or while
    // the worker polls, the signal enable register is zero and this call
    // takes nothing and writes nothing.
    status = (uint32_t)interruptTable->ReadIoSpace(registers, SDHCI_INTERRUPT_SIGNAL, sizeof(uint32_t));
    status &= (uint32_t)interruptTable->ReadIoSpace(registers, SDHCI_INTERRUPT_STATUS, sizeof(uint32_t));
    if (status == 0) {
        atomic_fetch_sub(&shared->Running, 1);
        return IRQSTATUS_NOT_HANDLED;
    }

    // Acknowledge exactly the observed bits in one write. A bit that is set
    // after the read stays latched and raises the line again. The write comes
    // before the save into Pending on purpose. Saved first, the bits could be
    // taken by the worker, which then writes the next command, and this write
    // would clear that command's bit. Until the save below, the bits are in
    // neither place, and only Running shows it (SDHCIInterruptWaitForHandlers).
    if (interruptTable->WriteIoSpace(registers, SDHCI_INTERRUPT_STATUS, status, sizeof(uint32_t)) != OS_EOK) {
        failures++;
    }

    // A guard against a re-tuning event bit that stays set. Linux never
    // writes this bit to clear it (sdhci_irq leaves SDHCI_INT_RETUNE out of
    // both of its status writes), which suggests that the host keeps it set
    // until the next tuning, so the write above may not clear it. Nobody has
    // checked on a board whether it does. The bit goes out of the signal
    // enable register here, so the line cannot fire again and again before
    // the worker takes the bit and ends the watch. The register is read
    // again right before the write, so a worker write before that read is
    // kept. A worker write that lands between this read and the write is
    // undone, but the worker writes the register again with every arm and
    // disarm and when it ends the watch, which puts its value back.
    if ((status & SDHCI_INT_RETUNING) != 0) {
        signal = (uint32_t)interruptTable->ReadIoSpace(registers, SDHCI_INTERRUPT_SIGNAL, sizeof(uint32_t));
        if (interruptTable->WriteIoSpace(registers, SDHCI_INTERRUPT_SIGNAL, signal & ~SDHCI_INT_RETUNING,
                sizeof(uint32_t)) != OS_EOK) {
            failures++;
        }
    }

    // The kernel's EventSignal returns OS_EINCOMPLETE when it raised the
    // event counter, and OS_EOK when the counter was already raised and the
    // signal merged with the earlier one. Both mean the event is signalled.
    atomic_fetch_or(&shared->Pending, status);
    signalStatus = interruptTable->EventSignal(resources->HandleResource);
    if (signalStatus != OS_EOK && signalStatus != OS_EINCOMPLETE) {
        failures++;
    }

    if (failures != 0) {
        atomic_fetch_add(&shared->Failures, failures);
    }

    // The bits are in Pending before the count drops, see the fence and the
    // deadline check in request.c.
    atomic_fetch_sub(&shared->Running, 1);
    return IRQSTATUS_HANDLED;
}

void
SDHCIInterruptDeferred(
    _In_ SDHCIController_t* controller)
{
    SDHCIInterrupt_t* interrupt = &controller->Interrupt;
    uint32_t          failures;

    // The saved bits stay in Pending for the worker, see interrupt.h.
    failures = atomic_exchange(&interrupt->Shared.Failures, 0);
    if (failures != 0) {
        WARNING("SDHCI %u: %u register writes or event signals failed in the fast interrupt handler",
            controller->Device->Id, failures);
    }
    SDHCIWorkerWake(controller);
}

static uint32_t
__RequestBits(
    _In_ SDHCIController_t* controller)
{
    // The status bits the request that runs can raise, see interrupt.h.
    if (controller->Interrupt.Mode == SDHCIInterruptModeTuning) {
        return SDHCI_INT_TUNING_BLOCK;
    }
    return SDHCI_INT_HANDLED;
}

static uint32_t
__WatchedSignalBits(
    _In_ SDHCIController_t* controller)
{
    // The watched card detect bit, and the re-tuning event while it is
    // watched, stay in the signal enable register, except while tuning
    // runs. The host latches no card change then.
    if (controller->Interrupt.Mode == SDHCIInterruptModeTuning) {
        return 0;
    }
    return controller->Interrupt.Masks.SignalEnable;
}

uint32_t
SDHCIInterruptTake(
    _In_ SDHCIController_t* controller)
{
    uint32_t saved;

    // The AND keeps the watch bits in place and returns what was there
    // before, in one atomic step. So each saved bit is taken by exactly one
    // call.
    saved = atomic_fetch_and(&controller->Interrupt.Shared.Pending, __WATCH_BITS);
    return saved & ~__WATCH_BITS;
}

uint32_t
SDHCIInterruptTakeCardBits(
    _In_ SDHCIController_t* controller)
{
    uint32_t saved;

    // The same as SDHCIInterruptTake, for the other bits.
    saved = atomic_fetch_and(&controller->Interrupt.Shared.Pending, ~SDHCI_INT_CARD_DETECT);
    return saved & SDHCI_INT_CARD_DETECT;
}

bool
SDHCIInterruptTakeRetuneBit(
    _In_ SDHCIController_t* controller)
{
    uint32_t saved;

    // The same as SDHCIInterruptTake, for the re-tuning event alone.
    saved = atomic_fetch_and(&controller->Interrupt.Shared.Pending, ~SDHCI_INT_RETUNING);
    return (saved & SDHCI_INT_RETUNING) != 0;
}

oserr_t
SDHCIInterruptReadStatus(
    _In_  SDHCIController_t* controller,
    _Out_ uint32_t*          bitsOut)
{
    uint32_t bits;

    bits = SDHCIRead32(controller, SDHCI_INTERRUPT_STATUS) & __RequestBits(controller);
    *bitsOut = bits;
    if (bits == 0) {
        return OS_EOK;
    }

    // Write back exactly what was seen. Bits set after the read stay latched
    // for the next read.
    return SDHCIWrite32(controller, SDHCI_INTERRUPT_STATUS, bits);
}

bool
SDHCIInterruptNeedsPolling(
    _In_ SDHCIController_t* controller)
{
    return controller->Variant->WriteDelayUs(controller, controller->Bus.CardClockHz) != 0;
}

oserr_t
SDHCIInterruptArm(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    if (controller->Interrupt.State != SDHCIInterruptDisarmed) {
        return OS_EOK;
    }

    // The watched bits stay on next to the request bits, except while
    // tuning runs.
    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_SIGNAL,
        __RequestBits(controller) | __WatchedSignalBits(controller));
    if (status != OS_EOK) {
        return status;
    }
    controller->Interrupt.State = SDHCIInterruptArmed;
    return OS_EOK;
}

oserr_t
SDHCIInterruptDisarm(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    if (controller->Interrupt.State != SDHCIInterruptArmed) {
        return OS_EOK;
    }

    // Only the request bits go off. The watched bits stay on, except while
    // tuning runs.
    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_SIGNAL, __WatchedSignalBits(controller));
    if (status != OS_EOK) {
        return status;
    }
    controller->Interrupt.State = SDHCIInterruptDisarmed;

    // A register write can be posted. Reading the register back makes sure
    // the host has it, so a fast handler that starts after this point sees
    // no request bit. The barrier keeps the handler count read in the fence
    // behind it.
    (void)SDHCIRead32(controller, SDHCI_INTERRUPT_SIGNAL);
    mb();
    return OS_EOK;
}

oserr_t
SDHCIInterruptWaitForHandlers(
    _In_ SDHCIController_t* controller)
{
    uint64_t deadline;
    bool     expired;
    oserr_t  status;

    // Both callers are described in interrupt.h. This limit bounds the wait
    // for handlers only, and has nothing to do with a request's deadline.
    deadline = DDKGetTimeUs(OSTimeSource_MONOTONIC) + SDHCI_HANDLER_DRAIN_TIMEOUT_US;
    for (;;) {
        // The time is taken first, so the count is read once more after the
        // deadline has passed.
        expired = DDKGetTimeUs(OSTimeSource_MONOTONIC) >= deadline;
        if (atomic_load(&controller->Interrupt.Shared.Running) == 0) {
            return OS_EOK;
        }
        if (expired) {
            ERROR("SDHCI %u: a fast interrupt handler did not return within %u us",
                controller->Device->Id, SDHCI_HANDLER_DRAIN_TIMEOUT_US);
            return OS_ETIMEOUT;
        }

        status = DDKStallUs(SDHCI_REGISTER_POLL_US);
        if (status != OS_EOK) {
            ERROR("SDHCI %u: the busy wait for a fast interrupt handler to return failed: %u",
                controller->Device->Id, status);
            return status;
        }
    }
}

oserr_t
SDHCIInterruptFence(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    // The order is explained in interrupt.h. In short: stop new handler calls
    // from taking request bits, wait for the ones already running, and only
    // then drop what the hardware and the handlers left behind. The clear
    // mask and SDHCIInterruptTake both leave card detect bits alone.
    status = SDHCIInterruptDisarm(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = SDHCIInterruptWaitForHandlers(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_STATUS, __RequestBits(controller));
    if (status != OS_EOK) {
        return status;
    }
    
    (void)SDHCIInterruptTake(controller);
    return OS_EOK;
}

oserr_t
SDHCIInterruptSetCardBits(
    _In_  SDHCIController_t* controller,
    _In_  uint32_t           bits,
    _Out_ uint32_t*          latchedOut)
{
    uint32_t retune = controller->Interrupt.Masks.StatusEnable & SDHCI_INT_RETUNING;
    uint32_t signal = bits | retune;
    uint32_t latched;
    oserr_t  status;

    // The order is explained in interrupt.h. The stored masks change first,
    // so a full reset in between restores the new values. A watched
    // re-tuning event stays watched.
    *latchedOut = 0;
    controller->Interrupt.Masks.StatusEnable = SDHCI_INT_HANDLED | bits | retune;
    controller->Interrupt.Masks.SignalEnable = bits | retune;

    // While tuning runs the enable registers hold the tuning bit alone, and
    // no card change is latched. The end of tuning writes the new masks.
    if (controller->Interrupt.Mode == SDHCIInterruptModeTuning) {
        return OS_EOK;
    }

    if (controller->Interrupt.State == SDHCIInterruptArmed) {
        signal |= SDHCI_INT_HANDLED;
    }
    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_SIGNAL, signal);
    if (status != OS_EOK) {
        return status;
    }

    // The host clears the status bit of a direction whose status enable bit
    // goes to zero, so a bit latched under the old mask is read first.
    latched = SDHCIRead32(controller, SDHCI_INTERRUPT_STATUS) & SDHCI_INT_CARD_DETECT;
    *latchedOut = latched;
    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_ENABLE, controller->Interrupt.Masks.StatusEnable);
    if (status != OS_EOK) {
        return status;
    }

    // A change of the new direction can latch as soon as its bit is enabled.
    latched |= SDHCIRead32(controller, SDHCI_INTERRUPT_STATUS) & SDHCI_INT_CARD_DETECT;
    *latchedOut = latched;
    if (latched == 0) {
        return OS_EOK;
    }

    // Acknowledge exactly what the two reads saw, as the fast handler does.
    // A bit set after the second read stays latched and raises the line.
    return SDHCIWrite32(controller, SDHCI_INTERRUPT_STATUS, latched);
}

oserr_t
SDHCIInterruptLimitToTuning(
    _In_ SDHCIController_t* controller)
{
    uint32_t latched;
    oserr_t  status;

    // The order is explained in interrupt.h. No command is armed here, as
    // the last request ended with a fence, so the signal enable register
    // holds only the watched card detect bit before this write.
    controller->Interrupt.Mode = SDHCIInterruptModeTuning;
    if (controller->Interrupt.State == SDHCIInterruptArmed) {
        controller->Interrupt.State = SDHCIInterruptDisarmed;
    }
    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_SIGNAL, 0);
    if (status != OS_EOK) {
        return status;
    }

    // A card change latched before this point would be dropped by the host
    // with the status enable write below. It is saved where a fast handler
    // would have saved it, so card detect still takes it.
    latched = SDHCIRead32(controller, SDHCI_INTERRUPT_STATUS) & SDHCI_INT_CARD_DETECT;
    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_ENABLE, SDHCI_INT_TUNING_BLOCK);
    if (status != OS_EOK) {
        return status;
    }
    if (latched == 0) {
        return OS_EOK;
    }
    atomic_fetch_or(&controller->Interrupt.Shared.Pending, latched);
    return SDHCIWrite32(controller, SDHCI_INTERRUPT_STATUS, latched);
}

oserr_t
SDHCIInterruptEndTuning(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    // The signal enable register goes first, so the tuning bit can no
    // longer raise the line. The request bits stay off until the next arm.
    controller->Interrupt.Mode = SDHCIInterruptModeRequests;
    if (controller->Interrupt.State == SDHCIInterruptArmed) {
        controller->Interrupt.State = SDHCIInterruptDisarmed;
    }
    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_SIGNAL, controller->Interrupt.Masks.SignalEnable);
    if (status != OS_EOK) {
        return status;
    }
    return SDHCIWrite32(controller, SDHCI_INTERRUPT_ENABLE, controller->Interrupt.Masks.StatusEnable);
}

// The value of the signal enable register in the present state: the watched
// bits, and the request bits while a command is armed.
static uint32_t
__SignalBits(
    _In_ SDHCIController_t* controller)
{
    uint32_t signal = __WatchedSignalBits(controller);

    if (controller->Interrupt.State == SDHCIInterruptArmed) {
        signal |= __RequestBits(controller);
    }
    return signal;
}

bool
SDHCIInterruptWatchesRetune(
    _In_ SDHCIController_t* controller)
{
    return (controller->Interrupt.Masks.StatusEnable & SDHCI_INT_RETUNING) != 0;
}

oserr_t
SDHCIInterruptStartRetuneWatch(
    _In_ SDHCIController_t* controller)
{
    SDHCIInterrupt_t* interrupt = &controller->Interrupt;
    oserr_t           status;

    // Polling needs the signal enable register at zero, and nothing would
    // take the bit from the status register. An interrupt that is not set
    // up has no handler to take it either.
    if (interrupt->State == SDHCIInterruptNotSetUp || SDHCIInterruptNeedsPolling(controller)) {
        return OS_EOK;
    }

    // The order is explained in interrupt.h: the latch first, then the line.
    interrupt->Masks.StatusEnable |= SDHCI_INT_RETUNING;
    interrupt->Masks.SignalEnable |= SDHCI_INT_RETUNING;
    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_ENABLE, interrupt->Masks.StatusEnable);
    if (status != OS_EOK) {
        return status;
    }
    return SDHCIWrite32(controller, SDHCI_INTERRUPT_SIGNAL, __SignalBits(controller));
}

oserr_t
SDHCIInterruptStopRetuneWatch(
    _In_ SDHCIController_t* controller)
{
    SDHCIInterrupt_t* interrupt = &controller->Interrupt;
    oserr_t           status;

    // Nothing is watched, so nothing is written. This is always the case in
    // polling mode, where the signal enable register must stay zero.
    if (!SDHCIInterruptWatchesRetune(controller)) {
        return OS_EOK;
    }

    // The order is explained in interrupt.h: the line first, then the latch.
    // A bit a fast handler saves after this stays in Pending, and the worker
    // drops it, because the watch has ended (SDHCITuningProcessRetune).
    interrupt->Masks.StatusEnable &= ~SDHCI_INT_RETUNING;
    interrupt->Masks.SignalEnable &= ~SDHCI_INT_RETUNING;
    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_SIGNAL, __SignalBits(controller));
    if (status != OS_EOK) {
        return status;
    }
    return SDHCIWrite32(controller, SDHCI_INTERRUPT_ENABLE, interrupt->Masks.StatusEnable);
}

oserr_t
SDHCIInterruptRestore(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    // The full reset dropped the tuning result, so the re-tuning watch ends
    // with it and the bit stays out of both registers.
    controller->Interrupt.Masks.StatusEnable &= ~SDHCI_INT_RETUNING;
    controller->Interrupt.Masks.SignalEnable &= ~SDHCI_INT_RETUNING;

    // The full reset cleared the signal enable register, so the request bits
    // are off. An armed state left in place would make the next
    // SDHCIInterruptArm return without writing them, and no request would
    // get its interrupt. An interrupt that is not set up stays that way. The
    // reset also ended any tuning, and the masks written below are the
    // normal ones.
    if (controller->Interrupt.State == SDHCIInterruptArmed) {
        controller->Interrupt.State = SDHCIInterruptDisarmed;
    }
    controller->Interrupt.Mode = SDHCIInterruptModeRequests;

    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_ENABLE, controller->Interrupt.Masks.StatusEnable);
    if (status != OS_EOK) {
        return status;
    }
    return SDHCIWrite32(controller, SDHCI_INTERRUPT_SIGNAL, controller->Interrupt.Masks.SignalEnable);
}

static oserr_t
__ReserveVector(
    _In_ SDHCIController_t* controller)
{
    uint32_t count;
    oserr_t  status;

    // One vector is enough. The object keeps the default shared delivery,
    // because the Pi 4 slot shares its line with the Wi-Fi host.
    DeviceInterruptInitialize(&controller->Interrupt.Object, controller->Device);
    controller->Stages |= SDHCI_STAGE_INTERRUPT;

    // Which interrupt to use is board knowledge. A device tree host selects
    // an entry of its firmware description through the board hook. Without
    // the hook the bus chooses: a PCI host gets MSI-X, MSI or its INTx line.
    if (controller->Board->SelectInterruptSource != NULL) {
        status = controller->Board->SelectInterruptSource(controller, &controller->Interrupt.Object);
        if (status != OS_EOK) {
            return status;
        }
    }

    status = DeviceInterruptAllocate(&controller->Interrupt.Object, 1, 1, &count);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: reserving the interrupt failed: %u", controller->Device->Id, status);
    }
    return status;
}

static oserr_t
__DescribeHandler(
    _In_ SDHCIController_t* controller,
    _In_ int                eventDescriptor)
{
    DeviceInterrupt_t* object = &controller->Interrupt.Object;
    oserr_t            status;

    status = DeviceInterruptSetDescriptor(object, 0, eventDescriptor);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: setting the interrupt event descriptor failed: %u", controller->Device->Id, status);
        return status;
    }

    status = DeviceInterruptSetHandler(object, 0, SDHCIFastInterrupt);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: setting the fast interrupt handler failed: %u", controller->Device->Id, status);
        return status;
    }

    // The resources are added in index order: the register window becomes
    // I/O resource 0 and the shared state memory resource 0.
    status = DeviceInterruptAddIoResource(object, 0, &controller->Registers);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: adding the register window to the interrupt failed: %u",
            controller->Device->Id, status);
        return status;
    }

    status = DeviceInterruptAddMemoryResource(
        object,
        0,
        (uintptr_t)&controller->Interrupt.Shared,
        sizeof(SDHCIInterruptShared_t),
        0
    );
    if (status != OS_EOK) {
        ERROR("SDHCI %u: adding the shared interrupt state failed: %u", controller->Device->Id, status);
    }
    return status;
}

static oserr_t
__EnableStatusBits(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    // A full reset restores these values, so they are stored first.
    controller->Interrupt.Masks.StatusEnable = SDHCI_INT_HANDLED;
    controller->Interrupt.Masks.SignalEnable = 0;

    // Latch the handled bits from now on, keep the line quiet, and clear
    // whatever was latched before.
    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_ENABLE, SDHCI_INT_HANDLED);
    if (status != OS_EOK) {
        return status;
    }
    status = SDHCIWrite32(controller, SDHCI_INTERRUPT_SIGNAL, 0);
    if (status != OS_EOK) {
        return status;
    }
    return SDHCIWrite32(controller, SDHCI_INTERRUPT_STATUS, SDHCI_INT_HANDLED);
}

oserr_t
SDHCIInterruptSetup(
    _In_ SDHCIController_t* controller,
    _In_ int                eventDescriptor)
{
    SDHCIInterrupt_t* interrupt;
    oserr_t           status;

    if (controller == NULL || (controller->Stages & SDHCI_STAGE_CONFIGURED) == 0 ||
        (controller->Stages & (SDHCI_STAGE_STARTED | SDHCI_STAGE_INTERRUPT)) != 0) {
        return OS_EINVALPARAMS;
    }
    interrupt = &controller->Interrupt;
    atomic_init(&interrupt->Shared.Pending, 0);
    atomic_init(&interrupt->Shared.Running, 0);
    atomic_init(&interrupt->Shared.Failures, 0);
    interrupt->State = SDHCIInterruptNotSetUp;
    interrupt->Mode = SDHCIInterruptModeRequests;

    // Everything the handler reaches is described before delivery starts,
    // and the status bits are set up before the handler can run. Card detect
    // adds its bit to both masks when the slot has it, so it starts here,
    // before delivery. The end of the worker loop stops it (SDHCIEventStop).
    status = __ReserveVector(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = __DescribeHandler(controller, eventDescriptor);
    if (status != OS_EOK) {
        return status;
    }
    status = __EnableStatusBits(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = SDHCICardDetectSetup(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceInterruptEnable(&interrupt->Object);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: enabling interrupt delivery failed: %u", controller->Device->Id, status);
        return status;
    }
    interrupt->State = SDHCIInterruptDisarmed;
    TRACE("SDHCI %u: interrupt enabled, status bits 0x%08x, signal bits between requests 0x%08x",
        controller->Device->Id, controller->Interrupt.Masks.StatusEnable, controller->Interrupt.Masks.SignalEnable);
    return OS_EOK;
}

oserr_t
SDHCIInterruptDestroy(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    if (controller == NULL) {
        return OS_EINVALPARAMS;
    }
    if ((controller->Stages & SDHCI_STAGE_INTERRUPT) == 0) {
        return OS_EOK;
    }

    // Quiet the host first, because a shared line stays enabled for the
    // other device. Every signal goes off, the card detect bit too. A failed
    // write is not fatal: destroying the object stops delivery to this
    // handler anyway. From here on Submit refuses every request.
    controller->Interrupt.State = SDHCIInterruptNotSetUp;
    if ((controller->Stages & SDHCI_STAGE_REGISTERS) != 0) {
        controller->Interrupt.Masks.SignalEnable = 0;
        status = SDHCIWrite32(controller, SDHCI_INTERRUPT_SIGNAL, 0);
        if (status != OS_EOK) {
            WARNING("SDHCI %u: switching interrupt signals off before release failed: %u",
                controller->Device->Id, status);
        }
    }

    // Destroy waits for a running handler, so the shared memory and the
    // event descriptor may go once it has succeeded.
    status = DeviceInterruptDestroy(&controller->Interrupt.Object);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: releasing the interrupt failed, keeping its resources: %u",
            controller->Device->Id, status);
        return status;
    }
    controller->Stages &= ~SDHCI_STAGE_INTERRUPT;
    return OS_EOK;
}
