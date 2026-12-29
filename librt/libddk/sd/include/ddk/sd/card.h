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
 * The card in a slot as the card layer sees it, and what SD and MMC setup
 * share.
 *
 * One card structure holds either an SD memory card, which sd_setup.h sets
 * up, or an MMC or eMMC device, which mmc_setup.h sets up with its own
 * sequence. SDCard_t.Kind says which of the two the card is. The SD
 * registers (SDCard_t.SDRegisters) are valid for an SD card, and the MMC
 * registers (SDCard_t.MMCRegisters) for an MMC device. Every other field
 * means the same for both.
 *
 * Both setups report through SDCardSetupDoneFn with the results below, take
 * SDCardSetupOptions_t, and are cancelled with SDCardSetupCancel. Each setup
 * runs as a step sequence (sequence.h) on the controller worker and never
 * blocks. The steps that SD and MMC setup share are in setup.h.
 */

#ifndef __SD_CARD_H__
#define __SD_CARD_H__

#include "host.h"
#include "mmc_commands.h"
#include "mmc_registers.h"
#include "sd_commands.h"
#include "sd_registers.h"
#include "sequence.h"

// SDCardSetupDoneFn below takes the card before SDCard_t is defined.
struct SDCard;

// Card clock during setup. Card identification runs at 400 kHz or less
// (6.4.1 of the SD Physical Layer Simplified Specification).
#define SD_CARD_SETUP_CLOCK_HZ             400000U
// Card clock for data transfers at default speed (default timing).
#define SD_CARD_DEFAULT_SPEED_CLOCK_HZ     25000000U
// Card clock for data transfers at high speed (high-speed timing).
#define SD_CARD_HIGH_SPEED_CLOCK_HZ        50000000U
// Card clock of an MMC device for data transfers at default timing, and at
// high speed for a device that offers only 26 MHz there (DEVICE_TYPE HS_26).
#define SD_CARD_MMC_DEFAULT_SPEED_CLOCK_HZ 26000000U
// Card clock of an MMC device at high speed when it offers 52 MHz
// (DEVICE_TYPE HS_52).
#define SD_CARD_MMC_HIGH_SPEED_CLOCK_HZ    52000000U
// Card clock of an MMC device at HS200 (DEVICE_TYPE HS200_1_8V).
#define SD_CARD_MMC_HS200_CLOCK_HZ         200000000U
// Card clock of an MMC device at HS400 with enhanced strobe (DEVICE_TYPE
// HS400_1_8V and STROBE_SUPPORT). The clock is the same as at HS200, and
// data moves on both of its edges.
#define SD_CARD_MMC_HS400_ES_CLOCK_HZ      200000000U
// Card clocks of an SD card at the SD UHS-I timings, the highest rate each
// timing allows (UHS_*_MAX_DTR in Linux include/linux/mmc/card.h). DDR50 runs
// at 50 MHz and moves data on both clock edges.
#define SD_CARD_UHS_SDR12_CLOCK_HZ         25000000U
#define SD_CARD_UHS_SDR25_CLOCK_HZ         50000000U
#define SD_CARD_UHS_SDR50_CLOCK_HZ         100000000U
#define SD_CARD_UHS_DDR50_CLOCK_HZ         50000000U
#define SD_CARD_UHS_SDR104_CLOCK_HZ        208000000U

// Longest wait for a command response, for every command of the card layer
// (setup, sector I/O and the slot's idle check). A card or MMC device starts
// its response within 64 clock cycles of the command (the NCR limit), and the
// longest response, R2, has 136 bits. The setup clock is at most
// SD_CARD_SETUP_CLOCK_HZ, and lower on a host whose clock divider has no step
// near that rate. At 200 kHz, half of it, both together take about 1 ms, and
// much less at the data clock. 20 ms leaves room for a worker that wakes
// late, while an empty slot still times out quickly.
#define SD_CARD_COMMAND_TIMEOUT_US 20000U

