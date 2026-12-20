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
 * GENI I2C engine: the register work for one serial engine in FIFO mode. See
 * engine.h. The sequence follows Linux's i2c-qcom-geni.c in FIFO mode: one
 * command per message, STOP_STRETCH on every message but the last, the TX
 * watermark set to 1 word, the receive FIFO drained by its word count, and
 * cancel then abort after an error or a timeout. Unlike Linux, the transmit
 * FIFO is filled to its free word count, not with a fixed depth - 1 words,
 * as the FIFO work runs in the module after the fast handler has cleared the
 * events, and a watermark event can be set again in between.
 */

#include <ddk/utils.h>

#include "engine.h"
#include "registers.h"

// The offset of each register of enum GeniSavedRegister.
static const uint32_t g_savedOffsets[GENI_SAVED_COUNT] = {
    [GENI_SAVED_M_CLK_CFG]        = GENI_SER_M_CLK_CFG,
    [GENI_SAVED_SCL_COUNTERS]     = SE_I2C_SCL_COUNTERS,
    [GENI_SAVED_TX_PACKING_CFG0]  = SE_GENI_TX_PACKING_CFG0,
    [GENI_SAVED_TX_PACKING_CFG1]  = SE_GENI_TX_PACKING_CFG1,
    [GENI_SAVED_RX_PACKING_CFG0]  = SE_GENI_RX_PACKING_CFG0,
    [GENI_SAVED_RX_PACKING_CFG1]  = SE_GENI_RX_PACKING_CFG1,
    [GENI_SAVED_BYTE_GRAN]        = SE_GENI_BYTE_GRAN,
    [GENI_SAVED_RX_WATERMARK]     = SE_GENI_RX_WATERMARK_REG,
    [GENI_SAVED_RX_RFR_WATERMARK] = SE_GENI_RX_RFR_WATERMARK_REG,
    [GENI_SAVED_TX_WATERMARK]     = SE_GENI_TX_WATERMARK_REG,
    [GENI_SAVED_DMA_MODE_EN]      = SE_GENI_DMA_MODE_EN,
    [GENI_SAVED_GSI_EVENT_EN]     = SE_GSI_EVENT_EN,
    [GENI_SAVED_S_IRQ_EN]         = SE_GENI_S_IRQ_EN,
    [GENI_SAVED_M_IRQ_EN]         = SE_GENI_M_IRQ_EN,
    [GENI_SAVED_SE_IRQ_EN]        = SE_IRQ_EN
};

// The widest FIFO word this driver packs: 4 bytes of 8 bits.
#define __FIFO_WORD_BITS 32U

// Writing all ones to a CLEAR register clears every event.
#define __CLEAR_ALL 0xFFFFFFFFU

static uint32_t
__Read(
    _In_ GeniEngine_t* engine,
    _In_ uint32_t      offset)
{
    return (uint32_t)DeviceIoRead(engine->Registers, offset, GENI_REGISTER_SIZE);
}

static oserr_t
__Write(
    _In_ GeniEngine_t* engine,
    _In_ uint32_t      offset,
    _In_ uint32_t      value)
{
    return DeviceIoWrite(engine->Registers, offset, value, GENI_REGISTER_SIZE);
}

// Tells whether a line of the engine is due: true the first time only.
static bool
__FirstTime(
    _InOut_ GeniEngine_t* engine,
    _In_    uint32_t      line)
{
    if (engine->Logged & line) {
        return false;
    }
    engine->Logged |= line;
    return true;
}

// Writes a list of registers in order. Every write is tried, and the first
// error is returned.
static oserr_t
__WriteAll(
    _In_ GeniEngine_t*   engine,
    _In_ const uint32_t* offsets,
    _In_ const uint32_t* values,
    _In_ uint32_t        count)
{
    oserr_t  first = OS_EOK;
    oserr_t  status;
    uint32_t i;

    for (i = 0; i < count; i++) {
        status = __Write(engine, offsets[i], values[i]);
        if (status != OS_EOK && first == OS_EOK) {
            first = status;
        }
    }
    return first;
}

