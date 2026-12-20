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
 * GENI I2C engine: the register work for one serial engine in FIFO mode.
 * Nothing here locks or waits. The caller holds the module lock around every
 * call (see geni-i2c.h), except for GeniEngineRestore, which the teardown
 * job calls once no other job uses the engine.
 *
 * One message is one command of the primary sequencer: a write or a read at
 * one address. The engine starts it, the interrupt work moves its bytes
 * between the FIFOs and the message buffer, and the command ends with
 * CMD_DONE, an error, or a cancel or abort from the driver.
 */

#ifndef __GENI_ENGINE_H__
#define __GENI_ENGINE_H__

#include <ddk/io.h>
#include <os/osdefs.h>
#include <stdbool.h>

/**
 * @brief Where a timing row came from: the controller's CLKD package, or
 * the system's table when CLKD has no usable row for the bus speed.
 */
enum GeniTimingSource {
    GENI_TIMING_TABLE,
    GENI_TIMING_CLKD
};

/**
 * @brief The SCL timing for one bus speed, as a row of the controller's
 * CLKD package or as the table gives it.
 * BusHz is the bus speed, ClockDivider divides the engine's source clock,
 * and HighCount, LowCount and CycleCount are the SCL high, low and whole
 * period in cycles of the divided clock. Source says where the row came from.
 */
typedef struct GeniTiming {
    enum GeniTimingSource Source;
    uint32_t              BusHz;
    uint32_t              ClockDivider;
    uint32_t              HighCount;
    uint32_t              LowCount;
    uint32_t              CycleCount;
} GeniTiming_t;

/**
 * @brief The values of the identity registers and what they mean. Filled by
 * GeniEngineReadIdentity.
 */
typedef struct GeniIdentity {
    uint32_t FirmwareRevision;
    uint32_t InterfaceDisable;
    uint32_t HardwareParameters0;
    uint32_t HardwareParameters1;
    uint32_t Protocol;
    uint32_t TxDepth;
    uint32_t TxWidth;
    uint32_t RxDepth;
    uint32_t RxWidth;
} GeniIdentity_t;

/**
 * @brief Whether the driver can use an engine, from its identity.
 */
enum GeniIdentityVerdict {
    // I2C firmware, FIFO interface on, FIFOs of 32-bit words.
    GENI_IDENTITY_USABLE,
    // The engine runs other firmware than I2C.
    GENI_IDENTITY_NOT_I2C,
    // Firmware turned the FIFO interface off. Only GPI DMA could move data.
    GENI_IDENTITY_FIFO_OFF,
    // A FIFO depth of 0 or 1 word, or FIFO words that are not 32 bits wide.
    GENI_IDENTITY_FIFO_UNUSABLE
};

/**
 * @brief The configuration registers the driver changes, as indexes into
 * GeniSavedRegisters_t. engine.c has the offset of each. The order is the
 * order they are put back in: the interrupt routing comes last, so the line
 * only gets firmware's events back once everything else is in place.
 */
enum GeniSavedRegister {
    GENI_SAVED_M_CLK_CFG,
    GENI_SAVED_SCL_COUNTERS,
    GENI_SAVED_TX_PACKING_CFG0,
    GENI_SAVED_TX_PACKING_CFG1,
    GENI_SAVED_RX_PACKING_CFG0,
    GENI_SAVED_RX_PACKING_CFG1,
    GENI_SAVED_BYTE_GRAN,
    GENI_SAVED_RX_WATERMARK,
    GENI_SAVED_RX_RFR_WATERMARK,
    GENI_SAVED_TX_WATERMARK,
    GENI_SAVED_DMA_MODE_EN,
    GENI_SAVED_GSI_EVENT_EN,
    GENI_SAVED_S_IRQ_EN,
    GENI_SAVED_M_IRQ_EN,
    GENI_SAVED_SE_IRQ_EN,
    GENI_SAVED_COUNT
};

/**
 * @brief Values of the configuration registers before the driver changed
 * them, indexed by enum GeniSavedRegister.
 */
typedef struct GeniSavedRegisters {
    uint32_t Values[GENI_SAVED_COUNT];
} GeniSavedRegisters_t;

enum GeniMessageKind {
    GENI_MESSAGE_WRITE,
    GENI_MESSAGE_READ
};