// Longest time one tuning request (SDDataTuning in host.h) may take, at
// HS200 on MMC and at the SD UHS timings that tune. An SDHCI host that
// follows Linux sends at most 40 tuning commands (MAX_TUNING_LOOP in
// drivers/mmc/host/sdhci.c) and waits up to 50 ms for each tuning block
// (sdhci_send_tuning). 40 times 50 ms is 2 s. A tuning that works takes far
// less, because each block arrives within microseconds.
#define SD_CARD_TUNING_COMMANDS_MAXIMUM 40U
#define SD_CARD_TUNING_BLOCK_WAIT_US    50000U
#define SD_CARD_TUNING_TIMEOUT_US       (SD_CARD_TUNING_COMMANDS_MAXIMUM * SD_CARD_TUNING_BLOCK_WAIT_US)

// Which protocol the card in the slot follows. The zero value is SD, so a
// card that SD setup cleared is an SD card until MMC setup says otherwise.
enum SDCardKind {
    // An SD memory card, set up by sd_setup.c.
    SDCardKindSd,
    // An MMC or eMMC device, set up by mmc_setup.c.
    SDCardKindMmc
};

// How the card's commands address data.
enum SDCardAddressing {
    // Standard capacity (SDSC): addresses are byte offsets.
    SDCardAddressingBytes,
    // High capacity (SDHC, SDXC): addresses are 512-byte sector numbers.
    SDCardAddressingSectors
};

// Where a card is in its life.
enum SDCardState {
    // Setup has not run yet.
    SDCardStateIdle,
    // Setup is running.
    SDCardStateSettingUp,
    // Setup succeeded and the card accepts data commands.
    SDCardStateReady,
    // The last setup found no card of the kind it looks for. After SD setup
    // the slot holds no SD card, after MMC setup it holds no MMC device.
    SDCardStateNoCard,
    // The last setup failed or was cancelled.
    SDCardStateFailed
};

// Whether the host holds a tuning result for the card (SDDataTuning in
// host.h), and whether the card layer wants a new one. The timing alone does
// not say whether a result exists: at DDR50, SD setup goes on after a failed
// tuning, and the host then samples at its untuned point.
enum SDCardTuning {
    // No tuning result: the timing needs no tuning, the last tuning failed,
    // or a SetBus call has dropped the result (SDSetupSetBus).
    SDCardTuningNone,
    // The last tuning request succeeded, and no SetBus call came after it.
    SDCardTuningTuned,
    // The card has a tuning result, and a new tuning runs before the next
    // data request (sectors.c). The host asked for it
    // (SDHostEventRetuneWanted), or a request failed with a CRC error
    // (SDResultHasCrcError).
    SDCardTuningWanted
};

// Outcome of card setup, passed to SDCardSetupDoneFn.
enum SDCardSetupResult {
    // The card (SD or MMC) is selected and ready for data commands.
    SDCardSetupReady,
    // The slot holds no card of the kind this setup looks for. From SD
    // setup: the device answered no SD-only command, so the slot is empty or
    // holds another kind of device, such as eMMC. From MMC setup: the device
    // did not answer the first CMD1, so the slot is empty.
    SDCardSetupNoCard,
    // Setup failed or was cancelled. The status says why.
    SDCardSetupFailed,
    // Setup failed in the host before a command reached the card. A SetBus
    // call for power, clock or bus width failed, the host refused a command,
    // or the host lacks something setup needs, such as a clock of 400 kHz or
    // less, a supply voltage or a control buffer. The card had no part in it,
    // so setting it up again fails the same way until the host is reset.
    // The status is the host's error.
    SDCardSetupHostFailed,
    // Setup failed while it switched to four data lines, or in a later step
    // before a faster timing was tried. A card command failed, or the SD status
    // did not confirm four lines. Card and host may disagree about the number
    // of data lines. Setting the card up again with
    // SDCardSetupOptions_t.WidthLimit at one line avoids the switch. On an
    // MMC device the switch was to eight or four lines (CMD6 of BUS_WIDTH),
    // and the check is a second EXT_CSD read on the new lines. The status is
    // the error of the failed step.
    SDCardSetupBusWidthFailed,
    // Setup failed while it switched to a timing faster than default, or in
    // a later step. A card command failed, or the switch status did not
    // confirm the timing. The card may use another timing than the host.
    // SDCardSetupFailedTiming names the timing. Setting the card up again
    // with that timing's bit in SDCardSetupOptions_t.BlockedTimings avoids
    // the switch. The status is the error of the failed step.
    SDCardSetupTimingFailed,
    // A request ended without proof that the hardware stopped using its
    // buffer (SDSequenceFailureNoStopProof). The host must be reset before
    // its control buffer is used again. The status is the request's error.
    SDCardSetupNoStopProof,
    // SD only: setup failed in the switch of the bus lines to 1.8 V (CMD11
    // and the checks of DAT0 after it), or in a later step before the switch
    // to four data lines or to a faster timing began. The card may signal at
    // 1.8 V while the host does not, and only a power cycle brings it back
    // to 3.3 V. Setting the card up again with every SD UHS timing in
    // SDCardSetupOptions_t.BlockedTimings keeps it at 3.3 V. The status is
    // the error of the failed step.
    SDCardSetupSignalFailed
};

