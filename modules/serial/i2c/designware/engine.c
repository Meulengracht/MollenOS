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
 * The register work of the DesignWare I2C driver. See engine.h.
 */

#include <ddk/utils.h>
#include <errno.h>
#include <os/usched/job.h>
#include <string.h>

#include "engine.h"
#include "registers.h"

// The events that wake the module while a transfer runs (DW_IC_INTR_MASTER_MASK).
#define __TRANSFER_EVENTS (DW_EVENT_RECEIVE_FULL | DW_EVENT_ABORT | DW_EVENT_STOP)

// Waits for the bus and the core, as in Linux: a look every 1.1 ms, for 20 ms
// (i2c_dw_wait_bus_not_busy, i2c_dw_is_controller_active).
#define __QUIET_PAUSE_US 1100U
#define __QUIET_LOOKS    20U

// The wait after a disable (__i2c_dw_disable): 25 us between two looks.
#define __DISABLE_PAUSE_US 25U
#define __DISABLE_LOOKS    100U

// An abort takes up to 100 us. A core that was disabled needs ten clock periods after its
// enable before it takes the abort (__i2c_dw_disable).
#define __ABORT_PAUSE_US 10U
#define __ABORT_LOOKS    10U
#define __ABORT_PERIODS  10U

#define __MICROSECONDS 1000000U

/**
 * @brief One register write of a list.
 */
struct __RegisterWrite {
    uint32_t Offset;
    uint32_t Value;
};

static uint32_t
__Read(
    _In_ DesignwareEngine_t* engine,
    _In_ uint32_t            offset)
{
    return (uint32_t)DeviceIoRead(engine->Registers, offset, DESIGNWARE_REGISTER_SIZE);
}

// Writes a register. A refused write is logged once, as it could repeat with every
// transfer.
static oserr_t
__Write(
    _InOut_ DesignwareEngine_t* engine,
    _In_    uint32_t            offset,
    _In_    uint32_t            value)
{
    oserr_t status;

    status = DeviceIoWrite(engine->Registers, offset, value, DESIGNWARE_REGISTER_SIZE);
    if (status != OS_EOK && !(engine->Logged & DESIGNWARE_LOGGED_WRITE)) {
        ERROR("designware-i2c: %s: writing register 0x%x failed (%u), later failures are not logged",
              engine->Name, offset, status);
        engine->Logged |= DESIGNWARE_LOGGED_WRITE;
    }
    return status;
}