/**
 * @brief How a message ends on the bus. GENI_BUS_KEEP ends the command
 * without a STOP, so the next message follows with a repeated START.
 */
enum GeniBusEnd {
    GENI_BUS_STOP,
    GENI_BUS_KEEP
};

/**
 * @brief Where a message is.
 * GENI_MESSAGE_RUNNING:  the command runs on the bus.
 * GENI_MESSAGE_FINISHED: CMD_DONE arrived. Result says how it went.
 * GENI_MESSAGE_CANCELLING, GENI_MESSAGE_ABORTING: the driver asked the engine
 * to stop the command and waits for the cancel or abort to finish.
 * GENI_MESSAGE_STOPPED:  the cancel or abort finished.
 */
enum GeniMessageState {
    GENI_MESSAGE_IDLE,
    GENI_MESSAGE_RUNNING,
    GENI_MESSAGE_FINISHED,
    GENI_MESSAGE_CANCELLING,
    GENI_MESSAGE_ABORTING,
    GENI_MESSAGE_STOPPED
};

/**
 * @brief How a message ended on the bus. The first error the engine reports
 * is kept. The values follow enum ctt_i2c_status of contracts/i2c.gr.
 */
enum GeniMessageResult {
    GENI_RESULT_SUCCESS = 0,
    GENI_RESULT_ADDRESS_NACK = 1,
    GENI_RESULT_DATA_NACK = 2,
    GENI_RESULT_TIMEOUT = 3,
    GENI_RESULT_BUS_ERROR = 4,
    GENI_RESULT_ARBITRATION_LOST = 5
};

/**
 * @brief One message of Length bytes. A write sends Source, a read fills
 * Target. Moved counts the bytes moved through the FIFO so far. BusLength is
 * SE_GENI_M_GP_LENGTH after a NACK on a written byte. Reasons gathers the
 * GENI_M_FAILURE_REASONS events seen since the command started.
 */
typedef struct GeniMessage {
    enum GeniMessageKind   Kind;
    const uint8_t*         Source;
    uint8_t*               Target;
    uint32_t               Length;
    uint32_t               Moved;
    uint32_t               BusLength;
    uint32_t               Reasons;
    enum GeniMessageState  State;
    enum GeniMessageResult Result;
} GeniMessage_t;

// Lines of the engine that are logged once per engine, as bits of
// GeniEngine_t.Logged. The register writes behind them can only fail for a
// bad argument, so each would repeat with every event.
#define GENI_ENGINE_LOGGED_FIFO_WRITE   0x1U
#define GENI_ENGINE_LOGGED_WATERMARK    0x2U
#define GENI_ENGINE_LOGGED_EVENTS_ON    0x4U

/**
 * @brief One engine. Name is the ACPI path for the log. Registers is the
 * mapped register range. TxDepth and RxDepth come from the identity. Message
 * is the running message, or NULL. Logged holds GENI_ENGINE_LOGGED_* bits.
 */
typedef struct GeniEngine {
    const char*          Name;
    DeviceIo_t*          Registers;
    uint32_t             TxDepth;
    uint32_t             RxDepth;
    GeniSavedRegisters_t Saved;
    GeniMessage_t*       Message;
    uint32_t             Logged;
} GeniEngine_t;

/**
 * @brief Read the four identity registers, 32 bits each, and decode them.
 * These are the first reads of the engine's registers. The caller logs the
 * line that names the engine before calling this.
 * @param registers Mapped register range of the engine.
 * @param identity  Receives the values.
 */
__EXTERN void
GeniEngineReadIdentity(
    _In_  DeviceIo_t*     registers,
    _Out_ GeniIdentity_t* identity);

/**
 * @brief Decide whether the driver can use an engine with this identity.
 * @param identity Values from GeniEngineReadIdentity.
 * @return The verdict.
 */
__EXTERN enum GeniIdentityVerdict
GeniEngineCheckIdentity(
    _In_ const GeniIdentity_t* identity);

/**
 * @brief Save the configuration registers the driver changes, then set the
 * engine up for FIFO transfers: every interrupt event off and cleared, the
 * DMA and GSI paths off, only the primary sequencer on the engine's line,
 * the packing of four bytes per word, the watermarks and the SCL timing.
 * Clocks, pins and the engine's firmware are not touched.
 * @param engine Engine with Registers, TxDepth and RxDepth set.
 * @param timing SCL timing to program. Must pass GeniTimingValid.
 * @return OS_EOK, or the error of the first register write that failed. The
 *         saved values are valid either way.
 */
