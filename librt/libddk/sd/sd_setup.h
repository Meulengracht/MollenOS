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
 * SD memory card setup.
 *
 * Setup takes a slot from any state to a selected SD card in the transfer
 * state. It power cycles the card, switches its lines to 1.8 V, identifies
 * it, reads its registers, switches to four data lines and to a faster
 * timing when the card, the host and the setup options allow them, and
 * reports through a callback whether the slot holds a ready SD card, holds
 * no SD card, or failed. At 3.3 V the card then runs at default speed (at
 * most 25 MHz) or high speed (at most 50 MHz). At 1.8 V it runs at default
 * timing or at one of the SD UHS-I timings, SDR12 to SDR104 (at most
 * 208 MHz). "No SD
 * card" means that the device answered none of the SD-only commands, so the
 * caller can try the eMMC sequence of mmc_setup.h next.
 *
 * The card structure, the setup results and options, and SDCardSetupCancel
 * are in card.h, because MMC setup uses them as well.
 *
 * Setup runs as a step sequence (sequence.h) on the controller worker and
 * never blocks. The steps, their order and the commands they send are listed
 * in one place: the step table g_setupSteps in sd_setup.c. The comment at the
 * top of that file says why the steps come in that order. The steps that SD
 * and MMC setup share are in setup.h.
 */

#ifndef __SD_CARD_SETUP_H__
#define __SD_CARD_SETUP_H__

#include <ddk/sd/card.h>

/**
 * @brief Start SD card setup on a slot.
 *
 * Clears every field from an earlier card, raises MediaGeneration and runs
 * the setup sequence. Must be called on the controller worker.
 *
 * @param card Card to set up. Zeroed before the first call. Must stay valid
 *             until done has been called.
 * @param host Host of the slot.
 * @param done Called exactly once with the outcome, maybe before this
 *             function returns.
 * @param context Passed to done.
 * @return OS_EOK when setup started. done follows exactly once.
 *         OS_EINVALPARAMS for a NULL argument.
 *         OS_EBUSY while an earlier setup of this card still runs.
 *         done is not called on failure.
 */
__EXTERN oserr_t
SDCardSetup(
    _In_ SDCard_t*         card,
    _In_ SDHost_t*         host,
    _In_ SDCardSetupDoneFn done,
    _In_ void*             context);

/**
 * @brief Start card setup with options. Works like SDCardSetup, which is
 * this function with all options zero.
 *
 * @param card Card to set up. See SDCardSetup.
 * @param host Host of the slot.
 * @param options Choices for this setup. Copied during the call.
 * @param done Called exactly once with the outcome, maybe before this
 *             function returns.
 * @param context Passed to done.
 * @return As SDCardSetup. OS_EINVALPARAMS also for NULL options.
 */
__EXTERN oserr_t
SDCardSetupWithOptions(
    _In_ SDCard_t*                   card,
    _In_ SDHost_t*                   host,
    _In_ const SDCardSetupOptions_t* options,
    _In_ SDCardSetupDoneFn           done,
    _In_ void*                       context);

#endif //!__SD_CARD_SETUP_H__
