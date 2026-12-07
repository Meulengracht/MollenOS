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
 * SD host contract. This is the interface between the card protocol layer
 * (SD and MMC logic) and a host controller engine such as SDHCI. The card
 * layer builds requests and bus settings. The host engine runs them on one
 * physical slot. Nothing here names a controller register, so another host
 * controller can implement the same contract.
 *
 * Execution model: each controller has one worker, and it runs one thing at
 * a time, either a scheduled work function or a request completion. A host
 * event (SDHostEventFn) is a third kind of step and also runs alone. Nothing
 * in the card layer blocks or waits. A procedure with several steps, such as
 * card setup, is a chain: each completion or work function starts the next
 * step and returns. A delay between steps (the power-up wait, the pause
 * between ACMD41 attempts, a retry after a short device pool) is a Schedule
 * call with a delay, never a sleep.
 *
 * Threading: every operation in SDHostOperations_t is called from the
 * controller's single worker thread, which also delivers completions. The one
 * exception is Schedule, which any job may call, for example an IPC handler
 * that hands a storage request over to the worker. Never call any of them
 * from the fast interrupt handler.
 */

#ifndef __SD_HOST_H__
#define __SD_HOST_H__

#include <os/osdefs.h>
#include <os/types/dma.h>

// Forward declarations for DMA and host structures.
struct DMAContext;
struct DMABuffer;
struct SDHost;
struct SDRequest;
struct SDWork;

// Bus width bits for SDHostLimits_t.BusWidths.
#define SD_HOST_BUS_WIDTH_1 0x1U
#define SD_HOST_BUS_WIDTH_4 0x2U
#define SD_HOST_BUS_WIDTH_8 0x4U

// Bus timing mode. Each value has a bit in SDHostLimits_t.Timings, made by
// SDBusTimingBit, so the values must stay below 32. A later timing, such as
// plain MMC HS400, adds one value here and its SD_HOST_TIMING_* bit below.
enum SDBusTiming {
    // Default timing: up to 25 MHz on SD and 26 MHz on MMC. Valid at both
    // signaling voltages. An SD card stays at default timing right after its
    // switch to 1.8 V until setup picks an SD UHS timing.
    SDBusTimingDefault = 0,
    // High speed samples on the other clock edge and allows up to 50 MHz on
    // SD and 52 MHz on MMC.
    SDBusTimingHighSpeed = 1,
    // MMC HS200: up to 200 MHz on four or eight data lines, with the lines
    // signaling at 1.8 V. At this rate the host cannot use a fixed sampling
    // point, so it must tune it (SDDataTuning) before any data moves.
    SDBusTimingMmcHs200 = 2,
    // MMC HS400 with enhanced strobe (eMMC 5.1): up to 200 MHz on eight data
    // lines at 1.8 V, with data on both clock edges. That is twice the data
    // rate of HS200. The device sends a strobe signal along with its data
    // and its responses, and the host must sample both with that strobe. So
    // the host needs no tuning, and the timing is never in
    // SDHostLimits_t.TuningTimings. A SetBus call with this timing always
    // names eight data lines and 1.8 V, and it turns the host's strobe
    // sampling on. Plain HS400, which tunes at HS200 first and has no
    // strobe for responses, would be a timing value of its own, because a
    // host and a board can support one without the other.
    SDBusTimingMmcHs400Es = 3,
    // The five SD UHS-I timings. An SD card reaches them only after it has
    // switched its lines from 3.3 V to 1.8 V (CMD11, see SetBus), and each
    // one comes only with 1.8 V and four data lines. Setup selects one with
    // CMD6 in function group 1 (the access mode).
    // SD UHS SDR12: up to 25 MHz, data on one clock edge.
    SDBusTimingSdSdr12 = 4,
    // SD UHS SDR25: up to 50 MHz, data on one clock edge.
    SDBusTimingSdSdr25 = 5,
    // SD UHS SDR50: up to 100 MHz, data on one clock edge. Some hosts must
    // tune their sampling point at this rate and some need not, so the host
    // says which in SDHostLimits_t.TuningTimings.
    SDBusTimingSdSdr50 = 6,
    // SD UHS DDR50: up to 50 MHz, data on both clock edges. The host decides
    // whether it tunes at this timing (SDHostLimits_t.TuningTimings).
    SDBusTimingSdDdr50 = 7,
    // SD UHS SDR104: up to 208 MHz, data on one clock edge. Like HS200, the
    // host must tune its sampling point before any data moves.
    SDBusTimingSdSdr104 = 8
};

/**
 * @brief The bit of a bus timing in SDHostLimits_t.Timings and in
 * SDCardSetupOptions_t.BlockedTimings. Zero for a value of 32 or more, so a
 * value that is not a timing matches no bit.
 */
static inline uint32_t
SDBusTimingBit(
    _In_ enum SDBusTiming timing)
{
    if ((uint32_t)timing >= 32U) {
        return 0;
    }
    return 1U << (uint32_t)timing;
}

// Bits for SDHostLimits_t.Timings, one per enum SDBusTiming value.
// Every host sets SD_HOST_TIMING_DEFAULT. A host that sets
// SD_HOST_TIMING_MMC_HS200 or SD_HOST_TIMING_SD_SDR104 must also run tuning
// requests (SDDataTuning) at that timing. A host that sets
// SD_HOST_TIMING_MMC_HS400_ES samples with the device's strobe at that
// timing and runs no tuning for it.
#define SD_HOST_TIMING_DEFAULT      (1U << SDBusTimingDefault)
#define SD_HOST_TIMING_HIGH_SPEED   (1U << SDBusTimingHighSpeed)
#define SD_HOST_TIMING_MMC_HS200    (1U << SDBusTimingMmcHs200)
#define SD_HOST_TIMING_MMC_HS400_ES (1U << SDBusTimingMmcHs400Es)
#define SD_HOST_TIMING_SD_SDR12     (1U << SDBusTimingSdSdr12)
#define SD_HOST_TIMING_SD_SDR25     (1U << SDBusTimingSdSdr25)
#define SD_HOST_TIMING_SD_SDR50     (1U << SDBusTimingSdSdr50)
#define SD_HOST_TIMING_SD_DDR50     (1U << SDBusTimingSdDdr50)
#define SD_HOST_TIMING_SD_SDR104    (1U << SDBusTimingSdSdr104)