// Bus width limit for one setup. The zero value sets no limit.
enum SDCardWidthLimit {
    // Use the most data lines the card and the host allow: four on SD,
    // eight or four on MMC.
    SDCardWidthLimitNone,
    // Stay at one data line.
    SDCardWidthLimitOneLine,
    // Use at most four data lines. Only MMC devices can use eight, so on SD
    // this is the same as SDCardWidthLimitNone.
    SDCardWidthLimitFourLines
};

// Part of setup that is running. A command that fails is counted against
// this part, so the result can name the feature that likely caused it.
enum SDCardSetupPart {
    // Power up, identification and the register reads (up to ACMD51 on SD,
    // up to the first EXT_CSD read on MMC). Also the steps after them when no
    // feature switch changed the bus.
    SDCardSetupPartBasic,
    // SD only: the switch of the bus lines to 1.8 V, from CMD11 on, and the
    // steps after it until the four-line or the timing part begins. Also the
    // later steps when neither of those parts changed the bus.
    SDCardSetupPartSignal,
    // The switch to more data lines (four on SD, eight or four on MMC) and
    // its check, and the steps after it when the timing stays at default.
    SDCardSetupPartBusWidth,
    // The switch to a timing faster than default and the steps after it.
    // SDCardSetupState_t.SwitchTiming names the timing.
    SDCardSetupPartTiming
};

/**
 * Called once when setup ends.
 *
 * @param card The card that was set up.
 * @param result What setup found.
 * @param status OS_EOK for SDCardSetupReady and OS_ENOENT for
 *               SDCardSetupNoCard. For SDCardSetupFailed,
 *               SDCardSetupBusWidthFailed, SDCardSetupTimingFailed and
 *               SDCardSetupSignalFailed the error of the failed step, or
 *               OS_ECANCELLED after SDCardSetupCancel. For
 *               SDCardSetupHostFailed the host's error, for example
 *               OS_EDEVFAULT from SetBus. A host that reports the card gone
 *               (OS_ENOENT) gives SDCardSetupNoCard instead. For
 *               SDCardSetupNoStopProof the error of the request that ended
 *               without stop proof.
 * @param context The context given to SDCardSetup.
 */
typedef void (*SDCardSetupDoneFn)(
    _In_ struct SDCard*         card,
    _In_ enum SDCardSetupResult result,
    _In_ oserr_t                status,
    _In_ void*                  context);

/**
 * @brief Choices for one card setup. SDCardSetup uses all zero, which gives
 * the normal setup.
 */
typedef struct SDCardSetupOptions {
    // Highest card clock in Hz for data transfers after setup. Zero means
    // the rate of the timing setup ends at, for example
    // SD_CARD_DEFAULT_SPEED_CLOCK_HZ at default speed on SD and
    // SD_CARD_MMC_HS200_CLOCK_HZ at HS200 on MMC. A value above that rate
    // changes nothing. A value below SD_CARD_SETUP_CLOCK_HZ is raised to it,
    // so data never runs slower than identification. The host's own maximum
    // still applies. A slot lowers this to set a card up again after
    // repeated errors.
    uint32_t              DataClockLimitHz;
    // Most data lines setup may switch to. After a setup that failed with
    // SDCardSetupBusWidthFailed, a slot sets four lines when an MMC device
    // tried eight, and one line otherwise.
    enum SDCardWidthLimit WidthLimit;
    // SD_HOST_TIMING_* bits of the timings setup must not switch to. Zero
    // blocks nothing. The default timing cannot be blocked, so its bit is
    // ignored. Setup then uses the fastest timing that is left. A slot sets
    // the bit of the timing that failed after SDCardSetupTimingFailed, every
    // SD UHS bit after SDCardSetupSignalFailed, and the bit of the timing
    // the card ran at after repeated errors. An SD card asks for 1.8 V only
    // while SDR50, DDR50 or SDR104 is left (sd_setup.c).
    uint32_t              BlockedTimings;
    // Leave out the "card ready" notice. A slot that sets up the same card
    // again and again, to notice when it is replaced, sets this so the log
    // does not fill with the same line.
    bool                  Quiet;
} SDCardSetupOptions_t;

