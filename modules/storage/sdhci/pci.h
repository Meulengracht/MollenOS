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
 * The board hooks of a PCI SDHCI host (SDHCIBoard_t in board.h).
 *
 * Setup, before SDHCIControllerPrepare (SDHCIPciSetup): a PCI host always
 * uses the standard controller variant (variants/standard.h) with these board
 * hooks. It needs no state of its own, so BoardContext stays NULL.
 *
 * Register window: a PCI SDHCI function can hold several slots, each in its
 * own memory BAR. The slot information byte at configuration offset 0x40 names
 * the BAR of the first slot and the number of slots. Only the first slot is
 * used until a host with several slots has been tested.
 *
 * Interrupt: the bus chooses MSI-X, MSI or the INTx line, so there is no
 * SelectInterruptSource hook.
 *
 * Input clock: none. The base clock comes from the capability register only,
 * and a host that reports none is refused.
 *
 * Card power: the power control register is the card's power switch, so
 * there is no step outside the SDHCI registers.
 *
 * Board values: PCI does not describe the wiring, so they follow the slot
 * type in the capability register. A removable slot is wired for four data
 * lines and has a write protect switch. An embedded slot is wired for every
 * width the host supports. Card detect works on both, there is no board clock
 * limit. Every slot can switch its lines to 1.8 V (SDHCI_BOARD_SIGNAL_SWITCH),
 * because the controller moves them itself when the 1.8 V bit of host
 * control 2 is set. There is no SwitchSignalTo180 hook.
 */

#ifndef __SDHCI_PCI_H__
#define __SDHCI_PCI_H__

#include <ddk/devices/device.h>
#include <os/osdefs.h>
#include "board.h"
#include "variant.h"

/**
 * @brief Board hooks of a PCI host. They need no BoardContext.
 */
__EXTERN const SDHCIBoard_t g_sdhciPciBoard;

/**
 * @brief Choose the variant and the board hooks for a PCI host.
 *
 * The PCI counterpart of SDHCIPlatformSetup (platform.h). A PCI host needs no
 * firmware data, no supplies and no board state, so this only hands out the
 * standard variant and g_sdhciPciBoard for SDHCIControllerPrepare. The board
 * hooks check later that the device is a PCI function.
 *
 * @param device PCI device (a BusDevice_t). Unused, it is passed so both
 *               setup functions take the device they prepare.
 * @param variantOut Receives the controller variant.
 * @param boardOut Receives the board hooks.
 * @return OS_EOK, or OS_EINVALPARAMS for a NULL pointer.
 */
__EXTERN oserr_t
SDHCIPciSetup(
    _In_  Device_t*              device,
    _Out_ const SDHCIVariant_t** variantOut,
    _Out_ const SDHCIBoard_t**   boardOut);

#endif //!__SDHCI_PCI_H__