// The bits of the five SD UHS-I timings. A host lists UHS timings only when
// it also lists both signaling voltages. When it lists any of SDR50, DDR50
// and SDR104, it also lists SDR12 and SDR25.
#define SD_HOST_TIMINGS_SD_UHS (SD_HOST_TIMING_SD_SDR12 | SD_HOST_TIMING_SD_SDR25 | SD_HOST_TIMING_SD_SDR50 | \
                                SD_HOST_TIMING_SD_DDR50 | SD_HOST_TIMING_SD_SDR104)

// Signaling voltage of the bus lines (CMD, CLK and DAT). The card supply
// stays at 3.3 V whatever the lines signal at (SDBusPower). Each value has a
// bit in SDHostLimits_t.SignalVoltages, made by SDBusSignalBit.
enum SDBusSignal {
    // 3.3 V. Every SD card starts here.
    SDBusSignal330 = 0,
    // 1.8 V. An eMMC device runs at 1.8 V up to 52 MHz without tuning.
    // HS200 and HS400 with enhanced strobe need 1.8 V. An SD card can switch
    // to it once after power on (CMD11), and every SD UHS timing needs it.
    SDBusSignal180 = 1
};

/**
 * @brief The bit of a signaling voltage in SDHostLimits_t.SignalVoltages.
 * Zero for a value of 32 or more, so a value that is not a voltage matches
 * no bit.
 */
static inline uint32_t
SDBusSignalBit(
    _In_ enum SDBusSignal signal)
{
    if ((uint32_t)signal >= 32U) {
        return 0;
    }
    return 1U << (uint32_t)signal;
}

// Bits for SDHostLimits_t.SignalVoltages, one per enum SDBusSignal value.
// The bits list the voltages the slot can signal at with this host. The card
// layer sets the voltage in every SetBus call (SDBusSettings_t.Signal).
// - 3.3 V alone: a slot without a 1.8 V supply for its lines.
// - 1.8 V alone: a slot whose I/O supply is fixed at 1.8 V, such as a
//   Compute Module 5 with soldered eMMC. An SD card cannot answer in such a
//   slot, because it starts at 3.3 V.
// - Both: the card powers up at 3.3 V, and an SD card may then switch its
//   lines to 1.8 V with CMD11 for the SD UHS timings. See SetBus for the
//   rules of that switch. Such a host must provide GetDataLines.
#define SD_HOST_SIGNAL_330 (1U << SDBusSignal330)
#define SD_HOST_SIGNAL_180 (1U << SDBusSignal180)

// Bits returned by SDHostOperations_t.GetDataLines, one per data line. A
// set bit means the line reads high.
#define SD_DATA_LINE_DAT0 0x1U
#define SD_DATA_LINE_DAT1 0x2U
#define SD_DATA_LINE_DAT2 0x4U
#define SD_DATA_LINE_DAT3 0x8U

// Bits for SDHostLimits_t.Flags.
// Multiple-block transfers must use SDStopAutoCmd12. The BCM2711 variant
// sets this because of a controller quirk.
#define SD_HOST_FLAG_AUTO_CMD12_REQUIRED 0x2U
// Cards can be inserted and removed while the host runs.
#define SD_HOST_FLAG_REMOVABLE           0x4U
// The slot has a write protect switch that the host can read.
#define SD_HOST_FLAG_WRITE_PROTECT       0x8U

// Bits returned by SDHostOperations_t.GetCardState. They come from the
// slot's card detect and write protect switches.
// A card is in the slot.
#define SD_SLOT_SWITCH_CARD_PRESENT    0x1U
// The card's write protect switch is set. Only meaningful when the host has
// SD_HOST_FLAG_WRITE_PROTECT and SD_SLOT_SWITCH_CARD_PRESENT is also set.
#define SD_SLOT_SWITCH_WRITE_PROTECTED 0x2U

/**
 * @brief Effective capabilities and limits of one physical slot.
 *
 * The host fills this in before it publishes SDHost_t, from the intersection
 * of controller registers, validated firmware limits, controller variant
 * corrections and the features the engine implements. The values do not
 * change while the host exists. The card layer must stay within them.
 */
typedef struct SDHostLimits {
    // Highest card clock in Hz the host can produce on this slot.
    uint32_t MaximumClockHz;
    // Lowest card clock in Hz the host can produce. BCM2711 reports 200 kHz.
    uint32_t MinimumClockHz;
    // SD_HOST_BUS_WIDTH_* bits for the data line counts the slot is wired for.
    // SD_HOST_BUS_WIDTH_1 is always set.
    uint32_t BusWidths;
    // SD_HOST_TIMING_* bits for the bus timings the host supports.
    // SD_HOST_TIMING_DEFAULT is always set.
    uint32_t Timings;
    // SD_HOST_TIMING_* bits of the timings at which this host must tune its
    // sampling point before data moves (SDDataTuning). Every bit is also in
    // Timings. Which timings need tuning depends on the host: HS200 and SD
    // SDR104 always, SD SDR50 only on a host that says so, and SD DDR50 as
    // the host decides. HS400 with enhanced strobe never. The host accepts a
    // tuning request only while its bus runs at a timing listed here.
    uint32_t TuningTimings;
    // SD_HOST_SIGNAL_* bits for the voltages the slot can signal at with
    // this host. One or both bits are set (see SD_HOST_SIGNAL_330).
    uint32_t SignalVoltages;
    // Card supply voltages the host can provide, as OCR bits 23:15 (each bit
    // is a 0.1 V window, for example bits 20 and 21 cover 3.2 to 3.4 V). The
    // card layer passes this window to ACMD41 and CMD1.
    uint32_t SupplyVoltages;
    // Largest block size in bytes the host supports for one block.
    uint32_t MaximumBlockSize;
    // Largest block count of one command. At most 65,535, because the
    // standard block count register has 16 bits.
    uint32_t MaximumBlockCount;
    // SD_HOST_FLAG_* bits.
    uint32_t Flags;
} SDHostLimits_t;