/**
 * @brief What setup has learned so far. Used only by the two setup sequences,
 * SD setup in sd_setup.c and MMC setup in mmc_setup.c, and by the parts they
 * share in setup.c.
 */
typedef struct SDCardSetupState {
    SDSequence_t         Sequence;
    SDCardSetupDoneFn    Done;
    void*                DoneContext;
    SDCardSetupOptions_t Options;
    // The card answered CMD8 with the right echo, so it follows version 2.00
    // or later of the specification and may be high capacity.
    bool              InterfaceConditionAnswered;
    // The card has answered ACMD41 (SD) or CMD1 (MMC) at least once.
    bool              OperatingConditionAnswered;
    // Sum of the delays between ACMD41 (SD) or CMD1 (MMC) attempts so far,
    // in microseconds.
    uint32_t          OperatingConditionWaitedUs;
    // Number of CMD3 answers so far.
    uint32_t          RelativeAddressAttempts;
    // Part of setup a failed command is counted against.
    enum SDCardSetupPart Part;
    // Timing that the SDCardSetupPartTiming part switches to. Set together
    // with Part (SDSetupBeginTimingPart in setup.h). Read it through
    // SDCardSetupFailedTiming.
    enum SDBusTiming     SwitchTiming;
    // Device segment of the data block that a register read (ACMD51, ACMD13
    // or CMD6 on SD, CMD8 on MMC) puts in the host's control buffer. The
    // request points at it, so it lives here and not on the stack.
    struct DMASegment ControlSegment;
    // MMC only: the EXT_CSD as read on one data line. The control buffer is
    // read again after the switch to more lines, so the first copy is kept
    // here for the comparison.
    uint8_t           MMCFirstExtCsd[MMC_EXT_CSD_SIZE];
} SDCardSetupState_t;

/**
 * @brief Decoded registers of an SD card. Valid when SDCard_t.Kind is
 * SDCardKindSd.
 */
typedef struct SDRegisters {
    SDCid_t Cid;
    SDCsd_t Csd;
    SDScr_t Scr;
} SDRegisters_t;

/**
 * @brief Decoded registers of an MMC device. Valid when SDCard_t.Kind is
 * SDCardKindMmc.
 */
typedef struct MMCRegisters {
    MMCCid_t    Cid;
    MMCCsd_t    Csd;
    MMCExtCsd_t ExtCsd;
} MMCRegisters_t;

/**
 * @brief The card in one slot as the card layer sees it, an SD card or an
 * MMC device (see Kind).
 *
 * The caller provides the memory and zeroes it once before the first setup.
 * The fields below are valid while State is SDCardStateReady.
 */
typedef struct SDCard {
    SDHost_t*             Host;
    enum SDCardState      State;
    // Whether the card is SD or MMC. Decides which register fields below are
    // valid and which card status bits are errors (SDCardR1ErrorMask).
    enum SDCardKind       Kind;
    // Raised by one each time setup starts, so requests prepared for an
    // earlier card can be told apart from requests for the current one.
    uint32_t              MediaGeneration;
    // Relative card address. An SD card publishes it with CMD3, the host
    // gives it to an MMC device with CMD3.
    uint16_t              RelativeAddress;
    SDRegisters_t         SDRegisters;
    MMCRegisters_t        MMCRegisters;
    // Capacity in 512-byte sectors.
    uint64_t              SectorCount;
    enum SDCardAddressing Addressing;
    enum SDBusWidth       Width;
    enum SDBusTiming      Timing;
    // Signaling voltage of the bus lines. Setup sets it before its first
    // SetBus call, and every SetBus call of the card layer passes it. Also
    // valid while setup runs. An SD card that switched its lines to 1.8 V
    // during setup has 1.8 V here from that switch on, and the next setup
    // starts at 3.3 V again with power off.
    enum SDBusSignal      Signal;
    // Card clock in Hz that the host selected for data transfers.
    uint32_t              ClockHz;
    // The host's tuning result for this card. Also valid while setup runs:
    // every SetBus call of the card layer sets SDCardTuningNone, and a
    // tuning that succeeds sets SDCardTuningTuned.
    enum SDCardTuning     Tuning;
    // Set when the slot's write protect switch or the card's CSD forbids writes.
    bool                  WriteProtected;

    SDCardSetupState_t    Setup;
} SDCard_t;

