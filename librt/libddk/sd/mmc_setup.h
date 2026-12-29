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
 * MMC and eMMC device setup.
 *
 * This setup continues the SD setup of sd_setup.h. The SD setup must have run
 * on the same host just before and ended with SDCardSetupNoCard. It is the SD
 * setup that power cycled the device, and this setup does not power cycle it
 * again: it sets the bus to the setup state, sends CMD0 and goes on with
 * CMD1. Because it runs only after the SD setup found no SD card, an SD card
 * never sees an MMC command. It ends with a selected MMC device in the
 * transfer state, on its user area with the write cache off. It switches to
 * eight or four data lines and to the fastest timing that the device, the
 * host, the setup options and the bus allow. The device then runs at default
 * timing (at most 26 MHz), at high speed (at most 52 MHz, or 26 MHz on a
 * device that offers only that), at HS200 (at most 200 MHz, on four or
 * eight lines at 1.8 V, with the host's sampling point tuned last) or at
 * HS400 with enhanced strobe (at most 200 MHz with data on both clock edges,
 * on eight lines at 1.8 V, where the host samples with the device's strobe
 * and needs no tuning).
 *
 * Setup fills the same SDCard_t as SD setup, with SDCard_t.Kind set to
 * SDCardKindMmc and the MMC register fields filled in. It reports through
 * the same SDCardSetupDoneFn with the same results, and takes the same
 * SDCardSetupOptions_t. SDCardSetupCancel cancels it. "No card" means that
 * the device did not answer the first CMD1, so the slot holds neither an SD
 * card nor an MMC device.
 *
 * Only devices that follow system specification 4.0 or later are supported,
 * because only they have an EXT_CSD. Boot partitions, RPMB, DDR52, plain
 * HS400 (tuned at HS200, without enhanced strobe) and a switch to 1.8 V
 * signaling are out of scope. A device in a slot whose I/O supply is fixed
 * at 1.8 V works: its host lists only 1.8 V, and setup signals at 1.8 V from
 * the start (SDCard_t.Signal). Only such a slot can reach HS200 or HS400
 * with enhanced strobe, because MMC setup cannot switch a 3.3 V bus to
 * 1.8 V. On a host that lists both voltages an MMC device stays at 3.3 V.
 * The switch such a host offers (CMD11) is for SD cards only.
 */

#ifndef __MMC_SETUP_H__
#define __MMC_SETUP_H__

#include <ddk/sd/card.h>

/**
 * @brief Start MMC device setup on a slot, right after an SD setup on the
 * same host ended with SDCardSetupNoCard.
 *
 * Clears every field from an earlier card, raises MediaGeneration, sets
 * Kind to SDCardKindMmc and runs the setup sequence. Must be called on the
 * controller worker.
 *
 * @param card Card to set up. Zeroed before the first setup. Must stay valid
 *             until done has been called.
 * @param host Host of the slot.
 * @param options Choices for this setup, as for SDCardSetupWithOptions.
 *                Copied during the call.
 * @param done Called exactly once with the outcome, maybe before this
 *             function returns.
 * @param context Passed to done.
 * @return OS_EOK when setup started. done follows exactly once.
 *         OS_EINVALPARAMS for a NULL argument, or for a card whose last
 *         setup was not an SD setup that ended with SDCardSetupNoCard
 *         (SDCard_t.State SDCardStateNoCard and Kind SDCardKindSd).
 *         OS_EBUSY while an earlier setup of this card still runs.
 *         done is not called on failure.
 */
__EXTERN oserr_t
MMCSetupWithOptions(
    _In_ SDCard_t*                   card,
    _In_ SDHost_t*                   host,
    _In_ const SDCardSetupOptions_t* options,
    _In_ SDCardSetupDoneFn           done,
    _In_ void*                       context);

#endif //!__MMC_SETUP_H__