// Number of data lines on the bus. The values are the line count.
enum SDBusWidth {
    SDBusWidth1 = 1,
    SDBusWidth4 = 4,
    SDBusWidth8 = 8
};

// Card power. While on, the host supplies the card at 3.3 V. The bus lines
// signal at the voltage of SDBusSettings_t.Signal, which is a separate
// supply on boards that have one.
enum SDBusPower {
    SDBusPowerOff,
    SDBusPowerOn
};

// The kind of device the card layer is talking to. Some hosts select their
// pins by it, for example the BCM2712 host uses its MMC pin mode only for an
// MMC device at high-speed timing. The SD setup and an SD card use
// SDBusDeviceSd, the MMC setup and an MMC device use SDBusDeviceMmc.
enum SDBusDevice {
    SDBusDeviceSd,
    SDBusDeviceMmc
};

/**
 * @brief Bus settings the card layer asks the host to apply.
 *
 * The card layer always passes a complete set of settings. The host applies
 * them in a safe order (for example it stops the card clock before changing
 * the divider) and keeps them across SDHostOperations_t.Reset. A tuned
 * sampling point is not kept (see SDDataTuning).
 */
typedef struct SDBusSettings {
    // Highest allowed card clock in Hz. The host selects the fastest rate that
    // does not exceed it. A value above SDHostLimits_t.MaximumClockHz is
    // lowered to that maximum. Zero stops the card clock. A nonzero value
    // below SDHostLimits_t.MinimumClockHz is refused.
    uint32_t         ClockHz;
    enum SDBusWidth  Width;
    // One of the timings in SDHostLimits_t.Timings. SDBusTimingMmcHs400Es
    // comes only with SDBusWidth8 and SDBusSignal180, and it also turns on
    // the host's sampling with the device's strobe. The five SD UHS timings
    // come only with SDBusWidth4 and SDBusSignal180.
    enum SDBusTiming Timing;
    enum SDBusPower  Power;
    enum SDBusDevice Device;
    // Signaling voltage of the bus lines. One of the voltages in
    // SDHostLimits_t.SignalVoltages, also while power is off. A change while
    // the card has power is a voltage switch (see SetBus).
    enum SDBusSignal Signal;
} SDBusSettings_t;

/**
 * Response format of a command. The card layer chooses it from the protocol,
 * never the host from the opcode. The same opcode can mean different things:
 * opcode 8 is SEND_IF_COND for SD (R7, no data) and SEND_EXT_CSD for MMC
 * (R1 with a 512-byte data read).
 *
 * | Format | Length   | CRC check | Index check | Busy on DAT0 |
 * | ------ | -------- | --------- | ----------- | ------------ |
 * | None   | -        | -         | -           | no           |
 * | R1     | 48 bits  | yes       | yes         | no           |
 * | R1b    | 48 bits  | yes       | yes         | yes          |
 * | R2     | 136 bits | yes       | no          | no           |
 * | R3     | 48 bits  | no        | no          | no           |
 * | R6     | 48 bits  | yes       | yes         | no           |
 * | R7     | 48 bits  | yes       | yes         | no           |
 *
 * R2 carries CID or CSD and has no index field. R3 carries the OCR and has
 * neither a valid CRC nor an index. R1b means the card holds DAT0 low while it
 * is busy, and the request completes only after the card releases it.
 */
enum SDResponseType {
    SDResponseNone,
    SDResponseR1,
    SDResponseR1b,
    SDResponseR2,
    SDResponseR3,
    SDResponseR6,
    SDResponseR7
};

/**
 * Direction of the data phase. SDDataNone means the command has no data.
 *
 * SDDataTuning is a request of its own kind: it asks the host to tune its
 * sampling point at the timing it runs at, such as MMC HS200 or SD SDR104.
 * The card layer fills in the tuning command once: CMD21 SEND_TUNING_BLOCK
 * for MMC HS200, or CMD19 SEND_TUNING_BLOCK for an SD UHS timing, with an R1
 * response, BlockSize set to the size of the tuning block for the current
 * bus width (64 bytes on four lines, 128 bytes on eight, which only MMC
 * uses), BlockCount 1, no data buffer (Data all zero) and SDStopNone.
 * DataTimeoutUs is the longest the whole tuning may take.
 *
 * The host sends the command as often as its tuning procedure needs, checks
 * each tuning block itself and completes the request once:
 * - OS_EOK when its sampling point is set.
 * - OS_ETIMEOUT when a command got no answer or a tuning block did not
 *   arrive in time. The device may still be sending the block. After CMD21
 *   the host sends CMD12, as it does after other data errors, because the
 *   eMMC specification allows CMD12 to stop a tuning command. After CMD19
 *   it sends none, because the SD specification does not. Linux does the
 *   same in mmc_send_abort_tuning.
 * - OS_EDEVFAULT when the host found no sampling point that works. The last
 *   block arrived, so the card has finished and gets no CMD12.
 * The responses of the tuning commands are not delivered. The host samples
 * each of them at a point it is still trying out, so a response can be
 * garbled even when the tuning works. Response is therefore all zero, and
 * CardErrors holds only bits from StopResponse when the host sent CMD12.
 * No bytes reach the card layer and no DMA runs, so ConfirmedBytes is zero.
 * After a failed tuning the host samples at its untuned point again.
 *
 * A host accepts a tuning request only while its bus runs at a timing in
 * its SDHostLimits_t.TuningTimings. Otherwise it refuses the request at
 * Submit with OS_EINVALPARAMS, also when the field is empty.
 *
 * Every SetBus and every Reset drops the tuning result. Tuning is therefore
 * the last step that changes the bus, and the card layer must tune again
 * after either one. In practice it sets the device up again. A failed
 * request does not drop the result. The host's recovery after it resets the
 * CMD and DAT lines only, which leaves the sampling point alone, so the card
 * layer may send a request again at the same timing.
 *
 * Tuning again while the device runs: a sampling point that worked at setup
 * can stop working later. The host asks for a new tuning with
 * SDHostEventRetuneWanted, and a request that fails with a CRC error
 * (SDResultHasCrcError) can mean the same. In both cases the card
 * layer sends a tuning request, filled in as for setup, before its next data
 * request, at the timing the device runs at. A failed one leaves the host at
 * its untuned point, as after a failed tuning in setup.
 */
