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
 * The board hooks of an SDHCI host that the device tree describes (a
 * PlatformDevice_t). Such a host needs board facts that a PCI host does not:
 * which controller variant fits its compatible, its SD configuration, its
 * register ranges and interrupt, and the supplies and clock that deviced
 * controls for it. This file collects those steps, so the module lifecycle
 * in main.c stays the same for both kinds of host, and so a host test can
 * build it against fakes of the libddk calls.
 *
 * Setup, before SDHCIControllerPrepare (SDHCIPlatformSetup):
 * 1. Choose the controller variant by compatible, from the one table in
 *    platform.c. "brcm,bcm2711-emmc2" gets the BCM2711 variant and
 *    "brcm,bcm2712-sdhci" the BCM2712 variant. Anything else is refused.
 * 2. Read the host's firmware node (DeviceFirmwareNodeRead) and decode the
 *    SD configuration from it (SDFirmwareDecode in ddk/sd/firmware.h). Then
 *    find the register ranges in "reg" and "reg-names" (see below), and use
 *    SDHCI_PLATFORM_DEFAULT_BUS_WIDTH data lines when the node has no
 *    "bus-width". This reads firmware data only, so it works before
 *    DevicePrepare.
 * 3. Leave a host alone whose role is not a memory slot, such as a host with
 *    a Wi-Fi chip below it. Nothing else is called for it.
 * 4. Log the configuration in one line. It ends with "hs200 yes" or
 *    "hs200 no", whether the board allows HS200, "hs400es yes" or
 *    "hs400es no", whether it allows HS400 with enhanced strobe (see the
 *    board values below), and "1v8 yes" or "1v8 no", whether the board
 *    allows 1.8 V on the lines ("no-1-8-v" gives "1v8 no").
 * 5. DeviceSupplyManage for "vmmc" and "vqmmc" when the configuration names
 *    them. DevicePrepare then reserves both supplies without switching them,
 *    because card setup runs a controlled power cycle itself.
 * 6. Point the controller's BoardContext at the platform state, and hand out
 *    the variant and these board hooks for SDHCIControllerPrepare.
 *
 * Register ranges: deviced lists the ranges of "reg" in order, one device
 * resource each. Without "reg-names" the first range holds the host
 * registers and there is no config range. With "reg-names", every range
 * needs exactly one name, the range named "host" holds the host registers,
 * and the range named "cfg", when there is one, is the config range of a
 * BRCMSTB host (SDHCI_VARIANT_CONFIG_REGISTERS in variant.h). A "reg" that is
 * not whole entries, or a "reg-names" without "host", with a malformed list
 * or with another number of names than ranges, is refused.
 *
 * After that the engine runs as on PCI. It calls the board hooks here:
 * - Register window: the device resource at the host register position.
 * - Config register window, for a variant that asks for one: the device
 *   resource at the "cfg" position. A node without a "cfg" entry in
 *   "reg-names" has none, and setup fails.
 * - Interrupt source: the first entry of the "interrupts" property
 *   (SDHCI_PLATFORM_INTERRUPT_SOURCE).
 * - Input clock: DeviceClockGetRate(device, 0).
 * - Signaling voltage, once during controller setup and again before every
 *   card power on: without "vqmmc" the slot signals at 3.3 V, nothing is
 *   called, and the slot cannot switch to 1.8 V. With it, the first call,
 *   during controller setup, asks "vqmmc" for 3.3 V (DeviceSupplySetVoltage).
 *   When the supply answers OS_ENOTSUPPORTED, as a fixed 1.8 V regulator
 *   does, and the board allows 1.8 V (no "no-1-8-v"), it asks for 1.8 V
 *   instead. Any other error fails controller setup. The choice is logged
 *   once and kept, the engine publishes it to the card layer, and every card
 *   power on selects the same voltage again.
 * - Whether the slot can switch to 1.8 V, found out once in the same first
 *   call: when "vqmmc" gave 3.3 V and the board allows 1.8 V, it asks
 *   "vqmmc" for 1.8 V and then for 3.3 V again, because supply.h has no
 *   call that lists the voltages of a supply. OS_ENOTSUPPORTED for 1.8 V
 *   means the supply has no 1.8 V state, such as a supply fixed at 3.3 V: the
 *   slot stays at 3.3 V and setup goes on. Any other error, and a failure to
 *   go back to 3.3 V, fails controller setup. The outcome is logged once.
 *   The Raspberry Pi 4 "vqmmc" is a "regulator-gpio" with a 1.8 V and a
 *   3.3 V state, so its slot can switch.
 * - Switch to 1.8 V, for an SD card's voltage switch (CMD11) while the card
 *   has power: ask "vqmmc" for 1.8 V. deviced returns only after the
 *   regulator's settling time ("regulator-settling-time-us"), so the supply
 *   is stable when the hook returns. The next card power on selects 3.3 V
 *   again (see the signaling voltage above).
 * - Card power on: switch "vmmc" on. Card power off: switch "vmmc" off.
 *   A "vmmc" that cannot be switched off (OS_ENOTSUPPORTED, an always-on
 *   supply such as a soldered eMMC device can have) means no power cycle is
 *   possible. That is logged once and the call succeeds. Every other error
 *   fails the call. deviced gives OS_ENOTSUPPORTED only from the firmware
 *   description of the regulator, never for a failed GPIO line.
 * - Board values: the wired data lines from "bus-width", removable unless
 *   "non-removable", the card clock limit from "max-frequency", card
 *   detect and write protect through the present state register only when
 *   the configuration leaves both to the host, and
 *   SDHCI_BOARD_BROKEN_CARD_DETECT for "broken-cd". SDHCI_BOARD_MMC_HS200
 *   when the node lists "mmc-hs200-1_8v" and has no "no-1-8-v". The engine
 *   lists HS200 only when the host also lists SDR104 and the slot signals at
 *   1.8 V (capabilities.h). SDHCI_BOARD_MMC_HS400_ES when the node lists
 *   both "mmc-hs400-1_8v" and "mmc-hs400-enhanced-strobe" and has no
 *   "no-1-8-v". The engine lists HS400 with enhanced strobe only when the
 *   variant can sample with the device's strobe, the host lists high speed,
 *   and the slot has eight lines and signals at 1.8 V (capabilities.h).
 *   With these board hooks the slot signals at 1.8 V from power on only
 *   when "vqmmc" cannot give 3.3 V (see the signaling voltage above), as on
 *   the Compute Module 5. The BCM2712 variant also selects its delay line
 *   clock for either flag (variants/bcm2712.h). SDHCI_BOARD_SIGNAL_SWITCH
 *   when the first signaling voltage call found that the slot can switch to
 *   1.8 V (see above). The engine asks for the board values after that call
 *   (capabilities.h). It lists the SD UHS-I timings only when the host also
 *   lists one of SDR50, SDR104 and DDR50 and the slot has four lines.
 *
 * Teardown needs nothing from this file. The engine switches the card supply
 * off before DeviceStop (SDHCIControllerDestroy), and DeviceStop releases
 * everything deviced reserved.
 *
 * Threading: SDHCIPlatformSetup runs on the registration job. The board hooks
 * follow the rule of every hook (Threading in controller.h): they run on the
 * controller's worker, or on the setup or teardown job while no worker loop
 * runs.
 */

