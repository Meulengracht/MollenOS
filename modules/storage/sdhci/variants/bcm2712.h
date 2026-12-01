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
 * BCM2712 SDHCI controller variant (the SDIO1 host "mmc@fff000" of the
 * Raspberry Pi 5 and the Compute Module 5, compatible "brcm,bcm2712-sdhci").
 * It holds the quirks of the controller only. The board values of the slot,
 * the register windows, the input clock and the supplies come from the board
 * hooks, see ../platform.h. Only "brcm,bcm2712-sdhci" selects this variant. The
 * fallback "brcm,sdhci-brcmstb" also names other BRCMSTB hosts, which need
 * quirks this variant does not have.
 *
 * Every register name and value below is taken from Raspberry Pi's Linux
 * tree (rpi-6.12.y), drivers/mmc/host/sdhci-brcmstb.c and
 * drivers/mmc/host/cqhci.h. The Linux function that uses each one is named
 * next to it. On a Compute Module 5 (2026-11-27) the variant set the host up
 * and the soldered eMMC device ran at high speed, 50 MHz on eight lines.
 * HS200 and the delay line clock (SDIO_CFG_MAX_50MHZ_MODE below) have not
 * run on hardware yet.
 *
 * Register access: the host takes standard 8, 16 and 32-bit accesses, so the
 * variant uses the standard variant's access functions and adds no write
 * delay.
 *
 * Register windows: the host window ("host" in "reg-names") is 0x260 bytes
 * in the bundled trees. It holds the standard map and, at 0x200, the
 * registers of the command queueing engine (CQHCI). The variant needs the
 * window to reach the CQHCI configuration register. The config window
 * ("cfg") is a second range of BRCMSTB registers, which the board hooks hand
 * over (SDHCI_VARIANT_CONFIG_REGISTERS). It is 0x200 bytes in the bundled
 * trees, and the variant needs it up to SDIO_CFG_MAX_50MHZ_MODE at 0x1AC. A
 * full SDHCI reset does not clear it.
 *
 * Capabilities: the standard decoder is the variant's InterpretCapabilities
 * hook, with no corrections. The engine uses the 32-bit ADMA2 table format
 * only, because the variant leaves SDHCI_VARIANT_ADMA2_64 clear: the SoC's
 * DMA route for this host (see FdtDmaBcm2712Sdio in librt/libfdt) is limited
 * to 32-bit addresses. The base clock stays the one the capability register
 * reports, as in Linux, which uses the capability value for its divider on
 * this host. The engine logs it next to the input clock (200 MHz in the
 * bundled trees) and warns when they differ.
 *
 * HS200: Linux clears the SDR50, SDR104 and DDR50 bits of the capability
 * register in sdhci_brcmstb_probe, so that only the device tree properties
 * decide which of those timings the host uses. The engine keeps the bits and
 * needs both: it lists HS200 only when the capability register lists SDR104
 * and the board values allow HS200 (SDHCI_BOARD_MMC_HS200, set by the board
 * hooks for "mmc-hs200-1_8v"), and when the slot signals at 1.8 V
 * (capabilities.h). On the Compute Module 5 all three hold: capabilities 1
 * reads 0x8000a527, which has the SDR104 bit, the tree lists
 * "mmc-hs200-1_8v", and "vqmmc" is fixed at 1.8 V.
 *
 * Tuning: the host has no tuning procedure of its own. It uses the engine's
 * standard one (tuning.c), as Linux uses sdhci_execute_tuning for this host,
 * whose ops table has no tuning hook.
 *
 * After every full reset (RestoreConfiguration), and so also during setup,
 * in the order of sdhci_brcmstb_cfginit_2712:
 * 1. The clock source for data sampling in SDIO_CFG_MAX_50MHZ_MODE, only when
 *    the board values allow HS200 (SDHCI_BOARD_MMC_HS200). The enable bit is
 *    cleared and the strap override bit set, and the other bits are kept.
 *    Linux does this when the host may use a timing that needs tuning, with
 *    the comment that it selects "the delay line PHY as the clock source".
 *    Of those timings the engine has HS200 only. Without the board flag the
 *    register keeps what firmware set, as in Linux.
 * 2. Card presence in SDIO_CFG_CTRL, from the slot's board values:
 *    - A slot without a working detect line ("broken-cd") or a soldered
 *      device ("non-removable"): presence is forced. Test enable is set and
 *      the test level cleared, as sdhci_brcmstb_cfginit_2712 does. The host
 *      then sees a card although no detect line reports one.
 *    - A slot whose detect line goes to the host (SDHCI_BOARD_CARD_DETECT):
 *      test enable is cleared, so the host's own detect pin decides. Linux
 *      leaves the register alone here. The variant clears it because the
 *      engine reads card presence from the host, and a forced presence that
 *      firmware left behind would hide every removal.
 *    - A slot with a GPIO detect line ("cd-gpios"): the register is left as
 *      firmware set it, as in Linux.
 * 3. The base clock in MHz goes into SDIO_CFG_CQ_CAPABILITY, with the 1 MHz
 *    unit selected, as sdhci_brcmstb_cfginit_2712 does. The command queueing
 *    engine uses it as its timer clock. It stays off, so this only keeps the
 *    register consistent.
 * 4. The command queueing engine is switched off when its enable bit is set,
 *    as __cqhci_disable does, and the bit must read back clear. The bundled
 *    trees set "supports-cqe" on this host, so firmware may have used it.
 *
 * Bus settings (ConfigureBus): the pin selection in SDIO_CFG_SD_PIN_SEL,
 * written while the card clock is stopped, as sdhci_bcm2712_set_clock does.
 * The MMC selection is used for an MMC device at high speed and at HS200,
 * and the SD selection for everything else, including an MMC device at
 * default timing and an SD card at high speed. Linux picks MMC for the MMC
 * timings high speed, DDR52, HS200 and HS400. The driver has the first and
 * the third of these, and a later one is one more case in __UsesMmcPins.
 */