void
GeniEngineReadIdentity(
    _In_  DeviceIo_t*     registers,
    _Out_ GeniIdentity_t* identity)
{
    // The order is the order the loader's diagnostics page read them in.
    identity->FirmwareRevision = (uint32_t)DeviceIoRead(registers, GENI_FW_REVISION_RO, GENI_REGISTER_SIZE);
    identity->InterfaceDisable = (uint32_t)DeviceIoRead(registers, GENI_IF_DISABLE_RO, GENI_REGISTER_SIZE);
    identity->HardwareParameters0 = (uint32_t)DeviceIoRead(registers, SE_HW_PARAM_0, GENI_REGISTER_SIZE);
    identity->HardwareParameters1 = (uint32_t)DeviceIoRead(registers, SE_HW_PARAM_1, GENI_REGISTER_SIZE);

    identity->Protocol = (identity->FirmwareRevision >> GENI_FW_PROTOCOL_SHIFT) & GENI_FW_PROTOCOL_MASK;
    identity->TxWidth = (identity->HardwareParameters0 >> GENI_FIFO_WIDTH_SHIFT) & GENI_FIFO_WIDTH_MASK;
    identity->TxDepth = (identity->HardwareParameters0 >> GENI_FIFO_DEPTH_SHIFT) & GENI_FIFO_DEPTH_MASK;
    identity->RxWidth = (identity->HardwareParameters1 >> GENI_FIFO_WIDTH_SHIFT) & GENI_FIFO_WIDTH_MASK;
    identity->RxDepth = (identity->HardwareParameters1 >> GENI_FIFO_DEPTH_SHIFT) & GENI_FIFO_DEPTH_MASK;
}

enum GeniIdentityVerdict
GeniEngineCheckIdentity(
    _In_ const GeniIdentity_t* identity)
{
    if (identity->Protocol != GENI_PROTOCOL_I2C) {
        return GENI_IDENTITY_NOT_I2C;
    }

    if (identity->InterfaceDisable & GENI_FIFO_IF_DISABLE) {
        return GENI_IDENTITY_FIFO_OFF;
    }

    // The TX watermark is 1 word, so a FIFO needs at least 2 words for the
    // event to mean anything. The packing assumes 32-bit words.
    if (identity->TxWidth != __FIFO_WORD_BITS || identity->RxWidth != __FIFO_WORD_BITS ||
        identity->TxDepth < 2 || identity->RxDepth < 2) {
        return GENI_IDENTITY_FIFO_UNUSABLE;
    }
    return GENI_IDENTITY_USABLE;
}

bool
GeniTimingValid(
    _In_ const GeniTiming_t* timing)
{
    if (timing->BusHz == 0 || timing->ClockDivider == 0 || timing->ClockDivider > GENI_CLK_DIV_MASK) {
        return false;
    }

    if (timing->CycleCount == 0 || timing->HighCount > GENI_SCL_COUNT_MASK ||
        timing->LowCount > GENI_SCL_COUNT_MASK || timing->CycleCount > GENI_SCL_COUNT_MASK) {
        return false;
    }
    return true;
}

// Number of register writes in GeniEngineSetup.
#define __SETUP_WRITES 19U

