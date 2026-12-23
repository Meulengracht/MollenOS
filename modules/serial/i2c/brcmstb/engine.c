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
 * The register work of the Broadcom BSC I2C driver. The behaviour follows
 * Linux's i2c-brcmstb.c (see registers.h).
 *
 * One step:
 * 1. Wait until DONE of an earlier step is gone.
 * 2. Write the address (first step of a message), the byte count and the
 *    bytes to send.
 * 3. Write BSC_CONTROL with the speed and the direction, then BSC_ENABLE with
 *    the bus conditions and START. The hardware runs the step.
 * 4. Wait for DONE.
 * 5. Read NACK, then write 0 to the byte count and to BSC_ENABLE, also after
 *    a step that ran out of time.
 * 6. Read the bytes that came in.
 *
 * The bus conditions of a step, as brcmstb_i2c_xfer sets them:
 *
 *   step of a message        | other messages follow | last message
 *   the only one             | NO_STOP, RESTART      | none
 *   the first of several     | refused               | NO_STOP
 *   in the middle            | refused               | NO_START, NO_STOP
 *   the last of several      | refused               | NO_START
 *
 * The refused case: for the last step of a long message that another one
 * follows, Linux sets NO_STOP and RESTART without NO_START. By the meaning of
 * the bits that would send the address again in the middle of the message.
 * Whether the hardware does so is not known, and an EDID read never needs
 * such a message. The engine refuses it before it touches the bus.
 */

#include <ddk/time.h>
#include <ddk/utils.h>
#include <errno.h>
#include <os/usched/job.h>
#include <string.h>

#include "engine.h"
#include "registers.h"

// Time limit of a message (contracts/i2c.gr): at least 300 ms, which leaves
// room for a device that stretches the clock, and ten times the time of its
// bytes on the wire (9 bits per byte with the acknowledge).
#define __MESSAGE_MINIMUM_US 300000U
#define __BITS_PER_BYTE      9U
#define __SAFETY_FACTOR      10U
#define __MICROSECONDS       1000000U

// Pause between two looks at the status. A full step takes about 3 ms at
// 97500 Hz.
#define __POLL_PAUSE_US 500U

#define __ADDRESS_LAST 0x7FU

/**
 * @brief One speed of the bus. Select is the clock select field of
 * BSC_CONTROL, and Divide is BSC_CONTROL_DIVIDE_CLOCK or 0.
 */
struct __BusSpeed {
    uint32_t Hz;
    uint32_t Select;
    uint32_t Divide;
};

// The speeds of the hardware (bsc_clk in i2c-brcmstb.c).
static const struct __BusSpeed g_busSpeeds[] = {
    { 375000U, 0U, 0U },
    { 390000U, 1U, 0U },
    { 187500U, 2U, 0U },
    { 200000U, 3U, 0U },
    { 93750U,  0U, BSC_CONTROL_DIVIDE_CLOCK },
    { 97500U,  1U, BSC_CONTROL_DIVIDE_CLOCK },
    { 46875U,  2U, BSC_CONTROL_DIVIDE_CLOCK },
    { 50000U,  3U, BSC_CONTROL_DIVIDE_CLOCK }
};

static const char*
__ResultName(
    _In_ enum BscResult result)
{
    switch (result) {
        case BSC_RESULT_SUCCESS: return "done";
        case BSC_RESULT_NACK: return "no acknowledge (NACK)";
        case BSC_RESULT_TIMEOUT: return "timed out";
        case BSC_RESULT_BUSY: return "the controller stayed busy";
        default: return "unknown";
    }
}

// Tells whether a line is due: true the first time only.
static bool
__FirstTime(
    _InOut_ BscEngine_t* engine,
    _In_    uint32_t     line)
{
    if (engine->Logged & line) {
        return false;
    }
    engine->Logged |= line;
    return true;
}

static uint32_t
__Read(
    _In_ BscEngine_t* engine,
    _In_ uint32_t     offset)
{
    return (uint32_t)DeviceIoRead(engine->Registers, offset, BSC_REGISTER_SIZE);
}

// Writes one register of a range of the controller.
static oserr_t
__WriteRange(
    _InOut_ BscEngine_t* engine,
    _In_    DeviceIo_t*  range,
    _In_    uint32_t     offset,
    _In_    uint32_t     value)
{
    oserr_t status;

    status = DeviceIoWrite(range, offset, value, BSC_REGISTER_SIZE);
    if (status != OS_EOK && __FirstTime(engine, BSC_LOGGED_REGISTER)) {
        ERROR("brcmstb-i2c: %s: writing register 0x%x failed (%u), later failures are not logged",
              engine->Name, offset, status);
    }
    return status;
}

