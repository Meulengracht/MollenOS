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
 * SDHCI engine, the board hook table (SDHCIBoard_t): what whoever knows the
 * bus and the board supplies for one host. Which register windows to use,
 * which interrupt source, the controller's input clock, the signaling
 * voltage and its switch to 1.8 V, the card supply, and the board values
 * (SDHCIBoardValues_t): wired data lines, removable or not, a card clock
 * limit, how the card is detected, and the timings and voltage switch the
 * board allows. pci.c holds the board hooks of a PCI host and platform.c
 * those of a device tree host. The other hook table, for the quirks of the
 * controller, is in variant.h. controller.h describes how the two tables
 * work together and the threading rule for their hooks.
 *
 * The word "slot" in this driver means the physical card slot, or the card
 * layer's SDSlot_t (ddk/sd/slot.h), never this table.
 */

#ifndef __SDHCI_BOARD_H__
#define __SDHCI_BOARD_H__

#include <ddk/devices/resources.h>
#include <ddk/interrupts/interrupt.h>
#include <ddk/io.h>
#include <os/osdefs.h>
#include <ddk/sd/host.h>
#include "types.h"
#include "variant.h"

// Bits for SDHCIBoardValues_t.Flags.
// The present state register reports card presence for this slot. Without it
// SDHCICardDetectGetState returns OS_ENOTSUPPORTED, and the card layer
// finds a card by probing it.
#define SDHCI_BOARD_CARD_DETECT        0x1U
// The present state register reports the write protect switch of this slot.
// Only used together with SDHCI_BOARD_CARD_DETECT.
#define SDHCI_BOARD_WRITE_PROTECT      0x2U
// The board says that no card detect signal works for this slot ("broken-cd"
// in a device tree). The card is found by probing. A variant whose host
// refuses commands without a detected card forces presence for such a slot.
// Never set together with SDHCI_BOARD_CARD_DETECT.
#define SDHCI_BOARD_BROKEN_CARD_DETECT 0x4U
// The board is wired and qualified for MMC HS200 at 1.8 V ("mmc-hs200-1_8v"
// in a device tree). Without it the engine does not list HS200, even when
// the host's capability register lists SDR104, because the traces of the
// board decide whether 200 MHz works.
#define SDHCI_BOARD_MMC_HS200          0x8U
// The board is wired and qualified for MMC HS400 with enhanced strobe at
// 1.8 V ("mmc-hs400-1_8v" together with "mmc-hs400-enhanced-strobe" in a
// device tree). The device sends its data and a strobe at 200 MHz on both
// clock edges, so the traces of the board decide whether it works. Without
// the flag the engine does not list the timing.
#define SDHCI_BOARD_MMC_HS400_ES       0x10U
// The slot's lines can switch from 3.3 V to 1.8 V while the card has power,
// which an SD card needs for the SD UHS-I timings (CMD11). Without the flag
// the engine lists one signaling voltage and no SD UHS timing. The PCI board
// hooks set it, because on a PCI host the controller moves the lines itself
// when the 1.8 V bit of host control 2 is set, as Linux assumes for a host
// without a vqmmc regulator. The device tree board hooks set it when the
// slot powers up at 3.3 V and its "vqmmc" supply can also give 1.8 V, which
// they find out at the first SelectSignalVoltage call. Their
// SwitchSignalTo180 hook then moves that supply.
#define SDHCI_BOARD_SIGNAL_SWITCH      0x20U

/**
 * @brief Board values of one slot, applied by the engine after the variant
 * has corrected the capabilities.
 *
 * WiredBusWidth is the number of data lines the slot is wired for. The host's
 * bus widths are limited to it. Removable replaces what the capability
 * register's slot type says: true for a slot that takes removable cards,
 * false for a soldered device. MaximumClockHz lowers the card clock limit
 * when it is nonzero and below the host's. Flags holds SDHCI_BOARD_* bits. A
 * variant may read these values from SDHCIController_t.BoardValues in
 * RestoreConfiguration and ConfigureBus, for example to decide whether to
 * force card presence.
 */
typedef struct SDHCIBoardValues {
    enum SDBusWidth WiredBusWidth;
    bool            Removable;
    uint32_t        MaximumClockHz;
    uint32_t        Flags;
} SDHCIBoardValues_t;