__EXTERN oserr_t
GeniEngineSetup(
    _InOut_ GeniEngine_t*       engine,
    _In_    const GeniTiming_t* timing);

/**
 * @brief Turn every interrupt event of the engine off and clear what is
 * pending, so the engine's line goes low. Used before the interrupt is
 * removed.
 * @param engine Engine set up with GeniEngineSetup.
 * @return OS_EOK, or the error of the first write that failed.
 */
__EXTERN oserr_t
GeniEngineQuiet(
    _InOut_ GeniEngine_t* engine);

/**
 * @brief Put the saved configuration registers back. The engine must be idle
 * and quiet. Every register is tried.
 * @param engine Engine set up with GeniEngineSetup.
 * @return OS_EOK, or the error of the first write that failed.
 */
__EXTERN oserr_t
GeniEngineRestore(
    _InOut_ GeniEngine_t* engine);

/**
 * @brief Check that a timing row fits the engine's fields.
 * @return true when it fits.
 */
__EXTERN bool
GeniTimingValid(
    _In_ const GeniTiming_t* timing);

/**
 * @brief Start a message on the bus. Sets the length, writes the command and
 * turns the interrupt events on. For a write the TX watermark event then
 * asks for the first bytes.
 * @param engine    Idle engine.
 * @param message   Message with Kind, Source or Target, and Length set. Length
 *                  must be at least 1.
 * @param address   7-bit target address.
 * @param end       GENI_BUS_KEEP to keep the bus for a following message.
 * @return OS_EOK, or the error of the register write that failed. On failure
 *         the message is running only when the command write was reached.
 */
__EXTERN oserr_t
GeniEngineStart(
    _InOut_ GeniEngine_t*  engine,
    _InOut_ GeniMessage_t* message,
    _In_    uint32_t       address,
    _In_    enum GeniBusEnd end);

/**
 * @brief Handle the interrupt events the fast handler took: move bytes
 * between the FIFOs and the message, note errors, and see whether the
 * command, a cancel or an abort has finished. Turns the events back on while
 * the message still waits for one of them.
 * @param engine Engine with a message, or none for a late event.
 * @param events SE_GENI_M_IRQ_STATUS as the fast handler read it.
 * @return true when the message changed its state or got an error.
 */
__EXTERN bool
GeniEngineService(
    _InOut_ GeniEngine_t* engine,
    _In_    uint32_t      events);

/**
 * @brief Read the engine's events and which of them raise its line, to tell
 * whether an interrupt should have come.
 * @param engine  Engine set up with GeniEngineSetup.
 * @param status  Receives SE_GENI_M_IRQ_STATUS.
 * @param enabled Receives SE_GENI_M_IRQ_EN.
 */
__EXTERN void
GeniEngineReadEvents(
    _In_  GeniEngine_t* engine,
    _Out_ uint32_t*     status,
    _Out_ uint32_t*     enabled);

/**
 * @brief Ask the engine to cancel the running command. The message moves to
 * GENI_MESSAGE_CANCELLING, and CMD_CANCEL ends it.
 * @return OS_EOK, or the error of the register write that failed.
 */
__EXTERN oserr_t
GeniEngineCancel(
    _InOut_ GeniEngine_t* engine);

/**
 * @brief Ask the engine to abort the running command, after a cancel that
 * did not finish. The message moves to GENI_MESSAGE_ABORTING, and CMD_ABORT
 * ends it.
 * @return OS_EOK, or the error of the register write that failed.
 */
__EXTERN oserr_t
GeniEngineAbort(
    _InOut_ GeniEngine_t* engine);

/**
 * @brief Finish a message: turn the events and the TX watermark off and
 * empty the receive FIFO of bytes a stopped read left behind, so the next
 * read starts clean. The engine has no message afterwards.
 * @return OS_EOK, or the error of the first write that failed.
 */
__EXTERN oserr_t
GeniEngineEnd(
    _InOut_ GeniEngine_t* engine);

#endif //!__GENI_ENGINE_H__