enum SDDataDirection {
    SDDataNone,
    SDDataRead,
    SDDataWrite,
    SDDataTuning
};

/**
 * How a multiple-block transfer ends. CMD18 and CMD25 keep moving blocks
 * until the card receives CMD12 (STOP_TRANSMISSION).
 *
 * The host sends the CMD12 for both stop policies, with argument 0 and an R1b
 * response, and reports its outcome separately in SDResult_t. After a data
 * error the host also sends CMD12 if the hardware did not, so the card leaves
 * its data state.
 */
enum SDStopPolicy {
    // No stop command. Use for commands without data and for single blocks.
    SDStopNone,
    // The controller sends CMD12 by itself after the last block.
    SDStopAutoCmd12,
    // The host engine sends CMD12 as its own command after the data phase.
    SDStopCmd12
};

// Every data segment address and length must be a multiple of this many
// bytes (SDRequestData_t).
#define SD_DATA_ALIGNMENT 4U

/**
 * @brief Prepared data buffer of a request, as the device sees it.
 *
 * The segments come from a DMA mapping or a DMA allocation that the card
 * layer has prepared. They are device addresses, never CPU physical
 * addresses, and the host uses them as they are. Each address and length must
 * be a multiple of four (SD_DATA_ALIGNMENT), which the card layer requests
 * when mapping. The segment list must stay valid until the request completes.
 * A tuning request (SDDataTuning) has no buffer, and its Data is all zero.
 */
typedef struct SDRequestData {
    const struct DMASegment* Segments;
    uint32_t                 SegmentCount;
    // Exact number of bytes in the data phase. Equals the sum of the segment
    // lengths, and BlockSize * BlockCount of the request.
    uint64_t                 Length;
} SDRequestData_t;

// Detail bits for SDResult_t.TransportErrors.
#define SD_TRANSPORT_COMMAND_TIMEOUT  0x0001U
#define SD_TRANSPORT_COMMAND_CRC      0x0002U
#define SD_TRANSPORT_COMMAND_END_BIT  0x0004U
#define SD_TRANSPORT_COMMAND_INDEX    0x0008U
#define SD_TRANSPORT_DATA_TIMEOUT     0x0010U
#define SD_TRANSPORT_DATA_CRC         0x0020U
#define SD_TRANSPORT_DATA_END_BIT     0x0040U
// The DMA engine failed, for example on a bad descriptor or a bus error.
#define SD_TRANSPORT_DMA              0x0080U
// The Auto CMD12 or explicit CMD12 failed. See SDResult_t.StopStatus.
#define SD_TRANSPORT_STOP             0x0100U
// The card stayed busy on DAT0 past the data deadline.
#define SD_TRANSPORT_BUSY_TIMEOUT     0x0200U
// A software deadline expired without a hardware result (lost interrupt).
#define SD_TRANSPORT_DEADLINE         0x0400U
// The card supply exceeded the host's current limit.
#define SD_TRANSPORT_CURRENT_LIMIT    0x0800U
// The card was removed while the request ran.
#define SD_TRANSPORT_CARD_REMOVED     0x1000U

/**
 * @brief Terminal result of one request.
 *
 * Status reports the transport only, that is whether the bytes on the CMD and
 * DAT lines arrived intact and in time. Errors the card reports inside its R1
 * status are kept apart in CardErrors, because the card layer decides what
 * they mean.
 */