static oserr_t
__Write(
    _InOut_ BscEngine_t* engine,
    _In_    uint32_t     offset,
    _In_    uint32_t     value)
{
    return __WriteRange(engine, engine->Registers, offset, value);
}

oserr_t
BscEngineInitialize(
    _Out_ BscEngine_t* engine,
    _In_  const char*  name,
    _In_  enum BscChip chip,
    _In_  uint32_t     busHz)
{
    uint32_t i;

    memset(engine, 0, sizeof(BscEngine_t));
    strncpy(engine->Name, name, sizeof(engine->Name) - 1);
    engine->Chip = chip;
    engine->State = BSC_ENGINE_UNTOUCHED;

    for (i = 0; i < sizeof(g_busSpeeds) / sizeof(g_busSpeeds[0]); i++) {
        if (g_busSpeeds[i].Hz == busHz) {
            engine->BusHz = busHz;
            engine->SpeedBits = (g_busSpeeds[i].Select << BSC_CONTROL_SPEED_SHIFT) | g_busSpeeds[i].Divide;
            return OS_EOK;
        }
    }

    ERROR("brcmstb-i2c: %s: the hardware has no bus speed of %u Hz", engine->Name, busHz);
    return OS_ENOTSUPPORTED;
}

// Checks one register range before it is mapped.
static oserr_t
__CheckRange(
    _In_ const BscEngine_t* engine,
    _In_ const char*        rangeName,
    _In_ const DeviceIo_t*  range,
    _In_ size_t             needed)
{
    if (range == NULL) {
        ERROR("brcmstb-i2c: %s: the device has no %s register range", engine->Name, rangeName);
        return OS_ENOTSUPPORTED;
    }

    if (range->Type != DeviceIoMemoryBased || range->Access.Memory.Length < needed) {
        ERROR("brcmstb-i2c: %s: the %s range must be memory of at least 0x%zx bytes (type %u, length 0x%zx)",
              engine->Name, rangeName, needed, range->Type,
              range->Type == DeviceIoMemoryBased ? range->Access.Memory.Length : 0);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

oserr_t
BscEngineAttach(
    _InOut_ BscEngine_t* engine,
    _In_    DeviceIo_t*  registers,
    _In_    DeviceIo_t*  autoReader)
{
    oserr_t status;

    status = __CheckRange(engine, "bsc", registers, BSC_REGISTERS_END);
    if (status != OS_EOK) {
        return status;
    }

    if (engine->Chip == BSC_CHIP_BCM2711) {
        status = __CheckRange(engine, "auto-i2c", autoReader, BSC_AUTO_REGISTERS_END);
        if (status != OS_EOK) {
            return status;
        }
    }

    engine->Registers = registers;
    engine->AutoReader = engine->Chip == BSC_CHIP_BCM2711 ? autoReader : NULL;
    return OS_EOK;
}

uint64_t
BscMessageLimitUs(
    _In_ uint32_t length,
    _In_ uint32_t busHz)
{
    uint64_t limitUs;

    limitUs = ((uint64_t)length * __BITS_PER_BYTE * __SAFETY_FACTOR * __MICROSECONDS) / busHz;
    return limitUs < __MESSAGE_MINIMUM_US ? __MESSAGE_MINIMUM_US : limitUs;
}

/******************************************************************************
 * The setup, at the first transfer.
 *****************************************************************************/

// Takes the controller from the HDMI block's own EDID reader, then resets
// it (bcm2711_release_bsc).
static oserr_t
__TakeFromAutoReader(
    _InOut_ BscEngine_t* engine)
{
    oserr_t status;

    status = __WriteRange(engine, engine->AutoReader, BSC_AUTO_CONTROL, BSC_AUTO_CONTROL_RELEASE);
    if (status != OS_EOK) {
        return status;
    }
    return __Write(engine, BSC_ENABLE, 0);
}

static oserr_t
__SetUpRegisters(
    _InOut_ BscEngine_t* engine)
{
    oserr_t status;

    if (engine->Chip == BSC_CHIP_BCM2711) {
        status = __TakeFromAutoReader(engine);
        if (status != OS_EOK) {
            return status;
        }
    }

    status = __Write(engine, BSC_CONTROL_HIGH, BSC_CONTROL_HIGH_WIDE_DATA);
    if (status != OS_EOK) {
        return status;
    }

    // The speed of the bus, with the interrupt off.
    return __Write(engine, BSC_CONTROL, engine->SpeedBits);
}

// Names the controller in the log. An access to a block without its clock
// can stop the whole machine. This line is then the last one, and it names
// the block.
static void
__AnnounceFirstAccess(
    _In_ const BscEngine_t* engine)
{
    unsigned long long base = (unsigned long long)engine->Registers->Access.Memory.PhysicalBase;

    if (engine->AutoReader != NULL) {
        DEBUG("brcmstb-i2c: %s registers at 0x%llx (0x%zx bytes) and 0x%llx (0x%zx bytes), first access now",
              engine->Name, base, engine->Registers->Access.Memory.Length,
              (unsigned long long)engine->AutoReader->Access.Memory.PhysicalBase,
              engine->AutoReader->Access.Memory.Length);
        return;
    }
    DEBUG("brcmstb-i2c: %s registers at 0x%llx (0x%zx bytes), first access now",
          engine->Name, base, engine->Registers->Access.Memory.Length);
}

static oserr_t
__BringUpEngine(
    _InOut_ BscEngine_t* engine)
{
    oserr_t status;

    if (engine->State == BSC_ENGINE_READY) {
        return OS_EOK;
    }
    if (engine->State == BSC_ENGINE_FAULTED) {
        return OS_EDEVFAULT;
    }

    __AnnounceFirstAccess(engine);
    status = __SetUpRegisters(engine);
    if (status != OS_EOK) {
        ERROR("brcmstb-i2c: %s: setting the controller up failed (%u), its transfers are refused",
              engine->Name, status);
        engine->State = BSC_ENGINE_FAULTED;
        return OS_EDEVFAULT;
    }

    DEBUG("brcmstb-i2c: %s is set up, %u Hz", engine->Name, engine->BusHz);
    engine->State = BSC_ENGINE_READY;
    return OS_EOK;
}

/******************************************************************************
 * One step.
 *****************************************************************************/

// Sleeps and looks at DONE until it has the wanted value (0 or
// BSC_ENABLE_DONE), for at most BSC_STEP_LIMIT_US and never past messageEndUs.
// The last look comes after the last sleep, so a job that slept too long
// does not miss a step that ended meanwhile. Returns OS_ETIMEOUT at the
// limit. A clock that can't be read ends the wait with OS_EUNKNOWN, as the job
// could not sleep and would spin.
static oserr_t
__PollDone(
    _InOut_ BscEngine_t* engine,
    _In_    uint32_t     wanted,
    _In_    uint64_t     messageEndUs)
{
    uint64_t endUs = DDKGetTimeUs(OSTimeSource_MONOTONIC) + BSC_STEP_LIMIT_US;
    uint64_t nowUs;

    if (endUs > messageEndUs) {
        endUs = messageEndUs;
    }

    for (;;) {
        nowUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);
        if ((__Read(engine, BSC_ENABLE) & BSC_ENABLE_DONE) == wanted) {
            return OS_EOK;
        }
        if (nowUs >= endUs) {
            return OS_ETIMEOUT;
        }

        if (usched_job_sleep_us(__POLL_PAUSE_US) != 0) {
            if (__FirstTime(engine, BSC_LOGGED_REGISTER)) {
                ERROR("brcmstb-i2c: %s: sleeping between two polls failed (%i), later failures are not logged",
                      engine->Name, errno);
            }
            return OS_EUNKNOWN;
        }
    }
}

// Waits for the end of the running step. This is the one place that changes
// when a step ends with an interrupt: the wait then sleeps on the interrupt's
// event with the same two limits. The step is started with the interrupt
// enabled in the controller already.
static oserr_t
__WaitStep(
    _InOut_ BscEngine_t* engine,
    _In_    uint64_t     messageEndUs)
{
    return __PollDone(engine, BSC_ENABLE_DONE, messageEndUs);
}

// Writes the bytes of a step into the data registers. Unused bytes of the
// last register are 0.
static oserr_t
__WriteStepData(
    _InOut_ BscEngine_t*   engine,
    _In_    const uint8_t* data,
    _In_    uint32_t       length)
{
    uint32_t i;
    uint32_t j;
    oserr_t  status;

    for (i = 0; i < length; i += BSC_DATA_REGISTER_BYTES) {
        uint32_t word = 0;

        for (j = 0; j < BSC_DATA_REGISTER_BYTES && i + j < length; j++) {
            word |= (uint32_t)data[i + j] << (j * 8U);
        }

        status = __Write(engine, BSC_DATA_IN(i / BSC_DATA_REGISTER_BYTES), word);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

static void
__ReadStepData(
    _In_  BscEngine_t* engine,
    _Out_ uint8_t*     data,
    _In_  uint32_t     length)
{
    uint32_t i;
    uint32_t j;

    for (i = 0; i < length; i += BSC_DATA_REGISTER_BYTES) {
        uint32_t word = __Read(engine, BSC_DATA_OUT(i / BSC_DATA_REGISTER_BYTES));

        for (j = 0; j < BSC_DATA_REGISTER_BYTES && i + j < length; j++) {
            data[i + j] = (uint8_t)(word >> (j * 8U));
        }
    }
}

// Programs a step of the message at its Moved position and starts it. Linux
// enables the interrupt of the controller for every step, also when it polls,
// so the driver does the same. On the BCM2712 the line stays masked in
// bsc_irq as long as no driver has taken it.
static oserr_t
__StartStep(
    _InOut_ BscEngine_t*        engine,
    _In_    const BscMessage_t* message,
    _In_    uint32_t            length,
    _In_    uint32_t            conditions)
{
    uint32_t control = engine->SpeedBits | BSC_CONTROL_INTERRUPT_ENABLE;
    uint32_t address = message->Address << BSC_ADDRESS_SHIFT;
    oserr_t  status;

    if (message->Direction == BSC_READ) {
        control |= BSC_CONTROL_READ;
        address |= BSC_ADDRESS_READ;
    }

    if (message->Moved == 0) {
        status = __Write(engine, BSC_CHIP_ADDRESS, address);
        if (status != OS_EOK) {
            return status;
        }
    }

    status = __Write(engine, BSC_COUNT, length);
    if (status != OS_EOK) {
        return status;
    }

    if (message->Direction == BSC_WRITE) {
        status = __WriteStepData(engine, message->Source + message->Moved, length);
        if (status != OS_EOK) {
            return status;
        }
    }

    status = __Write(engine, BSC_CONTROL, control);
    if (status != OS_EOK) {
        return status;
    }
    return __Write(engine, BSC_ENABLE, conditions | BSC_ENABLE_START);
}

// Ends a step: the interrupt goes off, and count and enable go to 0, which
// also clears DONE and NACK. Every write is tried, and the first error is the
// answer.
static oserr_t
__EndStep(
    _InOut_ BscEngine_t* engine)
{
    oserr_t controlStatus;
    oserr_t countStatus;
    oserr_t enableStatus;

    controlStatus = __Write(engine, BSC_CONTROL, engine->SpeedBits);
    countStatus = __Write(engine, BSC_COUNT, 0);
    enableStatus = __Write(engine, BSC_ENABLE, 0);

    if (controlStatus != OS_EOK) {
        return controlStatus;
    }
    if (countStatus != OS_EOK) {
        return countStatus;
    }
    return enableStatus;
}

// Runs one step of a message and moves its bytes. resultOut tells how the
// step ended on the bus, when the answer is OS_EOK.
static oserr_t
__RunStep(
    _InOut_ BscEngine_t*    engine,
    _InOut_ BscMessage_t*   message,
    _In_    uint32_t        length,
    _In_    uint32_t        conditions,
    _In_    uint64_t        messageEndUs,
    _Out_   enum BscResult* resultOut)
{
    uint32_t enable = 0;
    oserr_t  status;
    oserr_t  endStatus;

    *resultOut = BSC_RESULT_SUCCESS;
    status = __PollDone(engine, 0, messageEndUs);
    if (status == OS_ETIMEOUT) {
        *resultOut = BSC_RESULT_BUSY;
        return OS_EOK;
    }
    if (status != OS_EOK) {
        return status;
    }

    status = __StartStep(engine, message, length, conditions);
    if (status == OS_EOK) {
        status = __WaitStep(engine, messageEndUs);
    }

    // NACK is only valid for a step that ended, and __EndStep clears it.
    if (status == OS_EOK) {
        enable = __Read(engine, BSC_ENABLE);
    }

    endStatus = __EndStep(engine);
    if (status == OS_ETIMEOUT) {
        *resultOut = BSC_RESULT_TIMEOUT;
        return endStatus;
    }
    if (status != OS_EOK) {
        return status;
    }
    if (endStatus != OS_EOK) {
        return endStatus;
    }

    if (enable & BSC_ENABLE_NACK) {
        *resultOut = BSC_RESULT_NACK;
        return OS_EOK;
    }

    if (message->Direction == BSC_READ) {
        __ReadStepData(engine, message->Target + message->Moved, length);
    }
    message->Moved += length;
    return OS_EOK;
}

/******************************************************************************
 * Messages and transfers.
 *****************************************************************************/

// The bus conditions of the next step, by the table at the top of this file.
static uint32_t
__StepConditions(
    _In_ const BscMessage_t* message,
    _In_ uint32_t            length,
    _In_ bool                lastMessage)
{
    uint32_t conditions = 0;

    if (message->Moved != 0) {
        conditions |= BSC_ENABLE_NO_START;
    }
    if (message->Moved + length < message->Length) {
        conditions |= BSC_ENABLE_NO_STOP;
    } else if (!lastMessage) {
        conditions |= BSC_ENABLE_NO_STOP | BSC_ENABLE_RESTART;
    }
    return conditions;
}

static oserr_t
__RunMessage(
    _InOut_ BscEngine_t*    engine,
    _InOut_ BscMessage_t*   message,
    _In_    bool            lastMessage,
    _Out_   enum BscResult* resultOut)
{
    uint64_t messageEndUs;
    uint32_t length;
    oserr_t  status;

    // The step limit alone would let a long message take 100 ms for each of
    // its steps, so the message has a limit of its own.
    messageEndUs = DDKGetTimeUs(OSTimeSource_MONOTONIC) + BscMessageLimitUs(message->Length, engine->BusHz);

    *resultOut = BSC_RESULT_SUCCESS;
    while (message->Moved < message->Length) {
        length = message->Length - message->Moved;
        if (length > BSC_STEP_BYTES) {
            length = BSC_STEP_BYTES;
        }

        status = __RunStep(engine, message, length, __StepConditions(message, length, lastMessage),
                           messageEndUs, resultOut);
        if (status != OS_EOK || *resultOut != BSC_RESULT_SUCCESS) {
            return status;
        }
    }
    return OS_EOK;
}

// Checks a transfer before any register access.
static oserr_t
__CheckTransfer(
    _In_ const BscTransfer_t* transfer)
{
    uint32_t i;

    if (transfer->Messages == NULL || transfer->Count == 0) {
        return OS_EINVALPARAMS;
    }

    for (i = 0; i < transfer->Count; i++) {
        const BscMessage_t* message = &transfer->Messages[i];
        const uint8_t*      data = message->Direction == BSC_READ ? message->Target : message->Source;

        if (message->Address > __ADDRESS_LAST || message->Length == 0 || data == NULL) {
            return OS_EINVALPARAMS;
        }
        if (i + 1 < transfer->Count && message->Length > BSC_STEP_BYTES) {
            return OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

oserr_t
BscEngineTransfer(
    _InOut_ BscEngine_t*   engine,
    _InOut_ BscTransfer_t* transfer)
{
    uint32_t i;
    oserr_t  status;

    transfer->Result = BSC_RESULT_SUCCESS;
    transfer->Completed = 0;

    status = __CheckTransfer(transfer);
    if (status != OS_EOK) {
        return status;
    }

    for (i = 0; i < transfer->Count; i++) {
        transfer->Messages[i].Moved = 0;
    }

    status = __BringUpEngine(engine);
    if (status != OS_EOK) {
        return status;
    }

    for (i = 0; i < transfer->Count; i++) {
        BscMessage_t* message = &transfer->Messages[i];

        status = __RunMessage(engine, message, i + 1 == transfer->Count, &transfer->Result);
        if (status != OS_EOK) {
            return status;
        }

        if (transfer->Result != BSC_RESULT_SUCCESS) {
            // An output without a monitor gives a NACK at every read, so
            // each kind of failure is logged once for a controller.
            if (__FirstTime(engine, 1U << transfer->Result)) {
                DEBUG("brcmstb-i2c: %s address 0x%x: %s after %u of %u bytes (the first of its kind, "
                      "later ones are not logged)", engine->Name, message->Address,
                      __ResultName(transfer->Result), message->Moved, message->Length);
            }
            return OS_EOK;
        }
        transfer->Completed++;
    }
    return OS_EOK;
}