#ifndef __SDHCI_PLATFORM_H__
#define __SDHCI_PLATFORM_H__

#include <ddk/devices/device.h>
#include <os/osdefs.h>
#include <ddk/sd/firmware.h>
#include "board.h"
#include "types.h"
#include "variant.h"

// Supply names for ddk/devices/supply.h: card power and I/O signaling voltage.
#define SDHCI_PLATFORM_SUPPLY_VMMC  "vmmc"
#define SDHCI_PLATFORM_SUPPLY_VQMMC "vqmmc"

// Signaling voltages selected on "vqmmc", in microvolts. 3.3 V is asked for
// first. 1.8 V is used from power on only when the supply cannot give 3.3 V.
// On a slot that powers up at 3.3 V, 1.8 V is asked for once during
// controller setup, to find out whether the slot can switch, and again at
// each voltage switch of an SD card (see above).
#define SDHCI_PLATFORM_SIGNAL_3V3_UV 3300000U
#define SDHCI_PLATFORM_SIGNAL_1V8_UV 1800000U

// Position of the controller's input clock in the device's "clocks" property.
#define SDHCI_PLATFORM_INPUT_CLOCK 0U

// Firmware interrupt source the host uses: the first entry of its
// "interrupts" property. On a Raspberry Pi 4 that line is shared with the
// Wi-Fi SDHCI host.
#define SDHCI_PLATFORM_INTERRUPT_SOURCE 0U

// Data lines of a memory slot whose node has no "bus-width". The SDHCI
// register interface always wires four data lines, and Linux's SDHCI core
// also uses four when the property is absent.
#define SDHCI_PLATFORM_DEFAULT_BUS_WIDTH 4U

// Register position of a range that the firmware node does not name.
#define SDHCI_PLATFORM_REGISTER_NONE 0xFFFFFFFFU