typedef struct SDResult {
    // OS_EOK when the command (and its data and stop command) completed.
    // OS_ETIMEOUT for a command, data, busy or software deadline timeout.
    // A card that did not answer a command without data gives OS_ETIMEOUT
    // with TransportErrors equal to exactly SD_TRANSPORT_COMMAND_TIMEOUT.
    // When the controller also reports a CRC error for the same command,
    // which SDHCI does for a conflict on the CMD line, both bits are set.
    // A software deadline that expired sets SD_TRANSPORT_DEADLINE instead of
    // SD_TRANSPORT_COMMAND_TIMEOUT.
    // OS_EDEVFAULT for CRC, end bit, index, DMA and current limit errors.
    // OS_ECANCELLED after SDHostOperations_t.Stop.
    // OS_ENOENT with SD_TRANSPORT_CARD_REMOVED when the card was removed.
    // The host completes the request this way only after the stop proof
    // (see HardwareStopped), and only then sends SDHostEventCardRemoved.
    // A tuning request uses the same codes, and OS_EDEVFAULT also when the
    // host found no sampling point (see SDDataTuning).
    oserr_t  Status;
    // SD_TRANSPORT_* bits for every error the host saw.
    uint32_t TransportErrors;
    // Normalized response. For 48-bit formats, Response[0] holds the 32 card
    // status bits (response bits 39:8) and Response[1..3] are zero. For R2,
    // the 128-bit CID or CSD register uses the bit numbers of the SD
    // specification: Response[0] holds bits 127:96 and Response[3] bits 31:0.
    // Bits 7:0 hold the CRC7 and end bit, which the host does not deliver, so
    // they are zero. Use SDResponseBits to read a field. All zero for
    // SDResponseNone, when the command got no response, and for a tuning
    // request (see SDDataTuning).
    uint32_t Response[4];
    // Card status from the CMD12 response. Zero without a stop command.
    uint32_t StopResponse;
    // Transport outcome of the stop command, with the same codes as Status.
    // Stays OS_EOK when no stop command was sent. When HardwareStopped is
    // false, the host does not try to send one.
    oserr_t  StopStatus;
    // Response bits matched by the request's CardErrorMask, from the R1 or
    // R1b response and from StopResponse. Zero means the card reported none.
    // A tuning request has no response to take them from, only StopResponse.
    uint32_t CardErrors;
    // Data bytes the host can prove were transferred, counted from the start
    // of the buffer. Equals Data.Length on success. Only a complete leading
    // run of blocks is counted after an error, and descriptor progress alone
    // does not prove that a card has stored written data. Always zero for a
    // tuning request, which has no buffer.
    uint64_t ConfirmedBytes;
    // True when the host has proven that the hardware no longer reads or
    // writes the data buffer. Only then may the card layer end the DMA
    // transfer and unmap. When false, the buffer must stay allocated and the
    // host is marked failed until a trusted reset or drain.
    // Always true for a request without data that completed without an
    // error, because no DMA was started. Also true for a data request whose
    // transfer completed. After a failed request it is set only once the
    // reset of the CMD and DAT lines has finished and the controller has
    // shown that no transfer is active (the stop proof). A tuning request
    // follows the same rules, so its result also says whether the lines are
    // free for the next command.
    bool     HardwareStopped;
} SDResult_t;

/**
 * Called once per accepted request, when its result is final. The host
 * fills request->Result first. It runs on the controller worker thread, never
 * from inside Submit and never from the fast interrupt handler. It may submit
 * the next request and schedule work. The host no longer touches the request
 * after this call.
 */
typedef void (*SDRequestCompleteFn)(
    _In_ struct SDRequest* request);

/**
 * @brief One command with an optional data phase and stop policy.
 *
 * The card layer fills in every field except Result. After a successful
 * Submit, the whole request, including Data.Segments, must stay valid and
 * unchanged until Complete has been called.
 */
typedef struct SDRequest {
    // Command index, 0 to 63.
    uint8_t               Opcode;
    // Command argument, sent as bits 39:8 of the command.
    uint32_t              Argument;
    enum SDResponseType   ResponseType;
    // Which response bits count as card errors. The bit meanings differ
    // between SD and MMC (bit 3 is AKE_SEQ_ERROR on SD, bit 7 SWITCH_ERROR on
    // MMC), so the card layer supplies the mask. Applies to R1 and R1b
    // responses and to the stop response. Ignored for other formats.
    uint32_t              CardErrorMask;
    // Longest wait for the response in microseconds, counted from the command
    // write. Must be nonzero.
    uint32_t              CommandTimeoutUs;
    // Longest wait for the data phase and any card busy on DAT0 after the
    // response, in microseconds, counted from the response. An Auto CMD12
    // runs inside this wait. A CMD12 that the host engine sends itself gets
    // its own wait of the same length, because after an error the first one
    // may already be used up. Must be nonzero when Direction is not
    // SDDataNone or ResponseType is SDResponseR1b. For a tuning request it
    // is the longest the whole tuning may take.
    uint32_t              DataTimeoutUs;
    // SDDataTuning makes this a tuning request, with the rules described at
    // enum SDDataDirection.
    enum SDDataDirection  Direction;
    enum SDStopPolicy     StopPolicy;
    // Bytes per block, at most SDHostLimits_t.MaximumBlockSize. Zero without
    // data. For a tuning request, the size of one tuning block.
    uint32_t              BlockSize;
    // Blocks to transfer, at most SDHostLimits_t.MaximumBlockCount. Zero
    // without data, and 1 for a tuning request.
    uint32_t              BlockCount;
    // Data buffer. All zero without data and for a tuning request.
    SDRequestData_t       Data;
    // Called once with the terminal result.
    SDRequestCompleteFn   Complete;
    // Free for the card layer, the host never reads it.
    void*                 CompleteContext;
    // Filled by the host before Complete is called.
    SDResult_t            Result;
} SDRequest_t;

/**
 * Function of a work item. Runs once on the controller worker for each
 * Schedule call. The host no longer touches the item once the function has
 * started, so the function may schedule the same item again.
 */
typedef void (*SDWorkFn)(
    _In_ struct SDWork* work);

/**
 * @brief A function the card layer wants to run on the controller worker.
 *
 * The caller provides the memory, so scheduling never allocates and cannot
 * fail for lack of memory. Zero the whole item once before its first use.
 * Function and Context may be changed only while the item is not scheduled.
 * The fields below the host marker belong to the host. The caller never reads
 * or writes them.
 */
typedef struct SDWork {
    // Called on the worker when the item is due.
    SDWorkFn       Function;
    // Free for the caller, the host never reads it.
    void*          Context;

    // Host fields, valid only while the item is scheduled.
    // Next item in the host's list of scheduled work.
    struct SDWork* HostNext;
    // Time from which the item may run, in microseconds of the host's
    // monotonic clock.
    uint64_t       HostDueUs;
    // True from a successful Schedule until the function starts or
    // CancelWork succeeds.
    bool           HostScheduled;
} SDWork_t;

/**
 * Events a host reports to the card layer through SDHostEventFn.
 *
 * Card events come only from a host whose GetCardState works, that is a slot
 * with a working card detect line. A host without one never sends them, and
 * the card layer finds changes by probing the card with commands. The
 * re-tuning event comes from any host that tunes and can tell when its
 * sampling point needs a new tuning, also from one without card detect.
 *
 * The host sends a card event once the detect signal has stayed the same for
 * its debounce time, and only when that stable state differs from the last
 * state the card layer was told about. Before the first event, that is the
 * state at the time the handler was set, which the card layer reads itself
 * with GetCardState. A removal followed quickly by an insertion is reported
 * as two events in that order. The host never merges the pair into nothing.
 */
