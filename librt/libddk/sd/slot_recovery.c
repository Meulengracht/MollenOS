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
 * SD slot: the recovery ladder and the setup limits. See slot_private.h for
 * how the slot files fit together, and the top of slot.c for the states.
 *
 * Recovery ladder. Each recovery (Checking or Reinitialising to
 * Reinitialising, __Recover in slot.c) is one step on a ladder that counts
 * recoveries within 60 seconds. The first sets the card up with the same
 * settings. The second blocks the timing of a card that ran at a timing
 * faster than default, so the next setup uses the fastest timing that is
 * left. For an MMC device at HS400 with enhanced strobe that is HS200, and
 * for one at HS200 it is high speed. For a card at high speed it is default
 * timing at 25 MHz (26 MHz on MMC). For an SD card at SDR104 it is DDR50,
 * then SDR50, as far as the card supports them. Once SDR50, DDR50 and
 * SDR104 are all blocked, SD setup no longer asks for 1.8 V, and the card
 * runs at high speed at 3.3 V. SDR25 is used only by a card that supports
 * none of the faster timings that are left. The second recovery halves the
 * data clock of a card that already ran at default timing, at either
 * voltage, or at SDR12, which is the slowest timing at 1.8 V. The third
 * fails the disk. The card then stays unused until it is removed or
 * replaced.
 *
 * Setup limits. Card setup of a new card that fails in the four-line part
 * (SDCardSetupBusWidthFailed) is tried again with one data line. One that
 * fails while it switches to a faster timing (SDCardSetupTimingFailed) is
 * tried again with that timing blocked. An SD card that fails in the switch
 * to 1.8 V (SDCardSetupSignalFailed) is tried again with every SD UHS timing
 * blocked, which keeps it at 3.3 V. An MMC device that failed on eight lines
 * is tried again with at most four, and one that failed on four with one. A
 * failure that lowers one of these limits does not count toward the limit
 * of three failed setups in a row (__SETUP_FAILURE_LIMIT in slot.c).
 * The limits, the data clock limit of the ladder among them, belong to the
 * card in the slot. A new disk keeps the width and timing limits its setup
 * needed. All limits are cleared when the card leaves the slot, when the
 * slot finds no card, and when the card is left unused (__ClearCardLimits in
 * slot.c).
 *
 * Threading: everything here runs on the controller worker.
 */

#include <ddk/utils.h>
#include "slot_private.h"

// The recovery window, the recovery that slows the bus down and the one that
// fails the disk. Errors that come back within 60 s point at the bus and not
// at one bad transfer, so the second slows the bus down. Two recoveries that
// did not help mean the card has failed.
#define __RECOVERY_WINDOW_US 60000000U
#define __SLOWER_CLOCK_STEP  2U
#define __RECOVERY_LIMIT     3U

// Lowers the width limit after a setup that failed in the bus width part.
// An MMC device steps down from eight lines to four and from four to one. An
// SD card goes from four lines to one. The limit never rises. Returns true
// when the limit went down a step, and false when it was already at one line.
static bool
__LimitWidthAfterFailure(
    _In_ SDSlot_t* slot)
{
    bool eightLines = (slot->Host->Limits.BusWidths & SD_HOST_BUS_WIDTH_8) != 0;

    if (slot->Card.Kind == SDCardKindMmc && eightLines && slot->WidthLimit == SDCardWidthLimitNone) {
        WARNING("SD slot %u: MMC setup failed in the switch to eight data lines, the next setup uses at most four",
                slot->LogId);
        slot->WidthLimit = SDCardWidthLimitFourLines;
        return true;
    }

    if (slot->WidthLimit != SDCardWidthLimitOneLine) {
        WARNING("SD slot %u: card setup failed in the switch to four data lines, the next setup uses one data line",
                slot->LogId);
        slot->WidthLimit = SDCardWidthLimitOneLine;
        return true;
    }
    return false;
}

// Blocks every SD UHS timing after a setup that failed in the switch to
// 1.8 V. The card may have switched while the host did not, and the next
// setup does not ask for 1.8 V again, because no timing that would need it
// is left (sd_setup.c). Returns true when a timing was newly blocked, and
// false when all five were blocked already.
static bool
__LimitSignalAfterFailure(
    _In_ SDSlot_t* slot)
{
    if ((slot->BlockedTimings & SD_HOST_TIMINGS_SD_UHS) == SD_HOST_TIMINGS_SD_UHS) {
        return false;
    }
    WARNING("SD slot %u: card setup failed in the switch to 1.8 V, the next setup stays at 3.3 V", slot->LogId);
    slot->BlockedTimings |= SD_HOST_TIMINGS_SD_UHS;
    return true;
}