/**
 * @brief Card status bits that are errors for this card, for
 * SDRequest_t.CardErrorMask of every R1 and R1b command. SD and MMC differ in
 * bits 3 and 7 (see MMC_R1_ERROR_MASK).
 */
static inline uint32_t
SDCardR1ErrorMask(
    _In_ const SDCard_t* card)
{
    return card->Kind == SDCardKindMmc ? MMC_R1_ERROR_MASK : SD_R1_ERROR_MASK;
}

/**
 * @brief Whether a card status (R1) shows the transfer state with
 * READY_FOR_DATA set, so the card takes the next data command. SD and MMC
 * use the same state numbers and the same READY_FOR_DATA bit.
 *
 * @param status Card status from SDResult_t.Response[0].
 */
static inline bool
SDCardReadyForData(
    _In_ uint32_t status)
{
    return SD_R1_CURRENT_STATE(status) == SD_STATE_TRANSFER && (status & SD_R1_READY_FOR_DATA) != 0;
}

/**
 * @brief Fill in CMD13 SEND_STATUS to the card's relative address. The
 * answer is R1, checked against the error mask of the card's kind. CMD13 has
 * the same number, argument and answer on SD and MMC.
 *
 * @param card Card to ask. RelativeAddress must be set.
 * @param request Request to fill in, zeroed by the caller.
 */
static inline void
SDCardPrepareStatus(
    _In_ const SDCard_t* card,
    _In_ SDRequest_t*    request)
{
    request->Opcode = SD_CMD_SEND_STATUS;
    request->Argument = SDRelativeAddressArgument(card->RelativeAddress);
    request->ResponseType = SDResponseR1;
    request->CardErrorMask = SDCardR1ErrorMask(card);
    request->CommandTimeoutUs = SD_CARD_COMMAND_TIMEOUT_US;
}

/**
 * @brief Fill in the tuning request of the card's kind (SDDataTuning in
 * host.h) for the bus width the card runs at. An SD card gets CMD19 with a
 * 64-byte tuning block. An MMC device gets CMD21 with 128 bytes on eight
 * lines and 64 bytes on four. Both get an R1 response checked against the
 * error mask of the card's kind, one block, no data buffer, no stop command,
 * and SD_CARD_TUNING_TIMEOUT_US for the whole tuning. Setup and the sector
 * layer send the same request.
 *
 * @param card Card to tune for. Kind and Width must be set.
 * @param request Request to fill in, zeroed by the caller.
 */
static inline void
SDCardPrepareTuning(
    _In_ const SDCard_t* card,
    _In_ SDRequest_t*    request)
{
    request->Opcode = SD_CMD_SEND_TUNING_BLOCK;
    request->BlockSize = SD_TUNING_BLOCK_SIZE;
    if (card->Kind == SDCardKindMmc) {
        request->Opcode = MMC_CMD_SEND_TUNING_BLOCK_HS200;
        request->BlockSize = MMC_TUNING_BLOCK_SIZE_4_LINES;
        if (card->Width == SDBusWidth8) {
            request->BlockSize = MMC_TUNING_BLOCK_SIZE_8_LINES;
        }
    }
    request->Argument = 0;
    request->ResponseType = SDResponseR1;
    request->CardErrorMask = SDCardR1ErrorMask(card);
    request->CommandTimeoutUs = SD_CARD_COMMAND_TIMEOUT_US;
    request->Direction = SDDataTuning;
    request->StopPolicy = SDStopNone;
    request->BlockCount = 1;
    request->DataTimeoutUs = SD_CARD_TUNING_TIMEOUT_US;
}

/**
 * @brief Ask for a new tuning before the card's next data request. Only a
 * card with a tuning result (SDCardTuningTuned) moves to
 * SDCardTuningWanted. A card without one has nothing to tune again, and a
 * card that already waits for a new tuning stays as it is.
 *
 * @param card Card whose host asks for a new tuning, or whose request failed
 *             with a CRC error.
 * @return true when the state changed to SDCardTuningWanted.
 */