enum SDHostEvent {
    // A card was put into the slot and the detect signal is stable.
    SDHostEventCardInserted,
    // The card was taken out of the slot. If a request was accepted at that
    // moment, it has already completed through its Complete function with
    // Status OS_ENOENT and SD_TRANSPORT_CARD_REMOVED, after the usual stop
    // proof. This event follows that completion.
    SDHostEventCardRemoved,
    // The host controller has failed and takes no more requests. Sent once
    // each time the host marks itself failed: a full reset that did not
    // finish, or a request whose hardware stop could not be proven. After it,
    // Submit and SetBus return OS_EDEVFAULT. A later Reset that succeeds makes
    // the host usable again, and a new failure after that sends the event
    // again.
    SDHostEventFailed,
    // The host wants its sampling point tuned again (see SDDataTuning). The
    // host sends it at most once after each tuning request that succeeded,
    // and only until the next SetBus, Reset or tuning request. One that was
    // queued before such a call may still arrive after it, so the card layer
    // ignores the event while it holds no tuning result. The event may
    // arrive while a request runs. That request goes on unchanged, and the
    // card layer tunes before its next data request. A host that cannot tell
    // when it needs a new tuning never sends it.
    SDHostEventRetuneWanted
};

/**
 * Called by the host to report an event. It runs on the controller worker as
 * its own step, never from inside another host operation (Submit, SetBus,
 * Reset, Stop, GetCardState, GetDataLines, Schedule, CancelWork,
 * SetEventHandler), never
 * from inside a request completion or work function, and never from the fast
 * interrupt handler. The handler may call any host operation.
 *
 * @param host Host that reports the event.
 * @param event What happened.
 * @param context The context passed to SetEventHandler.
 */
typedef void (*SDHostEventFn)(
    struct SDHost*   host,
    enum SDHostEvent event,
    void*            context);

/**
 * @brief Operations a host engine provides to the card layer.
 *
 * At most one request is accepted at a time. Every call returns at once, apart
 * from the short register waits needed to apply settings or a reset.
 */