/**
 * The slot's signaling voltage from power on, as chosen at the first call of
 * the board hook, which the engine makes during controller setup. A voltage
 * switch of an SD card does not change it (see SDHCIPlatform_t.CanSwitchTo1V8).
 */
enum SDHCIPlatformSignal {
    // The board hook has not run yet, so nothing was chosen. Controller
    // setup leaves this state, or fails.
    SDHCIPlatformSignalNotChosen,
    // 3.3 V: "vqmmc" accepted it, or the slot has no "vqmmc".
    SDHCIPlatformSignal3V3,
    // 1.8 V: "vqmmc" cannot give 3.3 V and the board allows 1.8 V.
    SDHCIPlatformSignal1V8
};

/**
 * @brief Platform state of one host.
 *
 * Lives next to the controller and must stay valid until the controller's
 * teardown has finished, because the board hooks find it through
 * SDHCIController_t.BoardContext. Device, Configuration, HostRegister and
 * ConfigRegister are set by SDHCIPlatformSetup. HostRegister and
 * ConfigRegister are positions among the device's register ranges, see
 * "Register ranges" above. ConfigRegister is SDHCI_PLATFORM_REGISTER_NONE
 * when the node names no "cfg" range. Signal is set by the first call of the
 * signaling voltage hook, during controller setup, and kept after that.
 * CanSwitchTo1V8 is set by the same call, before Signal leaves
 * SDHCIPlatformSignalNotChosen, when the slot powers up at 3.3 V and
 * "vqmmc" can also give 1.8 V. It never changes after that. It is a fact
 * about the slot, not a state: the present voltage of the lines is not
 * tracked here. PowerCycleLogged is set once the missing power cycle has
 * been logged.
 */
typedef struct SDHCIPlatform {
    Device_t*                 Device;
    SDFirmwareConfiguration_t Configuration;
    uint32_t                  HostRegister;
    uint32_t                  ConfigRegister;
    enum SDHCIPlatformSignal  Signal;
    bool                      CanSwitchTo1V8;
    bool                      PowerCycleLogged;
} SDHCIPlatform_t;

/**
 * @brief Board hooks of a device tree host. BoardContext must point at the
 * host's SDHCIPlatform_t, which SDHCIPlatformSetup arranges.
 */
__EXTERN const SDHCIBoard_t g_sdhciPlatformBoard;

/**
 * @brief Tell whether a device descriptor is a valid platform device.
 *
 * @param device Converted device descriptor.
 * @return true for a PlatformDevice_t that passes PlatformDeviceValidate.
 */
__EXTERN bool
SDHCIPlatformIsDevice(
    _In_ const Device_t* device);

/**
 * @brief Find the controller variant for a platform device by its
 * compatibles.
 *
 * The compatibles are tried in firmware order, so the most specific entry
 * that the driver knows decides.
 *
 * @param device Valid platform device (see SDHCIPlatformIsDevice).
 * @return The variant, or NULL when no compatible is known.
 */
__EXTERN const SDHCIVariant_t*
SDHCIPlatformFindVariant(
    _In_ const Device_t* device);

/**
 * @brief Prepare a platform host for SDHCIControllerPrepare.
 *
 * Runs steps 1 to 6 of the file description. On success the controller's
 * BoardContext points at the platform state, and variantOut and boardOut
 * receive what to pass to SDHCIControllerPrepare. The PCI counterpart is
 * SDHCIPciSetup (pci.h).
 *
 * @param platform Zeroed platform state.
 * @param device Platform device. Must stay valid until teardown is done.
 * @param controller Zeroed controller of the same device.
 * @param variantOut Receives the controller variant. Unchanged on failure.
 * @param boardOut Receives the board hooks. Unchanged on failure.
 * @return OS_EOK when the host can be set up.
 *         OS_ENOTSUPPORTED when the compatible is unknown or the host is not
 *         a memory slot. Nothing was changed for the device then.
 *         OS_EINVALPARAMS for "reg" or "reg-names" that do not describe the
 *         register ranges as above.
 *         Otherwise the error of DeviceFirmwareNodeRead, SDFirmwareDecode or
 *         DeviceSupplyManage. Each failure is logged once here.
 */
__EXTERN oserr_t
SDHCIPlatformSetup(
    _In_  SDHCIPlatform_t*       platform,
    _In_  Device_t*              device,
    _In_  SDHCIController_t*     controller,
    _Out_ const SDHCIVariant_t** variantOut,
    _Out_ const SDHCIBoard_t**   boardOut);

#endif //!__SDHCI_PLATFORM_H__
