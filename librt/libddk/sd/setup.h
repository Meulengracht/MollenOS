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
 * Parts of card setup that SD setup (sd_setup.c) and MMC setup (mmc_setup.c)
 * share. Internal to the card layer.
 *
 * Both setups are a step table run by the step sequence runner (sequence.h),
 * and each table stays the one place that shows the order of its setup. This
 * file holds what the two tables have in common:
 * - step functions for the rows that are the same on SD and MMC, which both
 *   tables name directly: CMD0, CMD2, CMD9, CMD7, CMD16, CMD13 and the write
 *   protect check,
 * - helpers that the steps of sd_setup.c and mmc_setup.c call: bus settings,
 *   command and register read requests, the wait for power up, and the data
 *   clock,
 * - the start of a setup and its done callback.
 *
 * Every function here takes the SDCard_t that the sequence runs for as its
 * context. Where SD and MMC differ, the function reads SDCard_t.Kind. The
 * setup that starts the sequence sets Kind first (SDSetupBegin).
 */

#ifndef __SD_SETUP_H__
#define __SD_SETUP_H__

#include <ddk/sd/card.h>

/**
 * @brief Apply bus settings and record them in the card.
 *
 * Asks the host for the clock, bus width, timing and power, for the device
 * kind that SDCard_t.Kind names, at the signaling voltage in SDCard_t.Signal.
 * On success the card's ClockHz takes the clock the host selected, and Width
 * and Timing take the given values. SDCard_t.Tuning becomes
 * SDCardTuningNone before the host call, because every SetBus call drops the
 * tuning result, also one that fails.
 *
 * @param card Card being set up.
 * @param clockHz Highest card clock in Hz. Zero stops the clock.
 * @param width Number of data lines.
 * @param timing Bus timing.
 * @param power Card power.
 * @return OS_EOK when the settings are in effect.
 *         The host's error when SetBus fails. The card is unchanged.
 *         OS_EDEVFAULT when a running clock was asked for and the host
 *         reported a stopped clock (WARNING). That breaks the host contract,
 *         and a zero clock would leave no clock to derive timeouts from.
 */
__EXTERN oserr_t
SDSetupSetBus(
    _In_ SDCard_t*        card,
    _In_ uint32_t         clockHz,
    _In_ enum SDBusWidth  width,
    _In_ enum SDBusTiming timing,
    _In_ enum SDBusPower  power);

/**
 * @brief The clock to ask SetBus for during card identification: 400 kHz
 * (SD_CARD_SETUP_CLOCK_HZ), or the host's maximum when that is lower.
 *
 * @param card Card being set up.
 * @return The clock in Hz. Zero when the host has no clock rate of 400 kHz
 *         or below.
 */
__EXTERN uint32_t
SDSetupClockLimit(
    _In_ const SDCard_t* card);

/**
 * @brief Put the bus in the state that card identification needs: power on,
 * one data line, default timing and the setup clock. The setup clock is the
 * fastest rate the host allows at or below 400 kHz (SD_CARD_SETUP_CLOCK_HZ).
 *
 * @param card Card being set up.
 * @return OS_EOK when the settings are in effect. card->ClockHz then holds
 *         the clock the host selected.
 *         OS_ENOTSUPPORTED when the host has no clock rate of 400 kHz or
 *         below.
 *         Otherwise the error of SDSetupSetBus.
 */
__EXTERN oserr_t
SDSetupApplySetupBus(
    _In_ SDCard_t* card);

/**
 * @brief Whether setup may switch to a timing: the host lists it in
 * SDHostLimits_t.Timings and the setup options do not block it
 * (SDCardSetupOptions_t.BlockedTimings). The default timing is always
 * allowed. Whether the card or device supports the timing is a separate
 * check in sd_setup.c and mmc_setup.c.
 *
 * @param card Card being set up.
 * @param timing Timing setup wants to switch to.
 * @return true when host and options allow the timing.
 */
__EXTERN bool
SDSetupTimingAllowed(
    _In_ const SDCard_t*  card,
    _In_ enum SDBusTiming timing);

/**
 * @brief Whether the host must tune its sampling point at the timing the
 * card runs at now (SDCard_t.Timing): the host lists that timing in
 * SDHostLimits_t.TuningTimings. The tuning row at the end of each setup
 * asks this, and sends its tuning request only when the answer is true.
 *
 * @param card Card being set up.
 * @return true when the host needs a tuning request at this timing.
 */
__EXTERN bool
SDSetupTuningNeeded(
    _In_ const SDCard_t* card);

/**
 * @brief Count the following failures against the switch to a timing. Call
 * it in the first step of that switch. A failed command from here on ends
 * setup with SDCardSetupTimingFailed, and SDCardSetupFailedTiming then gives
 * this timing.
 *
 * @param card Card being set up.
 * @param timing Timing the setup switches to. Not SDBusTimingDefault.
 */
__EXTERN void
SDSetupBeginTimingPart(
    _In_ SDCard_t*        card,
    _In_ enum SDBusTiming timing);