oserr_t
GeniEngineSetup(
    _InOut_ GeniEngine_t*       engine,
    _In_    const GeniTiming_t* timing)
{
    uint32_t i;
    uint32_t offsets[__SETUP_WRITES];
    uint32_t values[__SETUP_WRITES];

    for (i = 0; i < GENI_SAVED_COUNT; i++) {
        engine->Saved.Values[i] = __Read(engine, g_savedOffsets[i]);
    }

    // Events off and cleared first, so nothing below can raise the line.
    // The secondary sequencer and the DMA side are not used by I2C. Their
    // events are cleared so a value firmware left can't hold the line high.
    i = 0;
    offsets[i] = SE_GENI_M_IRQ_EN;    values[i++] = 0;
    offsets[i] = SE_GENI_S_IRQ_EN;    values[i++] = 0;
    offsets[i] = SE_GENI_M_IRQ_CLEAR; values[i++] = __CLEAR_ALL;
    offsets[i] = SE_GENI_S_IRQ_CLEAR; values[i++] = __CLEAR_ALL;
    offsets[i] = SE_DMA_TX_IRQ_CLR;   values[i++] = __CLEAR_ALL;
    offsets[i] = SE_DMA_RX_IRQ_CLR;   values[i++] = __CLEAR_ALL;
    offsets[i] = SE_GSI_EVENT_EN;     values[i++] = 0;
    offsets[i] = SE_GENI_DMA_MODE_EN; values[i++] = engine->Saved.Values[GENI_SAVED_DMA_MODE_EN] & ~GENI_DMA_MODE_EN;
    offsets[i] = SE_IRQ_EN;           values[i++] = GENI_SE_M_IRQ_EN;

    // Four bytes per word, and the FIFO levels at which the engine asks for
    // service. The receive watermark one word below full gives the driver a
    // word of room before the engine stretches the clock. RFR (ready for
    // receive) at full depth lets the engine fill the whole FIFO. The TX
    // watermark stays 0 (no event) until a write starts.
    offsets[i] = SE_GENI_TX_PACKING_CFG0;      values[i++] = GENI_PACKING_CFG0;
    offsets[i] = SE_GENI_TX_PACKING_CFG1;      values[i++] = GENI_PACKING_CFG1;
    offsets[i] = SE_GENI_RX_PACKING_CFG0;      values[i++] = GENI_PACKING_CFG0;
    offsets[i] = SE_GENI_RX_PACKING_CFG1;      values[i++] = GENI_PACKING_CFG1;
    offsets[i] = SE_GENI_BYTE_GRAN;            values[i++] = GENI_BYTE_GRAN_8;
    offsets[i] = SE_GENI_RX_WATERMARK_REG;     values[i++] = engine->RxDepth - 1;
    offsets[i] = SE_GENI_RX_RFR_WATERMARK_REG; values[i++] = engine->RxDepth;
    offsets[i] = SE_GENI_TX_WATERMARK_REG;     values[i++] = 0;

    // The serial clock divider and the SCL counts set the bus speed. The
    // source clock level (SE_GENI_CLK_SEL) stays as firmware chose it.
    offsets[i] = GENI_SER_M_CLK_CFG;
    values[i++] = (timing->ClockDivider << GENI_CLK_DIV_SHIFT) | GENI_SER_CLK_EN;
    offsets[i] = SE_I2C_SCL_COUNTERS;
    values[i++] = (timing->HighCount << GENI_SCL_HIGH_SHIFT) |
                  (timing->LowCount << GENI_SCL_LOW_SHIFT) | timing->CycleCount;
    return __WriteAll(engine, offsets, values, i);
}

oserr_t
GeniEngineQuiet(
    _InOut_ GeniEngine_t* engine)
{
    static const uint32_t offsets[] = {
        SE_GENI_M_IRQ_EN, SE_GENI_S_IRQ_EN, SE_GENI_M_IRQ_CLEAR, SE_GENI_S_IRQ_CLEAR
    };
    static const uint32_t values[] = { 0, 0, __CLEAR_ALL, __CLEAR_ALL };

    return __WriteAll(engine, offsets, values, sizeof(offsets) / sizeof(offsets[0]));
}

oserr_t
GeniEngineRestore(
    _InOut_ GeniEngine_t* engine)
{
    return __WriteAll(engine, g_savedOffsets, engine->Saved.Values, GENI_SAVED_COUNT);
}