/**
 * @brief Hooks of one host, supplied by whoever knows the bus and the board.
 *
 * SelectRegisters, SetCardPower and DescribeBoard are required.
 * SelectInterruptSource may be NULL when the bus chooses the interrupt, as
 * on PCI. GetInputClock may be NULL when the board has no other source for
 * the base clock than the capability register, as on PCI.
 * SelectSignalVoltage may be NULL for a slot that always powers up at 3.3 V.
 * SwitchSignalTo180 may be NULL when the controller moves the lines itself,
 * as on PCI. SelectConfigRegisters may be NULL for a board that has no
 * second register range, and then a variant that needs one
 * (SDHCI_VARIANT_CONFIG_REGISTERS) is refused. Hooks are called on the worker
 * thread, or on the setup or teardown job while no worker loop runs (see
 * Threading at the top of controller.h).
 * The board hooks find their own state in SDHCIController_t.BoardContext,
 * which the caller sets before SDHCIControllerPrepare.
 *
 * Logging: a hook that fails logs the reason itself, with the device ID. The
 * engine propagates the error without logging it again.
 */
typedef struct SDHCIBoard {
    // Short name used in log lines, for example "pci".
    const char* Name;

    /**
     * @brief Choose the host's register window among the device resources.
     *
     * Called once, after DevicePrepare and before any register access. The
     * engine then checks that it is a memory window of at least
     * SDHCIVariant_t.RegisterWindowSize bytes.
     *
     * @param controller Controller being set up. Device is set.
     * @param resources Resources returned by DeviceGetResources.
     * @param registersOut Receives a copy of the chosen memory resource. The
     *                     engine acquires and releases it.
     * @return OS_EOK, or an error that stops setup. The hook logs the reason.
     */
    oserr_t (*SelectRegisters)(
        _In_  SDHCIController_t*            controller,
        _In_  const struct DeviceResources* resources,
        _Out_ DeviceIo_t*                   registersOut);

    /**
     * @brief Choose the variant's config register window among the device
     * resources.
     *
     * Called once, right after SelectRegisters, and only for a variant with
     * SDHCI_VARIANT_CONFIG_REGISTERS. The engine then checks that it is a
     * memory window of at least SDHCIVariant_t.ConfigWindowSize bytes.
     *
     * @param controller Controller being set up. Device is set.
     * @param resources Resources returned by DeviceGetResources.
     * @param registersOut Receives a copy of the chosen memory resource. The
     *                     engine acquires and releases it.
     * @return OS_EOK, or OS_ENOENT when the board describes no such range.
     *         Any error stops setup. The hook logs the reason.
     */
    oserr_t (*SelectConfigRegisters)(
        _In_  SDHCIController_t*            controller,
        _In_  const struct DeviceResources* resources,
        _Out_ DeviceIo_t*                   registersOut);

    /**
     * @brief Choose the firmware interrupt source of the host.
     *
     * Called once by SDHCIInterruptSetup, after the interrupt object is
     * initialized and before the vector is reserved. A device tree host
     * selects an entry of its "interrupts" property here
     * (DeviceInterruptSelectSource). Without the hook the bus chooses: a PCI
     * host gets MSI-X, MSI or its INTx line.
     *
     * @param controller Controller whose interrupt is being set up.
     * @param object The controller's interrupt object, initialized for the
     *               device.
     * @return OS_EOK, or the error from DeviceInterruptSelectSource. The hook
     *         logs the reason.
     */
    oserr_t (*SelectInterruptSource)(
        _In_ SDHCIController_t* controller,
        _In_ DeviceInterrupt_t* object);

    /**
     * @brief Read the rate of the controller's input clock (the base clock).
     *
     * The engine reads it once, after the variant has decoded the
     * capabilities. It logs both values, warns when both are nonzero and
     * differ, and keeps the capability value then. The input clock is used
     * only when the capabilities report a base clock of zero.
     *
     * @param controller Controller being set up.
     * @param clockHzOut Receives the rate in Hz.
     * @return OS_EOK, or an error when the rate is not known. The hook logs
     *         the reason.
     */
    oserr_t (*GetInputClock)(
        _In_  SDHCIController_t* controller,
        _Out_ uint32_t*          clockHzOut);

    /**
     * @brief Set the slot's I/O lines to the voltage they power up at, and
     * report that voltage.
     *
     * The engine calls it first during controller setup, before it asks for
     * the board values and derives the host limits
     * (SDHCICapabilitiesSelectSignal in capabilities.h). This driver has not
     * switched the card supply on then, but a boot loader may have left it
     * on. No command has run, so the card does not use its lines yet. The
     * hook may find out here whether the slot can switch to 1.8 V, and report
     * it in DescribeBoard. The answer is the power-on voltage, which the
     * engine publishes in SDHostLimits_t.SignalVoltages. A slot whose I/O
     * supply is fixed at 1.8 V, as on a Compute Module 5 with soldered eMMC,
     * answers SDBusSignal180, and only an eMMC device can work there. A slot
     * that powers up at 3.3 V on a board with SDHCI_BOARD_SIGNAL_SWITCH also
     * gets 1.8 V in the limits (see SwitchSignalTo180).
     *
     * The engine calls it again each time it powers the card on, before the
     * 1.8 V bit of host control 2 and before SetCardPower, so the card never
     * gets its supply while the lines run at another voltage. The hook
     * decides once, at the first call, and selects the same voltage again
     * and gives the same answer after that. The engine writes host control 2
     * to match the answer at power on and after every full reset.
     *
     * @param controller Controller whose slot to set.
     * @param signalOut Receives the signaling voltage now in effect.
     * @return OS_EOK, or the error from the platform control. The hook logs
     *         the reason.
     */
    oserr_t (*SelectSignalVoltage)(
        _In_  SDHCIController_t* controller,
        _Out_ enum SDBusSignal*  signalOut);

    /**
     * @brief Move the slot's I/O supply from 3.3 V to 1.8 V while the card
     * has power.
     *
     * Only used on a board with SDHCI_BOARD_SIGNAL_SWITCH. The engine calls
     * it once for each voltage switch of an SD card (SetBus in
     * ddk/sd/host.h), with the card clock stopped and before it sets the
     * 1.8 V bit of host control 2. The hook waits until the supply is
     * stable before it returns. The two hooks work as a pair. This one
     * moves the lines to 1.8 V once, and SelectSignalVoltage brings them
     * back to the power-on voltage at the next card power on. NULL means
     * the controller moves the lines itself when the bit is set, as on a
     * PCI host.
     *
     * @param controller Controller whose slot to switch.
     * @return OS_EOK, or the error from the platform control. The hook logs
     *         the reason.
     */
    oserr_t (*SwitchSignalTo180)(
        _In_ SDHCIController_t* controller);

    /**
     * @brief Switch the slot's card supply, outside the SDHCI registers.
     *
     * The engine calls it before it sets bus power in the power control
     * register when powering on, and after it clears bus power when powering
     * off. Teardown calls it once more with SDBusPowerOff, after the host
     * reset and before DeviceStop, if it was called before. Must accept being
     * called with the requested state already in effect. The PCI board hook
     * does nothing, because on a PCI host the power control register is the
     * card's power switch.
     *
     * @param controller Controller whose slot to switch.
     * @param power Requested card power.
     * @return OS_EOK, or the error from the platform control. The hook logs
     *         the reason.
     */
    oserr_t (*SetCardPower)(
        _In_ SDHCIController_t* controller,
        _In_ enum SDBusPower    power);

    /**
     * @brief Report the board values of the slot.
     *
     * Called once, after the variant has interpreted the capabilities and
     * after the first SelectSignalVoltage call, so the board values may use
     * what that call found out, such as SDHCI_BOARD_SIGNAL_SWITCH.
     *
     * @param controller Controller being set up.
     * @param capabilities The capabilities as the variant left them. A board
     *                     whose bus does not describe the wiring can derive
     *                     the values from them.
     * @param valuesOut Receives the board values. The engine zeroes it first.
     * @return OS_EOK, or an error that stops setup. The hook logs the reason.
     */
    oserr_t (*DescribeBoard)(
        _In_  SDHCIController_t*         controller,
        _In_  const SDHCICapabilities_t* capabilities,
        _Out_ SDHCIBoardValues_t*        valuesOut);
} SDHCIBoard_t;

#endif //!__SDHCI_BOARD_H__