/**
 * @brief Fill in a command without data.
 *
 * R1 and R1b answers are checked against the error mask of the card's kind
 * (SDCardR1ErrorMask). An R1b command also needs a busy timeout, because the
 * card holds DAT0 low while it is busy. It gets 500 ms, the longest time an
 * SDXC card may take to finish an earlier write (4.6.2.2 of the SD Physical
 * Layer Simplified Specification). A caller that knows a better busy time,
 * such as the MMC CMD6, sets DataTimeoutUs again afterwards.
 *
 * @param card Card the command is for.
 * @param request Request to fill in, zeroed by the runner.
 * @param opcode Command index.
 * @param argument Command argument.
 * @param responseType Response format.
 */
__EXTERN void
SDSetupPrepareCommand(
    _In_ SDCard_t*           card,
    _In_ SDRequest_t*        request,
    _In_ uint8_t             opcode,
    _In_ uint32_t            argument,
    _In_ enum SDResponseType responseType);

/**
 * @brief Start a register read step: a command (R1) whose single block of
 * size bytes lands in the first bytes of the host's control buffer. Used for
 * ACMD51, ACMD13 and CMD6 on SD, and CMD8 on MMC.
 *
 * @param card Card the command is for.
 * @param request Request to fill in, zeroed by the runner.
 * @param opcode Command index.
 * @param argument Command argument.
 * @param size Bytes in the block.
 * @param timeoutUs Longest wait for the data, in microseconds.
 * @return SDStartSubmit() when the request is ready.
 *         SDStartFail(OS_ENOTSUPPORTED) when the host has no control buffer.
 *         SDStartFail(OS_EINVALPARAMS) when it has no segment, or its first
 *         segment is too small or not four-byte aligned.
 *         Each refusal breaks the host contract and is logged as an ERROR
 *         that names its cause.
 */
__EXTERN SDStart_t
SDSetupStartControlRead(
    _In_ SDCard_t*    card,
    _In_ SDRequest_t* request,
    _In_ uint8_t      opcode,
    _In_ uint32_t     argument,
    _In_ uint32_t     size,
    _In_ uint32_t     timeoutUs);

/**
 * @brief The bytes that the last register read put in the control buffer.
 * Call only from the Finish function of a register read step. The
 * controller wrote the bytes, so this orders the CPU's reads after it with a
 * memory barrier first.
 *
 * @param card Card being set up.
 * @return The start of the control buffer.
 */
__EXTERN const uint8_t*
SDSetupControlData(
    _In_ const SDCard_t* card);

/**
 * @brief Verdict for an operating conditions answer with READY clear: the
 * card is still powering up. Repeats from retryStep after 10 ms, until the
 * delays add up to one second, and then fails with OS_ETIMEOUT. Both
 * specifications let a card take up to 1 second (4.2.3 of the SD Physical
 * Layer Simplified Specification for ACMD41, 7.1 of JESD84-B51 for CMD1).
 * The budget counts only the delays between attempts, so the real time is a
 * little longer, which is on the safe side, and no clock is needed.
 *
 * @param card Card being set up.
 * @param retryStep Row of the step table to repeat from: CMD55 before
 *                  ACMD41 on SD, CMD1 on MMC.
 */
__EXTERN SDVerdict_t
SDSetupRetryOperatingCondition(
    _In_ SDCard_t*    card,
    _In_ unsigned int retryStep);

/**
 * @brief Highest data clock for this setup: the lowest of timingClockHz, the
 * limit of the setup options (SDCardSetupOptions_t.DataClockLimitHz, but
 * never below the setup clock) and the host's maximum.
 *
 * @param card Card being set up.
 * @param timingClockHz Highest clock of a timing, picked by the setup of the
 *                      card's kind.
 * @return The clock in Hz to ask SetBus for.
 */
__EXTERN uint32_t
SDSetupDataClockLimit(
    _In_ const SDCard_t* card,
    _In_ uint32_t        timingClockHz);

/**
 * @brief Start the data clock step: raise the card clock from the setup rate
 * to the data rate. Bus width and timing stay as the earlier steps set them.
 * The clock is the one SDSetupDataClockLimit gives for timingClockHz. On SD
 * and on MMC only the tuning step follows it, and only at a timing that the
 * host tunes at (SDSetupTuningNeeded), such as HS200 on MMC or SDR104 on SD.
 * Otherwise setup ends successfully when the host applies the clock.
 *
 * @param card Card being set up.
 * @param timingClockHz Highest clock of the timing in use, picked by the
 *                      setup of the card's kind.
 * @return SDStartNoCommand() on success, SDStartFail() with the error of
 *         SDSetupSetBus otherwise.
 */
__EXTERN SDStart_t
SDSetupDataClockStart(
    _In_ SDCard_t* card,
    _In_ uint32_t  timingClockHz);

/**
 * @brief CMD0 GO_IDLE_STATE with argument 0. Resets the card to the idle
 * state. The card sends no answer, so only an error the host reports, such
 * as a removed card, fails the step (SDSetupGoIdleFinish).
 */