typedef struct SDHostOperations {
    /**
     * @brief Validate a request and start it on the hardware.
     *
     * @param host Host to run the request on.
     * @param request Request to start. On success it belongs to the host until
     *                its Complete function has been called.
     * @return OS_EOK when the request was accepted. Exactly one terminal
     *         result follows through request->Complete.
     *         Any other value means the request was rejected, nothing was sent
     *         to the card and Complete is never called:
     *         OS_EINVALPARAMS for fields outside the contract or the limits.
     *         This includes a transfer of more than one block with
     *         SDStopNone, SDStopCmd12 on a host with
     *         SD_HOST_FLAG_AUTO_CMD12_REQUIRED, a data buffer whose
     *         segments do not fit the host's descriptor table, and a tuning
     *         request while the bus runs at a timing that is not in
     *         Limits.TuningTimings,
     *         OS_EBUSY while another request is accepted,
     *         OS_ENOENT when the host knows that no card is present, when
     *         the card layer has not yet been told of an inserted card, or
     *         while a removal waits to be reported. A host without card
     *         detect (GetCardState returns OS_ENOTSUPPORTED) never rejects a
     *         request for this reason,
     *         OS_EDEVFAULT when the host has failed and needs a reset.
     */
    oserr_t (*Submit)(
        _In_ struct SDHost*    host,
        _In_ struct SDRequest* request);

    /**
     * @brief Apply new bus settings. Only valid while no request is accepted.
     *
     * @param host Host to change.
     * @param settings Complete settings to apply. Read during the call only.
     * @param clockHzOut Receives the card clock actually selected, in Hz.
     *                   Zero when the clock is stopped. The card layer uses it
     *                   to derive data deadlines.
     * @return OS_EOK when the settings are in effect. With a nonzero clock,
     *         the card clock then runs without a break until the next
     *         SetBus or Reset. The host does not stop it between commands.
     *         Every call drops the tuning result, also on failure, and the
     *         host samples at its untuned point until the next tuning
     *         request (see SDDataTuning).
     *         OS_ENOTSUPPORTED for a value outside SDHostLimits_t, before
     *         any change. This includes a Timing that Limits.Timings does
     *         not list and a Signal that Limits.SignalVoltages does not
     *         list. It also includes SDBusTimingMmcHs400Es with another
     *         width than eight lines or another voltage than 1.8 V, an SD
     *         UHS timing with another width than four lines or another
     *         voltage than 1.8 V, and a voltage switch the rules below do
     *         not allow. A clock above the host's maximum is lowered to the
     *         maximum and succeeds. A nonzero clock below the minimum is
     *         refused.
     *         With SDBusTimingMmcHs400Es the host samples data and
     *         responses with the device's strobe. Every other timing turns
     *         the strobe sampling off.
     *         Voltage switch: a Signal that differs from the last SetBus
     *         call while the card has power (Power on in both calls) is a
     *         voltage switch. The host accepts it only from 3.3 V to 1.8 V
     *         and only with ClockHz zero. It then stops the card clock and
     *         moves the lines to 1.8 V. The card layer sends CMD11 before
     *         this call and turns the clock on again with the next one.
     *         The lines go back to 3.3 V only together with power off: a
     *         call with Power off may name 3.3 V again, and the next power
     *         on starts there. A host that lists both voltages powers a
     *         card up at 3.3 V. A host that lists one voltage never sees a
     *         switch, because the card layer passes that voltage every time.
     *         OS_EBUSY while a request is accepted.
     *         OS_ETIMEOUT when the clock did not become stable.
     *         On any failure other than OS_ENOTSUPPORTED and OS_EBUSY, the
     *         bus state is unknown. The card layer must then stop using the
     *         card and initialize it again from power off.
     */
    oserr_t (*SetBus)(
        _In_  struct SDHost*         host,
        _In_  const SDBusSettings_t* settings,
        _Out_ uint32_t*              clockHzOut);

    /**
     * @brief Ask the host to stop an accepted request.
     *
     * Stopping is asynchronous. The request still completes through its
     * Complete function, with OS_ECANCELLED unless it had already finished
     * another way. HardwareStopped in that result says whether its buffer may
     * be released.
     *
     * @param host Host running the request.
     * @param request The accepted request.
     * @return OS_EOK when the stop has started or the request is already
     *         stopping. The host returns OS_EOK as long as the request's
     *         completion has not been delivered, and that completion always
     *         follows.
     *         OS_ENOENT when the request is not accepted by this host.
     */
    oserr_t (*Stop)(
        _In_ struct SDHost*    host,
        _In_ struct SDRequest* request);

    /**
     * @brief Reset the whole host controller and restore its configuration.
     *
     * Restores the power control register, the variant configuration and
     * the bus settings last applied with SetBus. The tuning result is
     * dropped, so a device at a timing that needs tuning must be set up
     * again before it moves data (see SDDataTuning). The card itself is not
     * reset. Only valid while no request is accepted.
     *
     * @param host Host to reset.
     * @return OS_EOK when the host is ready for requests again.
     *         OS_EBUSY while a request is accepted.
     *         OS_ETIMEOUT when the reset did not finish in time. The host is then
     *         marked failed and keeps its DMA memory.
     */
    oserr_t (*Reset)(
        _In_ struct SDHost* host);

    /**
     * @brief Read whether a card is in the slot and whether it is write protected.
     *
     * Sends no command to the card, so it may be called at any time from the
     * worker, also while a request is accepted. A PCI host reads the state
     * from the controller's present state register, and a board host may read
     * a GPIO through the platform.
     *
     * Some slots have no working card detect line, such as the broken-cd
     * boards and soldered eMMC devices. There the host returns
     * OS_ENOTSUPPORTED, and the card layer finds out whether a card is there
     * by probing it with commands.
     *
     * @param host Host to query.
     * @param stateOut Receives SD_SLOT_SWITCH_* bits. Unchanged on failure.
     * @return OS_EOK with the state in stateOut.
     *         OS_ENOTSUPPORTED when the slot has no working card detect.
     */
    oserr_t (*GetCardState)(
        _In_  struct SDHost* host,
        _Out_ uint32_t*      stateOut);

    /**
     * @brief Read the levels of the data lines DAT0 to DAT3.
     *
     * Sends no command and changes nothing on the bus. Only valid while no
     * request is accepted, because during a transfer the lines carry data.
     * The card layer uses it only to check the switch of an SD card to 1.8 V
     * signaling: right after CMD11 the card must hold DAT0 low, and once the
     * clock runs again at 1.8 V it must let DAT0 go high. A PCI host reads
     * the levels from the controller's present state register.
     *
     * A host that lists both voltages in SDHostLimits_t.SignalVoltages must
     * provide it. A host that cannot read the lines, such as one that lists
     * a single voltage, returns OS_ENOTSUPPORTED. The card layer then treats
     * the voltage switch as failed on the host's side.
     *
     * @param host Host to query.
     * @param linesOut Receives SD_DATA_LINE_* bits, a set bit for a line that
     *                 reads high. Bits for lines the slot is not wired for
     *                 are zero. Unchanged on failure.
     * @return OS_EOK with the levels in linesOut.
     *         OS_ENOTSUPPORTED when the host cannot read the lines.
     *         OS_EBUSY while a request is accepted.
     */
    oserr_t (*GetDataLines)(
        _In_  struct SDHost* host,
        _Out_ uint32_t*      linesOut);

    /**
     * @brief Run a work function once on the controller worker.
     *
     * The function runs no earlier than delayUs microseconds from now. Zero
     * means as soon as the worker is free. Items that become due at the same
     * time run in the order they were scheduled, which keeps storage requests
     * in arrival order. The function may schedule its own item again and may
     * call any other host operation.
     *
     * Any job may call Schedule. Every other operation is worker only.
     *
     * @param host Host whose worker runs the item.
     * @param work Item to run. Must stay valid until its function has started
     *             or CancelWork has succeeded.
     * @param delayUs Earliest start, in microseconds from now.
     * @return OS_EOK when the item is scheduled.
     *         OS_EBUSY when the item is already scheduled.
     *         OS_EINVALPARAMS for a NULL item or a NULL Function.
     */
    oserr_t (*Schedule)(
        _In_ struct SDHost* host,
        _In_ struct SDWork* work,
        _In_ uint32_t       delayUs);

    /**
     * @brief Remove a work item that has not started yet. Worker only.
     *
     * @param host Host the item was scheduled on.
     * @param work Item to remove.
     * @return OS_EOK when the item was removed and will not run.
     *         OS_ENOENT when the item is not scheduled: it was never
     *         scheduled, is running or has already finished.
     */
    oserr_t (*CancelWork)(
        _In_ struct SDHost* host,
        _In_ struct SDWork* work);

    /**
     * @brief Set the function that receives host events. Worker only.
     *
     * A host has one handler. Setting a new one replaces the old one, and
     * NULL clears it. Events that happen while no handler is set are not
     * kept, and events queued for the old handler and not yet delivered are
     * dropped. A card layer that sets a handler reads the current card state
     * with GetCardState right after, and events then report changes from
     * that state. While a removal waits to be reported, Submit returns
     * OS_ENOENT even when GetCardState shows a card again, so no request
     * reaches a card that may have been swapped.
     *
     * @param host Host whose events to receive.
     * @param handler Function called for each event, or NULL to clear it.
     * @param context Passed to the handler unchanged.
     * @return OS_EOK.
     */
    oserr_t (*SetEventHandler)(
        _In_ struct SDHost* host,
        _In_ SDHostEventFn  handler,
        _In_ void*          context);
} SDHostOperations_t;