bool
SDSlotLimitAfterSetupFailure(
    _In_ SDSlot_t*              slot,
    _In_ enum SDCardSetupResult result)
{
    enum SDBusTiming timing;
    uint32_t         timingBit;

    if (result == SDCardSetupBusWidthFailed) {
        return __LimitWidthAfterFailure(slot);
    } else if (result == SDCardSetupSignalFailed) {
        return __LimitSignalAfterFailure(slot);
    } else if (result != SDCardSetupTimingFailed) {
        return false;
    }

    // The card may have switched while the host did not, so the next setup
    // must not try the same timing again.
    timing = SDCardSetupFailedTiming(&slot->Card);
    timingBit = SDBusTimingBit(timing);
    if ((slot->BlockedTimings & timingBit) == 0) {
        WARNING("SD slot %u: card setup failed in the switch to %s, the next setup leaves it out",
                slot->LogId, SDCardTimingText(timing));
        slot->BlockedTimings |= timingBit;
        return true;
    }
    return false;
}

// Slows the bus down for the next setup. A card that last ran at a timing
// faster than default gets that timing blocked, so the next setup uses the
// fastest timing that is left, with that timing's clock. After HS400 with
// enhanced strobe that is HS200 at up to 200 MHz on one clock edge. After
// HS200 it is high speed at up to 52 MHz. After high speed it is default
// timing at 25 MHz (26 MHz on an MMC device). After an SD UHS timing it is
// the next UHS timing the card supports, or high speed at 3.3 V (see the
// ladder above). A card that already ran at default timing, or at SDR12,
// gets half the clock it last ran at, but never below the setup clock
// (sd_setup.c and mmc_setup.c raise a lower limit). Blocking SDR12 would
// only move the card to default timing at 1.8 V, which runs at the same
// 25 MHz, so it would not slow the bus down.
static void
__SlowBusDown(
    _In_ SDSlot_t* slot)
{
    uint32_t clockHz = slot->DataClockHz;
    uint32_t defaultClockHz = SD_CARD_DEFAULT_SPEED_CLOCK_HZ;

    if (slot->DataTiming != SDBusTimingDefault && slot->DataTiming != SDBusTimingSdSdr12) {
        WARNING("SD slot %u: the card ran at %s, the next setup leaves it out",
                slot->LogId, SDCardTimingText(slot->DataTiming));
        slot->BlockedTimings |= SDBusTimingBit(slot->DataTiming);
        return;
    }

    if (slot->Card.Kind == SDCardKindMmc) {
        defaultClockHz = SD_CARD_MMC_DEFAULT_SPEED_CLOCK_HZ;
    }

    if (clockHz == 0 || clockHz > defaultClockHz) {
        clockHz = defaultClockHz;
    }

    clockHz /= 2U;
    if (clockHz < SD_CARD_SETUP_CLOCK_HZ) {
        clockHz = SD_CARD_SETUP_CLOCK_HZ;
    }
    slot->DataClockLimitHz = clockHz;
}

bool
SDSlotClimbLadder(
    _In_ SDSlot_t* slot)
{
    slot->RecoveryCount++;
    if (slot->RecoveryCount == 1U) {
        SDSlotCancelWork(slot, &slot->RecoveryWindowWork);
        (void)SDSlotScheduleWork(slot, &slot->RecoveryWindowWork, __RECOVERY_WINDOW_US, "recovery window");
    }

    if (slot->RecoveryCount >= __RECOVERY_LIMIT) {
        ERROR("SD slot %u: storage device %u failed %u times within %u s, taking it away",
              slot->LogId, slot->StorageId, slot->RecoveryCount, __RECOVERY_WINDOW_US / 1000000U);
        return false;
    }

    if (slot->RecoveryCount == __SLOWER_CLOCK_STEP) {
        __SlowBusDown(slot);
    }
    
    if (slot->DataClockLimitHz != 0) {
        WARNING("SD slot %u: setting the card up again, recovery %u within %u s, data clock limit %u Hz",
                slot->LogId, slot->RecoveryCount, __RECOVERY_WINDOW_US / 1000000U, slot->DataClockLimitHz);
    } else {
        WARNING("SD slot %u: setting the card up again, recovery %u within %u s, %s",
                slot->LogId, slot->RecoveryCount, __RECOVERY_WINDOW_US / 1000000U,
                slot->RecoveryCount == __SLOWER_CLOCK_STEP ? "slower timing" : "same settings");
    }
    return true;
}
