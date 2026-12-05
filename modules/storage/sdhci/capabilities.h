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
 * SDHCI engine, what the host can do. SDHCIControllerPrepare runs these
 * steps once, in this order, before the first full reset:
 * 1. SDHCICapabilitiesRead: read the version and capability registers, let
 *    the variant decode and correct them, then add the input clock and the
 *    board values from the board hooks.
 * 2. SDHCICapabilitiesCheckHost: refuse a host the engine cannot run.
 * 3. SDHCICapabilitiesSelectSignal: ask the board hooks which voltage the
 *    slot's lines signal at, and refuse 1.8 V on a host that cannot set it.
 * 4. SDHCICapabilitiesSelectDmaFormat: choose the ADMA2 table format and the
 *    DMA address limit.
 * 5. SDHCICapabilitiesDeriveLimits: fill in SDHost_t.Limits for the card
 *    layer.
 *
 * Threading: setup job only, while no worker loop runs (see Threading at the
 * top of controller.h).
 */

#ifndef __SDHCI_CAPABILITIES_H__
#define __SDHCI_CAPABILITIES_H__

#include <os/osdefs.h>
#include "types.h"

// Highest card clock a host without high-speed support may use (default speed).
#define SDHCI_DEFAULT_SPEED_CLOCK_HZ 25000000U
// Card initialization needs a clock of 400 kHz or lower. A host that cannot go
// that low is rejected.
#define SDHCI_INITIAL_CLOCK_LIMIT_HZ 400000U

// Card supply window for SDHostLimits_t.SupplyVoltages, in the bit layout of
// the card's operating conditions register (OCR): bit 20 covers 3.2 to 3.3 V
// and bit 21 covers 3.3 to 3.4 V. That is what the host provides when it
// selects 3.3 V in the power control register. The card layer passes the
// window on to ACMD41 and CMD1, see SD_OCR_VOLTAGE_MASK in ../sd/sd_commands.h,
// which defines only the whole range of these bits.
#define SDHCI_OCR_330                ((1U << 20) | (1U << 21))

/**
 * @brief Read the capability registers and build SDHCIController_t.Capabilities.
 *
 * Reads the host version, the low capabilities word and, from version 3, the
 * high word into RawCapabilities. The variant then decodes them
 * (SDHCIVariant_t.InterpretCapabilities). After that the input clock from
 * the board hooks fills in a missing base clock, and the board values
 * (SDHCIBoard_t.DescribeBoard, kept in BoardValues) limit the bus widths,
 * set the removable flag, the write protect flag and a lower clock limit,
 * and remove MMC HS200 from the timings unless the board allows it.
 *
 * @param controller Controller with mapped registers.
 * @return OS_EOK, OS_ENOTSUPPORTED when there is no base clock or the wired
 *         width is not 1, 4 or 8, or the error of a hook. Every failure is
 *         logged.
 */
__EXTERN oserr_t
SDHCICapabilitiesRead(
    _In_ SDHCIController_t* controller);

/**
 * @brief Refuse a host the engine cannot run.
 *
 * The engine needs ADMA2 (there is no PIO or SDMA path), 3.3 V bus power and
 * a known base clock.
 *
 * @param controller Controller whose capabilities were read.
 * @return OS_EOK, or OS_ENOTSUPPORTED (logged).
 */
__EXTERN oserr_t
SDHCICapabilitiesCheckHost(
    _In_ SDHCIController_t* controller);

/**
 * @brief Ask the board hooks for the slot's signaling voltage and keep it in
 * Capabilities.Signal.
 *
 * Calls SDHCIBoard_t.SelectSignalVoltage, which sets the slot's I/O supply
 * and reports the voltage. A board without the hook signals at 3.3 V, as a
 * PCI host does. The card supply is off at this point, and the hook does not
 * switch it (SetCardPower does), so SDHCI_STAGE_CARD_SUPPLY stays clear.
 * The hook needs a prepared device, which setup has at this point. It runs
 * after SDHCICapabilitiesCheckHost, so a host the engine refuses never has
 * its supply touched. Card power on asks the hook again and checks that the
 * answer is the same (see SDHCIBusSet).
 *
 * A slot at 1.8 V needs host control 2 (host version 3.00 or later) for its
 * 1.8 V signaling enable bit, and is refused without it.
 *
 * @param controller Controller whose capabilities were read and checked.
 * @return OS_EOK, OS_ENOTSUPPORTED (logged) for 1.8 V on a host older than
 *         version 3.00, OS_EPROTOCOL (logged) for an answer that is no
 *         known voltage, or the error of the hook. The hook logs its own
 *         failure.
 */
__EXTERN oserr_t
SDHCICapabilitiesSelectSignal(
    _In_ SDHCIController_t* controller);

/**
 * @brief Choose the ADMA2 table format and the DMA address limit.
 *
 * The 64-bit format is used only when the host reports it and the variant
 * says its bus to memory carries 64-bit addresses (SDHCI_VARIANT_ADMA2_64 in
 * variant.h). Otherwise the 32-bit format and a 4 GiB limit are used. A lower
 * limit from the capabilities always applies. Sets Dma.Format and
 * Dma.AddressLimit.
 *
 * @param controller Controller whose capabilities were read.
 */
__EXTERN void
SDHCICapabilitiesSelectDmaFormat(
    _In_ SDHCIController_t* controller);

/**
 * @brief Fill in SDHost_t.Limits from the capabilities.
 *
 * The card clock range follows from the base clock, the divider of the host
 * version, the high speed timing bit and the limits of the variant and the
 * board. The range must reach down to SDHCI_INITIAL_CLOCK_LIMIT_HZ. Write
 * protect is reported only on a slot with card detect (SDHCI_BOARD_CARD_DETECT
 * in board.h). The timings always include default timing, and the signaling
 * voltages list the one voltage from SDHCICapabilitiesSelectSignal. MMC
 * HS200 is listed only when all three hold: the host lists SDR104 (version
 * 3.00 or later), the board allows it (SDHCI_BOARD_MMC_HS200) and the slot
 * signals at 1.8 V. One TRACE line says whether HS200 is listed, and if not,
 * which condition kept it out. MMC HS400 with enhanced strobe has no
 * capability bit. It is listed only when the board allows it
 * (SDHCI_BOARD_MMC_HS400_ES), the variant can sample with the device's strobe
 * (SDHCI_VARIANT_ENHANCED_STROBE), the host is version 3.00 or later and
 * lists high speed, the slot is wired for eight data lines and it signals at
 * 1.8 V. A second TRACE line says the same for this timing.
 *
 * @param controller Controller whose capabilities were read.
 * @return OS_EOK, or OS_ENOTSUPPORTED (logged) when the clock range does not
 *         allow card initialization.
 */
__EXTERN oserr_t
SDHCICapabilitiesDeriveLimits(
    _In_ SDHCIController_t* controller);

#endif //!__SDHCI_CAPABILITIES_H__