/**
 * @brief One physical slot, as the card layer sees it.
 *
 * Published by the host engine. Operations, Limits, DMAContext, ControlBuffer
 * and Context are set before the card layer first sees the host and do not
 * change until the host is destroyed.
 */
typedef struct SDHost {
    const SDHostOperations_t* Operations;
    SDHostLimits_t            Limits;
    // Bound DMA context of the controller. The storage adapter (storage.c)
    // maps each chunk of a client's buffer through it (DMAMapSHMChunk), and
    // the mapped segments become the SDRequestData_t of a sector request.
    struct DMAContext*        DMAContext;
    // Small DMA allocation for command data such as SCR, switch status and
    // EXT_CSD (at least 512 bytes, one continuous device segment). Only one
    // request may use it at a time. Read it only after that request completes.
    struct DMABuffer*         ControlBuffer;
    // Private host engine state. The card layer never reads it.
    void*                     Context;
} SDHost_t;

/**
 * @brief Whether the host checks the response CRC for this format.
 */
static inline bool
SDResponseHasCrc(
    _In_ enum SDResponseType type)
{
    return type != SDResponseNone && type != SDResponseR3;
}

/**
 * @brief Whether the host checks that the response repeats the command index.
 */
static inline bool
SDResponseHasIndex(
    _In_ enum SDResponseType type)
{
    return type == SDResponseR1 || type == SDResponseR1b ||
           type == SDResponseR6 || type == SDResponseR7;
}

/**
 * @brief Whether the card signals busy on DAT0 after this response.
 */
static inline bool
SDResponseHasBusy(
    _In_ enum SDResponseType type)
{
    return type == SDResponseR1b;
}

/**
 * @brief Whether the response is 136 bits long.
 */
static inline bool
SDResponseIsLong(
    _In_ enum SDResponseType type)
{
    return type == SDResponseR2;
}

/**
 * @brief Read a field from a normalized 128-bit R2 response.
 *
 * Bit numbers follow the SD specification tables for CID and CSD, so
 * SDResponseBits(response, 126, 2) reads CSD_STRUCTURE at bits 127:126.
 *
 * @param response Normalized response from SDResult_t.Response.
 * @param start Lowest bit number of the field, 0 to 127.
 * @param width Field width in bits, 1 to 32. start + width must not exceed 128.
 * @return The field value, right aligned.
 */
static inline uint32_t
SDResponseBits(
    _In_ const uint32_t response[4],
    _In_ unsigned int   start,
    _In_ unsigned int   width)
{
    unsigned int word  = 3U - (start / 32U);
    unsigned int shift = start % 32U;
    uint64_t     value;

    // Response[3] holds bits 31:0, so lower bit numbers live in higher indices.
    // A field can span two words, so combine the word with the next higher one.
    value = response[word] >> shift;
    if (shift + width > 32U) {
        value |= (uint64_t)response[word - 1U] << (32U - shift);
    }
    if (width < 32U) {
        value &= (1ULL << width) - 1ULL;
    }
    return (uint32_t)value;
}

/**
 * @brief Whether the card sent no answer at all: a command timeout and
 * nothing else. A card that does not know a command stays silent, so the
 * host sees only a command timeout. A timeout together with a CRC error is a
 * conflict on the CMD line and counts as an answer (see SDResult_t.Status).
 */
static inline bool
SDResultNoAnswer(
    _In_ const SDResult_t* result)
{
    return result->Status == OS_ETIMEOUT &&
           result->TransportErrors == SD_TRANSPORT_COMMAND_TIMEOUT;
}

/**
 * @brief Whether a request failed with a CRC error on the bus. At a timing
 * that tunes, this can mean that the host samples at a point that no longer
 * works, and the card layer tunes again before its next data request (see
 * SDDataTuning). The errors that count are the ones Linux reports as
 * -EILSEQ, where mmc_request_done asks for a new tuning (the error mapping
 * of sdhci_cmd_irq and sdhci_data_irq):
 * - a command CRC, end bit or index error, unless the command also timed
 *   out. A timeout together with a CRC error is a conflict on the CMD line
 *   (see SDResult_t.Status), and Linux reports it as a timeout.
 * - a data CRC or data end bit error, unless the data phase also timed out.
 * Linux also asks for a new tuning after a CRC error of the stop command.
 * This contract reports a failed stop command only as SD_TRANSPORT_STOP with
 * StopStatus, without saying which error it had, so that case does not
 * count here.
 */
static inline bool
SDResultHasCrcError(
    _In_ const SDResult_t* result)
{
    uint32_t errors = result->TransportErrors;

    if ((errors & (SD_TRANSPORT_COMMAND_CRC | SD_TRANSPORT_COMMAND_END_BIT | SD_TRANSPORT_COMMAND_INDEX)) != 0 &&
        (errors & SD_TRANSPORT_COMMAND_TIMEOUT) == 0) {
        return true;
    }
    return (errors & (SD_TRANSPORT_DATA_CRC | SD_TRANSPORT_DATA_END_BIT)) != 0 &&
           (errors & SD_TRANSPORT_DATA_TIMEOUT) == 0;
}

/**
 * @brief Outcome of an R1 or R1b command.
 *
 * @return The host's error if there was one, OS_EDEVFAULT if the card
 *         reported an error bit of the request's CardErrorMask, otherwise
 *         OS_EOK.
 */
static inline oserr_t
SDResultR1Status(
    _In_ const SDResult_t* result)
{
    if (result->Status != OS_EOK) {
        return result->Status;
    }
    if (result->CardErrors != 0) {
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

#endif //!__SD_HOST_H__