#ifndef __SDHCI_VARIANT_BCM2712_H__
#define __SDHCI_VARIANT_BCM2712_H__

#include <os/osdefs.h>
#include "../variant.h"

// Config window ("cfg") registers, offsets from the start of the window.

// SDIO_CFG_CTRL (sdhci_brcmstb_cfginit_2712). With test enable set, the host
// takes the test level instead of its detect pin. The detect signal is active
// low ("SDCD_N"), so a clear test level means a card is present.
#define SDHCI_BCM2712_CFG_CTRL                0x00U
#define SDHCI_BCM2712_CFG_CTRL_SDCD_TEST_EN   (1U << 31)
#define SDHCI_BCM2712_CFG_CTRL_SDCD_TEST_LEV  (1U << 30)

// SDIO_CFG_SD_PIN_SEL (sdhci_bcm2712_set_clock). Selects SD or MMC behaviour
// of the pins. Exactly one of the two bits is set.
#define SDHCI_BCM2712_CFG_PIN_SEL             0x44U
#define SDHCI_BCM2712_CFG_PIN_SEL_MASK        0x3U
#define SDHCI_BCM2712_CFG_PIN_SEL_SD          (1U << 1)
#define SDHCI_BCM2712_CFG_PIN_SEL_MMC         (1U << 0)

// SDIO_CFG_CQ_CAPABILITY (sdhci_brcmstb_cfginit_2712). The value read back by
// the command queueing engine as its capabilities: the timer clock frequency
// in bits 9:0 and its unit in bits 15:12. Unit 3 means 1 MHz.
#define SDHCI_BCM2712_CFG_CQ_CAPABILITY       0x4CU
#define SDHCI_BCM2712_CQ_FREQUENCY_MASK       0x3FFU
#define SDHCI_BCM2712_CQ_UNIT_SHIFT           12U
#define SDHCI_BCM2712_CQ_UNIT_1MHZ            3U

// SDIO_CFG_MAX_50MHZ_MODE (sdhci_brcmstb_cfginit_2712). Linux clears the
// enable bit and sets the strap override bit to select the delay line PHY
// as the clock source, which a timing with tuning needs. By its name, the
// strap override bit makes the host take the enable bit from this register
// instead of from a strap pin. Linux has no other description of the bits.
#define SDHCI_BCM2712_CFG_MAX_50MHZ_MODE                0x1ACU
#define SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_STRAP_OVERRIDE (1U << 31)
#define SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_ENABLE         (1U << 0)

// Bytes of the config window the variant uses: up to and including
// SDIO_CFG_MAX_50MHZ_MODE, the highest register it uses. The engine refuses
// a smaller window before the first access.
#define SDHCI_BCM2712_CONFIG_WINDOW_SIZE      (SDHCI_BCM2712_CFG_MAX_50MHZ_MODE + 4U)

// Command queueing engine (CQHCI) inside the host window. Linux places it at
// SDHCI_ARASAN_CQE_BASE_ADDR (sdhci_brcmstb_add_host). CQHCI_CFG holds
// CQHCI_ENABLE in bit 0 (cqhci.h, cleared by __cqhci_disable).
#define SDHCI_BCM2712_CQHCI_BASE              0x200U
#define SDHCI_BCM2712_CQHCI_CFG               (SDHCI_BCM2712_CQHCI_BASE + 0x08U)
#define SDHCI_BCM2712_CQHCI_ENABLE            (1U << 0)

// Bytes of the host window the variant uses: the standard map and the
// command queueing registers up to and including CQHCI_CFG.
#define SDHCI_BCM2712_REGISTER_WINDOW_SIZE    (SDHCI_BCM2712_CQHCI_CFG + 4U)

/**
 * @brief Hooks of the BCM2712 variant. It needs the config register range
 * (SDHCI_VARIANT_CONFIG_REGISTERS) of at least
 * SDHCI_BCM2712_CONFIG_WINDOW_SIZE bytes and uses no 64-bit ADMA2.
 */
__EXTERN const SDHCIVariant_t g_sdhciBcm2712Variant;

#endif //!__SDHCI_VARIANT_BCM2712_H__