oserr_t
GeniEngineStart(
    _InOut_ GeniEngine_t*  engine,
    _InOut_ GeniMessage_t* message,
    _In_    uint32_t       address,
    _In_    enum GeniBusEnd end)
{
    uint32_t opcode = message->Kind == GENI_MESSAGE_READ ? GENI_I2C_READ : GENI_I2C_WRITE;
    uint32_t lengthRegister = message->Kind == GENI_MESSAGE_READ ? SE_I2C_RX_TRANS_LEN : SE_I2C_TX_TRANS_LEN;
    uint32_t parameters;
    oserr_t  status;

    message->Moved = 0;
    message->BusLength = 0;
    message->Reasons = 0;
    message->Result = GENI_RESULT_SUCCESS;
    message->State = GENI_MESSAGE_IDLE;

    parameters = (address & GENI_I2C_ADDRESS_MASK) << GENI_I2C_ADDRESS_SHIFT;
    if (end == GENI_BUS_KEEP) {
        parameters |= GENI_I2C_STOP_STRETCH;
    }

    // Events of an earlier command are cleared before this one may raise the
    // line.
    status = __Write(engine, SE_GENI_M_IRQ_CLEAR, __CLEAR_ALL);
    if (status != OS_EOK) {
        return status;
    }

    status = __Write(engine, SE_GENI_M_IRQ_EN, GENI_M_EVENTS);
    if (status != OS_EOK) {
        return status;
    }

    status = __Write(engine, lengthRegister, message->Length);
    if (status != OS_EOK) {
        return status;
    }

    // From the command write on, the engine runs the message. The state
    // changes first, so a failed write below still ends in a cancel.
    engine->Message = message;
    message->State = GENI_MESSAGE_RUNNING;
    status = __Write(engine, SE_GENI_M_CMD0, (opcode << GENI_M_OPCODE_SHIFT) | (parameters & GENI_M_PARAMS_MASK));
    if (status != OS_EOK) {
        return status;
    }

    // The TX watermark event comes at once, as the FIFO is empty, and asks
    // for the first words. The engine stretches the clock until they come.
    if (message->Kind == GENI_MESSAGE_WRITE) {
        status = __Write(engine, SE_GENI_TX_WATERMARK_REG, 1);
    }
    return status;
}

// Turns the TX watermark event off. A failure only gives extra events until
// the message ends.
static void
__TxWatermarkOff(
    _InOut_ GeniEngine_t* engine)
{
    if (__Write(engine, SE_GENI_TX_WATERMARK_REG, 0) != OS_EOK &&
        __FirstTime(engine, GENI_ENGINE_LOGGED_WATERMARK)) {
        WARNING("geni-i2c: %s: turning the TX watermark off failed, later failures are not logged", engine->Name);
    }
}

// Packs words into the free part of the transmit FIFO. The free part is
// read from the FIFO's word count, so a watermark event that was set before
// an earlier fill can never overfill it. The watermark goes to 0 once the
// last byte is in, which turns the event off.
static void
__FillTx(
    _InOut_ GeniEngine_t*  engine,
    _InOut_ GeniMessage_t* message)
{
    uint32_t used;
    uint32_t words;
    uint32_t word;
    uint32_t byte;

    used = __Read(engine, SE_GENI_TX_FIFO_STATUS) & GENI_TX_FIFO_WORDS_MASK;
    if (used >= engine->TxDepth) {
        return;
    }

    for (words = 0; words < engine->TxDepth - used && message->Moved < message->Length; words++) {
        word = 0;
        for (byte = 0; byte < GENI_BYTES_PER_WORD && message->Moved < message->Length; byte++) {
            word |= (uint32_t)message->Source[message->Moved++] << (byte * 8U);
        }

        if (__Write(engine, SE_GENI_TX_FIFOn, word) != OS_EOK) {
            // The engine waits for bytes it will never get, so the message
            // ends by its time limit.
            if (__FirstTime(engine, GENI_ENGINE_LOGGED_FIFO_WRITE)) {
                WARNING("geni-i2c: %s: writing the transmit FIFO failed, later failures are not logged",
                        engine->Name);
            }
            return;
        }
    }

    // A watermark left on only gives extra events until the message ends.
    if (message->Moved == message->Length) {
        __TxWatermarkOff(engine);
    }
}