// Writes a list of registers in order and stops at the first refused one.
static oserr_t
__WriteAll(
    _InOut_ DesignwareEngine_t*           engine,
    _In_    const struct __RegisterWrite* writes,
    _In_    uint32_t                      count)
{
    oserr_t status;

    for (uint32_t i = 0; i < count; i++) {
        status = __Write(engine, writes[i].Offset, writes[i].Value);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

static oserr_t
__Pause(
    _In_ const DesignwareEngine_t* engine,
    _In_ uint32_t                  microseconds)
{
    if (usched_job_sleep_us(microseconds) != 0) {
        ERROR("designware-i2c: %s: a wait of %u us failed (%i)", engine->Name, microseconds, errno);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Looks at a register until the bits are 0, with a pause between two looks. Returns
// OS_ETIMEOUT when they are still set at the last look.
static oserr_t
__WaitClear(
    _In_ DesignwareEngine_t* engine,
    _In_ uint32_t            offset,
    _In_ uint32_t            bits,
    _In_ uint32_t            pauseUs,
    _In_ uint32_t            looks)
{
    oserr_t status;

    for (uint32_t i = 0; i < looks; i++) {
        if (!(__Read(engine, offset) & bits)) {
            return OS_EOK;
        }
        status = __Pause(engine, pauseUs);
        if (status != OS_EOK) {
            return status;
        }
    }
    return __Read(engine, offset) & bits ? OS_ETIMEOUT : OS_EOK;
}

/******************************************************************************
 * Setup.
 *****************************************************************************/

static oserr_t
__NoAnswer(
    _In_ const DesignwareEngine_t* engine,
    _In_ uint32_t                  offset)
{
    ERROR("designware-i2c: %s does not answer, register 0x%x reads 0x%x", engine->Name, offset, DESIGNWARE_NO_ANSWER);
    return OS_EDEVFAULT;
}

// Resets the core and tells the block its address (intel_lpss_init_dev). Linux has no
// wait here either.
static oserr_t
__ResetBlock(
    _InOut_ DesignwareEngine_t* engine)
{
    uint64_t                     base = engine->Registers->Access.Memory.PhysicalBase;
    const struct __RegisterWrite writes[] = {
        { LPSS_RESETS, 0 },
        { LPSS_RESETS, LPSS_RESETS_RELEASE },
        { LPSS_REMAP_LOW, (uint32_t)base },
        { LPSS_REMAP_HIGH, (uint32_t)(base >> 32) }
    };

    return __WriteAll(engine, writes, SIZEOF_ARRAY(writes));
}

// Ends a transfer that the core still runs or holds. The core takes an abort only while it
// is enabled. When it does not finish in time, the caller goes on, as in Linux.
static oserr_t
__Abort(
    _InOut_ DesignwareEngine_t* engine)
{
    uint32_t enable = __Read(engine, DW_ENABLE);
    oserr_t  status;

    if (!(enable & DW_ENABLE_ON)) {
        status = __Write(engine, DW_ENABLE, DW_ENABLE_ON);
        if (status != OS_EOK) {
            return status;
        }
        status = __Pause(engine, __ABORT_PERIODS * __MICROSECONDS / DesignwareSpeedHz(engine->Timing.Speed));
        if (status != OS_EOK) {
            return status;
        }
    }

    status = __Write(engine, DW_ENABLE, DW_ENABLE_ON | DW_ENABLE_ABORT);
    if (status != OS_EOK) {
        return status;
    }
    status = __WaitClear(engine, DW_ENABLE, DW_ENABLE_ABORT, __ABORT_PAUSE_US, __ABORT_LOOKS);
    return status == OS_ETIMEOUT ? OS_EOK : status;
}

// Disables the core and waits until it is off (__i2c_dw_disable). A core that holds the
// clock line must be told to abort first.
static oserr_t
__Disable(
    _InOut_ DesignwareEngine_t* engine)
{
    oserr_t status;

    if ((__Read(engine, DW_RAW_EVENTS) & DW_EVENT_ON_HOLD) || (__Read(engine, DW_STATUS) & DW_STATUS_HOLDS_CLOCK)) {
        status = __Abort(engine);
        if (status != OS_EOK) {
            return status;
        }
    }

    status = __Write(engine, DW_ENABLE, 0);
    if (status != OS_EOK) {
        return status;
    }
    return __WaitClear(engine, DW_ENABLE_STATUS, DW_ENABLE_ON, __DISABLE_PAUSE_US, __DISABLE_LOOKS);
}

// Writes the timing, the thresholds and the mode, with every event off
// (i2c_dw_init_master). The core must take its mode while it is disabled.
static oserr_t
__SetUpCore(
    _InOut_ DesignwareEngine_t* engine)
{
    const DesignwareTiming_t* timing = &engine->Timing;
    bool                      isFast = timing->Speed == DESIGNWARE_SPEED_FAST;
    uint32_t                  hold = timing->Hold;
    uint32_t                  mode;
    oserr_t                   status;

    status = __Disable(engine);
    if (status != OS_EOK) {
        return status;
    }

    mode = DW_CON_MASTER | DW_CON_SLAVE_OFF | DW_CON_RESTART | (isFast ? DW_CON_SPEED_FAST : DW_CON_SPEED_STANDARD);
    mode |= __Read(engine, DW_CON) & DW_CON_BUS_CLEAR;

    // A receive hold time of 0 can make the core believe that it lost the bus
    // (i2c_dw_set_sda_hold).
    if (!(hold & DW_HOLD_RECEIVE_MASK)) {
        hold |= DW_HOLD_RECEIVE_ONE;
    }

    const struct __RegisterWrite writes[] = {
        { isFast ? DW_FAST_HIGH : DW_STANDARD_HIGH, timing->High },
        { isFast ? DW_FAST_LOW : DW_STANDARD_LOW, timing->Low },
        { DW_TRANSMIT_THRESHOLD, engine->TransmitDepth / 2U },
        // The first byte that comes in wakes the module.
        { DW_RECEIVE_THRESHOLD, 0 },
        { DW_CON, mode },
        { DW_EVENT_MASK, 0 }
    };

    status = __WriteAll(engine, writes, SIZEOF_ARRAY(writes));
    if (status != OS_EOK || engine->Version < DW_HOLD_VERSION) {
        return status;
    }
    return __Write(engine, DW_HOLD, hold);
}

// Reads what the core is. Nothing was written to it yet.
static oserr_t
__IdentifyCore(
    _InOut_ DesignwareEngine_t* engine)
{
    uint32_t parameters;

    engine->Type = __Read(engine, DW_TYPE);
    if (engine->Type == DESIGNWARE_NO_ANSWER) {
        return __NoAnswer(engine, DW_TYPE);
    }
    if (engine->Type != DW_TYPE_DESIGNWARE) {
        ERROR("designware-i2c: %s has a core of type 0x%x, not 0x%x", engine->Name, engine->Type, DW_TYPE_DESIGNWARE);
        return OS_ENOTSUPPORTED;
    }

    engine->Version = __Read(engine, DW_VERSION);
    parameters = __Read(engine, DW_PARAMETERS);
    engine->TransmitDepth = DW_PARAMETERS_TRANSMIT_DEPTH(parameters);
    engine->ReceiveDepth = DW_PARAMETERS_RECEIVE_DEPTH(parameters);
    if (engine->TransmitDepth < DW_DEPTH_MINIMUM || engine->ReceiveDepth < DW_DEPTH_MINIMUM) {
        ERROR("designware-i2c: %s has FIFOs of %u and %u entries (0x%x), the driver needs %u", engine->Name,
              engine->TransmitDepth, engine->ReceiveDepth, parameters, DW_DEPTH_MINIMUM);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

oserr_t
DesignwareEngineSetUp(
    _InOut_ DesignwareEngine_t* engine)
{
    oserr_t status;

    engine->Capabilities = __Read(engine, LPSS_CAPABILITIES);
    if (engine->Capabilities == DESIGNWARE_NO_ANSWER) {
        return __NoAnswer(engine, LPSS_CAPABILITIES);
    }
    if (LPSS_CAPABILITIES_TYPE(engine->Capabilities) != LPSS_TYPE_I2C) {
        ERROR("designware-i2c: %s is no I2C controller (LPSS capabilities 0x%x)", engine->Name, engine->Capabilities);
        return OS_ENOTSUPPORTED;
    }

    status = __ResetBlock(engine);
    if (status != OS_EOK) {
        return status;
    }
    status = __IdentifyCore(engine);
    if (status != OS_EOK) {
        return status;
    }

    status = __SetUpCore(engine);
    if (status != OS_EOK) {
        ERROR("designware-i2c: %s: setting the core up failed (%u)", engine->Name, status);
        return status == OS_ETIMEOUT ? OS_EDEVFAULT : status;
    }
    engine->State = DESIGNWARE_ENGINE_READY;
    return OS_EOK;
}

oserr_t
DesignwareEngineRecover(
    _InOut_ DesignwareEngine_t* engine)
{
    oserr_t status;

    status = __Abort(engine);
    if (status == OS_EOK) {
        status = __SetUpCore(engine);
    }

    // The reset also stops a core that a device keeps busy by holding the clock line.
    if (status == OS_ETIMEOUT) {
        status = __ResetBlock(engine);
        if (status == OS_EOK) {
            status = __SetUpCore(engine);
        }
    }

    if (status != OS_EOK) {
        ERROR("designware-i2c: %s: the controller can't be set up again (%u), its transfers are refused from now on",
              engine->Name, status);
        engine->State = DESIGNWARE_ENGINE_FAULTED;
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

oserr_t
DesignwareEngineQuiet(
    _InOut_ DesignwareEngine_t* engine)
{
    oserr_t status;

    status = __Write(engine, DW_EVENT_MASK, 0);
    if (status != OS_EOK) {
        return status;
    }
    return __Disable(engine);
}

void
DesignwareEngineSnapshot(
    _In_  DesignwareEngine_t*   engine,
    _Out_ DesignwareSnapshot_t* snapshot)
{
    snapshot->RawEvents = __Read(engine, DW_RAW_EVENTS);
    snapshot->EventMask = __Read(engine, DW_EVENT_MASK);
    snapshot->Status = __Read(engine, DW_STATUS);
}

/******************************************************************************
 * A transfer.
 *****************************************************************************/

static void
__EndRun(
    _InOut_ DesignwareRun_t*      run,
    _In_    enum DesignwareResult result)
{
    run->Result = result;
    run->State = DESIGNWARE_RUN_ENDED;
}

oserr_t
DesignwareEngineStart(
    _InOut_ DesignwareEngine_t* engine,
    _Out_   DesignwareRun_t*    run,
    _In_    I2CTransfer_t*      transfer)
{
    // The mask goes to 0 before the core is enabled, "due to HW issues" in Linux
    // (i2c_dw_xfer_init).
    const struct __RegisterWrite writes[] = {
        { DW_TARGET, transfer->Messages[0].Address },
        { DW_EVENT_MASK, 0 },
        { DW_ENABLE, DW_ENABLE_ON }
    };
    oserr_t status;

    memset(run, 0, sizeof(DesignwareRun_t));
    run->Transfer = transfer;

    status = __WaitClear(engine, DW_STATUS, DW_STATUS_ACTIVE, __QUIET_PAUSE_US, __QUIET_LOOKS);
    if (status == OS_EOK) {
        status = __Disable(engine);
    }
    if (status == OS_ETIMEOUT) {
        __EndRun(run, DESIGNWARE_RESULT_TIMEOUT);
        return OS_EOK;
    }
    if (status != OS_EOK) {
        return status;
    }

    status = __WriteAll(engine, writes, SIZEOF_ARRAY(writes));
    if (status != OS_EOK) {
        return status;
    }

    // The first read makes sure that the enable has arrived. The second one clears old
    // events.
    (void)__Read(engine, DW_ENABLE_STATUS);
    (void)__Read(engine, DW_CLEAR_ALL);
    run->State = DESIGNWARE_RUN_ACTIVE;
    return __Write(engine, DW_EVENT_MASK, __TRANSFER_EVENTS | DW_EVENT_TRANSMIT_EMPTY);
}

static enum DesignwareResult
__AbortResult(
    _In_ uint32_t source)
{
    if (source & DW_ABORT_ADDRESS_NACK) {
        return DESIGNWARE_RESULT_ADDRESS_NACK;
    }
    if (source & DW_ABORT_DATA_NACK) {
        return DESIGNWARE_RESULT_DATA_NACK;
    }
    if (source & DW_ABORT_ARBITRATION_LOST) {
        return DESIGNWARE_RESULT_ARBITRATION_LOST;
    }
    return DESIGNWARE_RESULT_ABORTED;
}

static void
__ClearFifoErrors(
    _In_ DesignwareEngine_t* engine,
    _In_ uint32_t            events)
{
    if (events & DW_EVENT_RECEIVE_UNDER) {
        (void)__Read(engine, DW_CLEAR_RECEIVE_UNDER);
    }
    if (events & DW_EVENT_RECEIVE_OVER) {
        (void)__Read(engine, DW_CLEAR_RECEIVE_OVER);
    }
    if (events & DW_EVENT_TRANSMIT_OVER) {
        (void)__Read(engine, DW_CLEAR_TRANSMIT_OVER);
    }
}

// Takes every byte from the receive FIFO. The bytes come in the order of the read messages.
static void
__Receive(
    _InOut_ DesignwareEngine_t* engine,
    _InOut_ DesignwareRun_t*    run)
{
    uint32_t level = __Read(engine, DW_RECEIVE_LEVEL);

    while (level != 0 && run->Pending != 0) {
        I2CMessage_t* message = &run->Transfer->Messages[run->ReadMessage];

        if (message->Direction != CTT_I2C_DIRECTION_READ || message->Moved == message->Length) {
            run->ReadMessage++;
            continue;
        }
        message->Target[message->Moved++] = (uint8_t)(__Read(engine, DW_COMMAND) & DW_COMMAND_BYTE);
        run->Pending--;
        level--;
    }
}

static bool
__AllQueued(
    _In_ const DesignwareRun_t* run)
{
    return run->QueueMessage == run->Transfer->Count;
}

// Builds the command of the next byte (i2c_dw_xfer_msg).
static uint32_t
__NextCommand(
    _In_ const DesignwareRun_t* run)
{
    const I2CMessage_t* message = &run->Transfer->Messages[run->QueueMessage];
    uint32_t            command;

    command = message->Direction == CTT_I2C_DIRECTION_READ ? DW_COMMAND_READ : message->Source[run->QueueOffset];
    if (run->QueueOffset == 0 && run->QueueMessage != 0) {
        command |= DW_COMMAND_RESTART;
    }
    if (run->QueueOffset + 1U == message->Length && run->QueueMessage + 1U == run->Transfer->Count) {
        command |= DW_COMMAND_STOP;
    }
    return command;
}

// Adds commands until the transmit FIFO is full or every byte has its command. The driver
// never asks for more bytes than the receive FIFO can hold.
static oserr_t
__Queue(
    _InOut_ DesignwareEngine_t* engine,
    _InOut_ DesignwareRun_t*    run)
{
    uint32_t level = __Read(engine, DW_TRANSMIT_LEVEL);
    oserr_t  status;

    while (!__AllQueued(run) && level < engine->TransmitDepth) {
        const I2CMessage_t* message = &run->Transfer->Messages[run->QueueMessage];

        if (message->Direction == CTT_I2C_DIRECTION_READ) {
            if (run->Pending == engine->ReceiveDepth) {
                break;
            }
            run->Pending++;
        }

        status = __Write(engine, DW_COMMAND, __NextCommand(run));
        if (status != OS_EOK) {
            return status;
        }
        level++;
        run->QueueOffset++;
        if (run->QueueOffset == message->Length) {
            run->QueueMessage++;
            run->QueueOffset = 0;
        }
    }
    return OS_EOK;
}

// The events that the transfer waits for next. The transmit event would come without a
// pause while no command can be added, so it stays off then.
static uint32_t
__WantedEvents(
    _In_ const DesignwareEngine_t* engine,
    _In_ const DesignwareRun_t*    run)
{
    if (__AllQueued(run)) {
        return __TRANSFER_EVENTS;
    }
    if (run->Transfer->Messages[run->QueueMessage].Direction == CTT_I2C_DIRECTION_READ &&
        run->Pending == engine->ReceiveDepth) {
        return __TRANSFER_EVENTS;
    }
    return __TRANSFER_EVENTS | DW_EVENT_TRANSMIT_EMPTY;
}

// Looks for events that end the transfer. Returns true when it is over.
static bool
__CheckEnd(
    _InOut_ DesignwareEngine_t* engine,
    _InOut_ DesignwareRun_t*    run,
    _In_    uint32_t            events)
{
    if (events == DESIGNWARE_NO_ANSWER) {
        __EndRun(run, DESIGNWARE_RESULT_NO_ANSWER);
        return true;
    }

    if (events & DW_EVENT_ABORT) {
        // The clear also clears the source, so the source is read first. The core has
        // emptied its FIFOs.
        run->AbortSource = __Read(engine, DW_ABORT_SOURCE);
        (void)__Read(engine, DW_CLEAR_ABORT);
        __EndRun(run, __AbortResult(run->AbortSource));
        return true;
    }

    if (events & DW_EVENT_FIFO_ERRORS) {
        __ClearFifoErrors(engine, events);
        __EndRun(run, DESIGNWARE_RESULT_FIFO_ERROR);
        return true;
    }

    // Bytes that came before a STOP are in the FIFO by now.
    __Receive(engine, run);
    if (events & DW_EVENT_STOP) {
        (void)__Read(engine, DW_CLEAR_STOP);
        // A command that is left means that the STOP was not the one the driver asked for.
        __EndRun(run, __AllQueued(run) && run->Pending == 0 && __Read(engine, DW_TRANSMIT_LEVEL) == 0 ?
            DESIGNWARE_RESULT_SUCCESS : DESIGNWARE_RESULT_ENDED_EARLY);
        return true;
    }
    return false;
}

bool
DesignwareEngineService(
    _InOut_ DesignwareEngine_t* engine,
    _InOut_ DesignwareRun_t*    run)
{
    oserr_t status = OS_EOK;

    if (run->State != DESIGNWARE_RUN_ACTIVE) {
        // A late event of a transfer that is over. A refused write is logged.
        (void)__Write(engine, DW_EVENT_MASK, 0);
        return false;
    }

    if (__CheckEnd(engine, run, __Read(engine, DW_RAW_EVENTS))) {
        return true;
    }

    // The transfer may have ended since the events were read. A command that is added then
    // would start a new transfer in the middle of a message. The end shows as an event of
    // its own as soon as the events are on again.
    if (!(__Read(engine, DW_RAW_EVENTS) & (DW_EVENT_STOP | DW_EVENT_ABORT))) {
        status = __Queue(engine, run);
    }
    if (status == OS_EOK) {
        status = __Write(engine, DW_EVENT_MASK, __WantedEvents(engine, run));
    }
    if (status != OS_EOK) {
        __EndRun(run, DESIGNWARE_RESULT_ABORTED);
        return true;
    }
    return false;
}

oserr_t
DesignwareEngineEnd(
    _InOut_ DesignwareEngine_t* engine)
{
    oserr_t status;

    status = __WaitClear(engine, DW_STATUS, DW_STATUS_MASTER_ACTIVE, __QUIET_PAUSE_US, __QUIET_LOOKS);
    if (status != OS_EOK) {
        return status;
    }
    return __Disable(engine);
}