static inline bool
SDCardWantRetune(
    _In_ SDCard_t* card)
{
    if (card->Tuning != SDCardTuningTuned) {
        return false;
    }
    card->Tuning = SDCardTuningWanted;
    return true;
}

/**
 * @brief Start of every log line about the card: "SD" for an SD card, "MMC"
 * for an MMC device.
 */
static inline const char*
SDCardLogName(
    _In_ const SDCard_t* card)
{
    return card->Kind == SDCardKindMmc ? "MMC" : "SD";
}

/**
 * @brief Text for the number of data lines, for the log.
 */
static inline const char*
SDCardDataLinesText(
    _In_ enum SDBusWidth width)
{
    switch (width) {
        case SDBusWidth1:
            return "1 data line";
        case SDBusWidth4:
            return "4 data lines";
        case SDBusWidth8:
            return "8 data lines";
        default:
            return "unknown data lines";
    }
}

/**
 * @brief Text for the bus timing, for the log.
 */
static inline const char*
SDCardTimingText(
    _In_ enum SDBusTiming timing)
{
    switch (timing) {
        case SDBusTimingDefault:
            return "default speed";
        case SDBusTimingHighSpeed:
            return "high speed";
        case SDBusTimingMmcHs200:
            return "HS200";
        case SDBusTimingMmcHs400Es:
            return "HS400 with enhanced strobe";
        case SDBusTimingSdSdr12:
            return "UHS SDR12";
        case SDBusTimingSdSdr25:
            return "UHS SDR25";
        case SDBusTimingSdSdr50:
            return "UHS SDR50";
        case SDBusTimingSdDdr50:
            return "UHS DDR50";
        case SDBusTimingSdSdr104:
            return "UHS SDR104";
        default:
            return "unknown timing";
    }
}

/**
 * @brief The timing that setup was switching to when it failed. Valid only
 * after a setup that ended with SDCardSetupTimingFailed, and the slot uses
 * it to block that timing for the next setup.
 *
 * @param card Card whose setup ended with SDCardSetupTimingFailed.
 * @return A timing other than SDBusTimingDefault.
 */
static inline enum SDBusTiming
SDCardSetupFailedTiming(
    _In_ const SDCard_t* card)
{
    return card->Setup.SwitchTiming;
}

/**
 * @brief Cancel a running setup. done then reports SDCardSetupFailed with
 * OS_ECANCELLED, or SDCardSetupNoStopProof when the stopped request did not
 * prove that the hardware stopped. See SDSequenceCancel.
 *
 * @param card Card whose setup to cancel.
 * @return OS_EOK when the cancellation is done or on its way.
 *         OS_ENOENT when no setup runs.
 *         The host's error when the host could neither stop nor end the
 *         setup's request or delay (see SDSequenceCancel).
 */
__EXTERN oserr_t
SDCardSetupCancel(
    _In_ SDCard_t* card);

/**
 * @brief What tells two cards apart: the kind, the CID and the capacity.
 * SDCid is valid for an SD card, MMCCid for an MMC device. The slot keeps one
 * for the card of its disk and one for a card that failed, and compares them
 * with the card that setup has just found.
 */
typedef struct SDCardIdentity {
    enum SDCardKind Kind;
    SDCid_t         SDCid;
    MMCCid_t        MMCCid;
    uint64_t        SectorCount;
} SDCardIdentity_t;

/**
 * @brief Copy the identity of a card that setup has made ready.
 * Defined in card_identity.c.
 *
 * @param card A ready card. Kind, its CID and SectorCount are set.
 * @param identity Receives the identity.
 */
__EXTERN void
SDCardTakeIdentity(
    _In_  const SDCard_t*   card,
    _Out_ SDCardIdentity_t* identity);

/**
 * @brief Whether the card that setup has just found is the one described by
 * identity. A card of the other kind is another card. Every CID field
 * counts, the serial number most of all, and the capacity. Defined in
 * card_identity.c.
 *
 * @param identity Identity taken earlier with SDCardTakeIdentity.
 * @param card A ready card.
 * @return true for the same card, false for another card.
 */
__EXTERN bool
SDCardIsSame(
    _In_ const SDCardIdentity_t* identity,
    _In_ const SDCard_t*         card);

#endif //!__SD_CARD_H__