// Takes every word the receive FIFO holds. The last word of a read can hold
// fewer bytes than 4. Its other bytes are not data and are dropped, as are
// words after the end of the message.
static void
__DrainRx(
    _InOut_ GeniEngine_t*  engine,
    _InOut_ GeniMessage_t* message)
{
    uint32_t words;
    uint32_t word;
    uint32_t byte;
    uint32_t i;

    words = __Read(engine, SE_GENI_RX_FIFO_STATUS) & GENI_RX_FIFO_WORDS_MASK;
    if (words > engine->RxDepth) {
        words = engine->RxDepth;
    }

    for (i = 0; i < words; i++) {
        word = __Read(engine, SE_GENI_RX_FIFOn);
        for (byte = 0; byte < GENI_BYTES_PER_WORD && message != NULL && message->Moved < message->Length; byte++) {
            message->Target[message->Moved++] = (uint8_t)(word >> (byte * 8U));
        }
    }
}

// Turns the reason of a failed command into a result, as Linux's
// geni_i2c_irq does: the reason bits are only read when CMD_FAILURE is set,
// and the first error of a message is kept (geni_i2c_err). GP_IRQ_1 is a
// NACK. SE_GENI_M_GP_LENGTH 0 means on the address. A NACK after data counts
// as a refused written byte only for a write (geni_i2c_check_addr_data_nack).
// Linux sets no error for a NACK in a read, and none for a failure without a
// known reason. Here both are a bus error, so a failed command never reads as
// a success. On an error the TX watermark goes off, as in Linux's error
// branch, so no more bytes are asked for.
//
// The reason events are not turned on, but an event that is (a watermark)
// can bring the status in before CMD_FAILURE is set, and the fast handler
// clears all it took. So the reasons are gathered over the command and read
// together with CMD_FAILURE.
static void
__NoteFailure(
    _InOut_ GeniEngine_t*  engine,
    _InOut_ GeniMessage_t* message,
    _In_    uint32_t       events)
{
    message->Reasons |= events & GENI_M_FAILURE_REASONS;
    if (!(events & GENI_M_CMD_FAILURE) || message->Result != GENI_RESULT_SUCCESS) {
        return;
    }
    events |= message->Reasons;

    if (events & GENI_M_GP_IRQ_1) {
        message->BusLength = __Read(engine, SE_GENI_M_GP_LENGTH);
        if (message->BusLength == 0) {
            message->Result = GENI_RESULT_ADDRESS_NACK;
        } else if (message->Kind == GENI_MESSAGE_WRITE) {
            message->Result = GENI_RESULT_DATA_NACK;
        } else {
            message->Result = GENI_RESULT_BUS_ERROR;
        }
    } else if (events & GENI_M_GP_IRQ_3) {
        message->Result = GENI_RESULT_BUS_ERROR;
    } else if (events & GENI_M_GP_IRQ_4) {
        message->Result = GENI_RESULT_ARBITRATION_LOST;
    } else {
        // Overrun, illegal command, GP_IRQ_0 or no reason at all.
        message->Result = GENI_RESULT_BUS_ERROR;
    }

    if (message->Kind == GENI_MESSAGE_WRITE) {
        __TxWatermarkOff(engine);
    }
}