__EXTERN SDStart_t
SDSetupGoIdleStart(
    _In_ void*        context,
    _In_ SDRequest_t* request);

__EXTERN SDVerdict_t
SDSetupGoIdleFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result);

/**
 * @brief CMD2 ALL_SEND_CID. The card sends its identification register
 * (R2): maker, product name, serial number and date of manufacture.
 * SDSetupIdentifyFinish decodes it into SDCard_t.SDRegisters.Cid on SD and into
 * SDCard_t.MMCRegisters.Cid on MMC. Fails on any error or on a register the
 * decoder rejects.
 */
__EXTERN SDStart_t
SDSetupIdentifyStart(
    _In_ void*        context,
    _In_ SDRequest_t* request);

__EXTERN SDVerdict_t
SDSetupIdentifyFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result);

/**
 * @brief CMD9 SEND_CSD to the card's relative address. The card sends its
 * card specific data register (R2). Each setup decodes and checks it in its
 * own Finish function, because the layouts differ.
 */
__EXTERN SDStart_t
SDSetupCardDataStart(
    _In_ void*        context,
    _In_ SDRequest_t* request);

/**
 * @brief CMD7 SELECT_CARD. Selects the card by its relative address, which
 * moves it to the transfer state where it takes data commands. The card may
 * hold DAT0 low while it is busy (R1b), and the host waits for it to let go.
 * Use with SDSetupAcceptedFinish.
 */
__EXTERN SDStart_t
SDSetupSelectStart(
    _In_ void*        context,
    _In_ SDRequest_t* request);

/**
 * @brief CMD16 SET_BLOCKLEN of 512 bytes. A byte addressed card may start
 * with another block length, so it is set to 512. A sector addressed card
 * always uses 512 bytes, and the step is skipped. Use with
 * SDSetupAcceptedFinish.
 */
__EXTERN SDStart_t
SDSetupBlockLengthStart(
    _In_ void*        context,
    _In_ SDRequest_t* request);

/**
 * @brief Finish of every R1 and R1b step that only needs the card to accept
 * the command: go on when it did, fail on any error or reported card error.
 */
__EXTERN SDVerdict_t
SDSetupAcceptedFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result);

/**
 * @brief CMD13 SEND_STATUS. Asks for the card status (R1) to confirm that
 * the card is in the transfer state and ready for data (SDSetupStatusFinish).
 */
__EXTERN SDStart_t
SDSetupStatusStart(
    _In_ void*        context,
    _In_ SDRequest_t* request);

/**
 * @brief Finish of a CMD13: go on when the card is in the transfer state
 * with READY_FOR_DATA set. Any error, a reported card error, or another
 * state fails the step. Another state means that an earlier step did not
 * have the effect it should.
 */
__EXTERN SDVerdict_t
SDSetupStatusFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result);

/**
 * @brief Write protection. No command. The card is write protected when its
 * CSD says so (permanently or for now), or when the slot's write protect
 * switch is set. The switch is read only on hosts that have one. A host
 * without working card detect answers OS_ENOTSUPPORTED (a TRACE line), which
 * leaves the CSD bits. A host that reports the card gone fails the step with
 * OS_ENOENT.
 */
__EXTERN SDStart_t
SDSetupWriteProtectStart(
    _In_ void*        context,
    _In_ SDRequest_t* request);

/**
 * @brief Start a setup sequence on a card. The shared body of
 * SDCardSetupWithOptions and MMCSetupWithOptions.
 *
 * Checks the arguments, clears every field from an earlier card (or from an
 * SD attempt before an MMC setup), raises MediaGeneration, sets Kind and the
 * signaling voltage, and runs the step table. Setup signals at 3.3 V when
 * the host lists it in SDHostLimits_t.SignalVoltages, and at 1.8 V
 * otherwise. So a card that switched to 1.8 V in an earlier setup starts at
 * 3.3 V again, and the first row of SD setup powers it off with 3.3 V named.
 * When the sequence ends, the card's State is set and done is called with
 * the result (see SDCardSetupDoneFn). A ready card is logged with one NOTICE
 * line unless the options ask for quiet.
 *
 * @param card Card to set up.
 * @param host Host of the slot.
 * @param options Choices for this setup. Copied during the call.
 * @param done Called exactly once with the outcome.
 * @param context Passed to done.
 * @param kind Kind of card this setup looks for.
 * @param steps Step table of the setup.
 * @param stepCount Number of rows in steps.
 * @return As SDCardSetupWithOptions.
 */
__EXTERN oserr_t
SDSetupBegin(
    _In_ SDCard_t*                   card,
    _In_ SDHost_t*                   host,
    _In_ const SDCardSetupOptions_t* options,
    _In_ SDCardSetupDoneFn           done,
    _In_ void*                       context,
    _In_ enum SDCardKind             kind,
    _In_ const SDStep_t*             steps,
    _In_ unsigned int                stepCount);

#endif //!__SD_SETUP_H__