bool
GeniEngineService(
    _InOut_ GeniEngine_t* engine,
    _In_    uint32_t      events)
{
    GeniMessage_t*         message = engine->Message;
    enum GeniMessageState  stateBefore;
    enum GeniMessageResult resultBefore;

    // An event can come after the message ended, for example a watermark
    // that was latched while the line was masked. The events stay off.
    if (message == NULL) {
        return false;
    }
    stateBefore = message->State;
    resultBefore = message->Result;

    // The receive FIFO is drained on every event of a read, also while the
    // command is being stopped. A full FIFO stalls the engine, and words
    // left behind would belong to the next read.
    if (message->Kind == GENI_MESSAGE_READ) {
        __DrainRx(engine, message);
    }

    __NoteFailure(engine, message, events);
    if (message->Kind == GENI_MESSAGE_WRITE && (events & GENI_M_TX_FIFO_WATERMARK) &&
        message->State == GENI_MESSAGE_RUNNING && message->Result == GENI_RESULT_SUCCESS) {
        __FillTx(engine, message);
    }

    if ((events & GENI_M_CMD_DONE) && message->State == GENI_MESSAGE_RUNNING) {
        message->State = GENI_MESSAGE_FINISHED;
        if (message->Result == GENI_RESULT_SUCCESS && message->Moved != message->Length) {
            // The command ended without moving every byte and without saying
            // why. No closer status fits.
            message->Result = GENI_RESULT_BUS_ERROR;
        }
    }

    if ((events & GENI_M_CMD_CANCEL_DONE) && message->State == GENI_MESSAGE_CANCELLING) {
        message->State = GENI_MESSAGE_STOPPED;
    }

    if ((events & GENI_M_CMD_ABORT_DONE) &&
        (message->State == GENI_MESSAGE_CANCELLING || message->State == GENI_MESSAGE_ABORTING)) {
        message->State = GENI_MESSAGE_STOPPED;
    }

    // The fast handler turned the events off. They go back on while the
    // message still waits for the engine. The watermark events may have been
    // set again before the FIFO work above. They are cleared first, so they
    // only come back when their FIFO level still holds, as Linux clears them
    // after its FIFO work.
    if (message->State == GENI_MESSAGE_RUNNING || message->State == GENI_MESSAGE_CANCELLING ||
        message->State == GENI_MESSAGE_ABORTING) {
        if (__Write(engine, SE_GENI_M_IRQ_CLEAR, GENI_M_WATERMARKS) != OS_EOK ||
            __Write(engine, SE_GENI_M_IRQ_EN, GENI_M_EVENTS) != OS_EOK) {
            // Without its events the message ends by its time limit.
            if (__FirstTime(engine, GENI_ENGINE_LOGGED_EVENTS_ON)) {
                WARNING("geni-i2c: %s: turning the interrupt events back on failed, later failures are not logged",
                        engine->Name);
            }
        }
    }
    return message->State != stateBefore || message->Result != resultBefore;
}

void
GeniEngineReadEvents(
    _In_  GeniEngine_t* engine,
    _Out_ uint32_t*     status,
    _Out_ uint32_t*     enabled)
{
    *status = __Read(engine, SE_GENI_M_IRQ_STATUS);
    *enabled = __Read(engine, SE_GENI_M_IRQ_EN);
}

oserr_t
GeniEngineCancel(
    _InOut_ GeniEngine_t* engine)
{
    oserr_t status;

    engine->Message->State = GENI_MESSAGE_CANCELLING;
    status = __Write(engine, SE_GENI_M_IRQ_EN, GENI_M_EVENTS);
    if (status != OS_EOK) {
        return status;
    }
    return __Write(engine, SE_GENI_M_CMD_CTRL_REG, GENI_M_CMD_CANCEL);
}

oserr_t
GeniEngineAbort(
    _InOut_ GeniEngine_t* engine)
{
    oserr_t status;

    engine->Message->State = GENI_MESSAGE_ABORTING;
    status = __Write(engine, SE_GENI_M_IRQ_EN, GENI_M_EVENTS);
    if (status != OS_EOK) {
        return status;
    }
    return __Write(engine, SE_GENI_M_CMD_CTRL_REG, GENI_M_CMD_ABORT);
}

oserr_t
GeniEngineEnd(
    _InOut_ GeniEngine_t* engine)
{
    static const uint32_t offsets[] = {
        SE_GENI_M_IRQ_EN, SE_GENI_TX_WATERMARK_REG, SE_GENI_M_IRQ_CLEAR
    };
    static const uint32_t values[] = { 0, 0, __CLEAR_ALL };
    oserr_t status;

    status = __WriteAll(engine, offsets, values, sizeof(offsets) / sizeof(offsets[0]));

    // Words a cancelled read left in the FIFO are read and dropped.
    __DrainRx(engine, NULL);
    engine->Message = NULL;
    return status;
}
