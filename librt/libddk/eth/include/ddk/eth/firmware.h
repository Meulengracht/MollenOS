/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 * What the device tree says about an Ethernet MAC and its PHY, as a driver
 * reads it from its own firmware node (firmware.c), and the reset pulse of
 * the PHY that the driver sends itself (firmware-reset.c).
 *
 * The reader takes the node set of the MAC (DeviceFirmwareTreeRead in
 * ddk/devices/firmware-node.h): the MAC's own node and the nodes below it.
 * The PHY must be one of them, named by the MAC's "phy-handle". A PHY may sit
 * directly below the MAC, which then is its MDIO bus (the RP1 GEM, depth 1),
 * or below an MDIO node that is a child of the MAC (GENET, depth 2).
 */

#ifndef __ETHERNET_FIRMWARE_H__
#define __ETHERNET_FIRMWARE_H__

#include <ddk/devices/firmware-node.h>
#include <ddk/devices/gpio-line.h>

/**
 * @brief How the MAC and the PHY are wired, from "phy-mode" or
 * "phy-connection-type".
 */
enum EthernetPhyMode {
    // MII. Four data lines in each direction, clocked by the PHY at 2.5MHz for
    // 10Mbit/s and 25MHz for 100Mbit/s. Supports 10 and 100Mbit/s only.
    EthernetPhyModeMii = 1,

    // GMII. Eight data lines in each direction, clocked at 125MHz for 1Gbit/s.
    // Falls back to the MII lines and clocks for 10 and 100Mbit/s.
    EthernetPhyModeGmii,

    // RMII. A reduced version of MII that uses two data lines in each direction
    // and a shared 50MHz reference clock, which saves pins on the board.
    // Supports 10 and 100Mbit/s only.
    EthernetPhyModeRmii,

    // RGMII. A reduced version of GMII that uses four data lines in each
    // direction and samples them on both clock edges. Supports 10, 100 and
    // 1000Mbit/s with clocks of 2.5, 25 and 125MHz respectively. The sampling
    // clock must arrive after the data has settled, typically by about 2ns,
    // in each direction. This mode requests no internal PHY delays, so the
    // board wiring or MAC must supply the required clock-to-data timing.
    EthernetPhyModeRgmii,

    // RGMII-ID. The PHY inserts both the receive and the transmit clock delay.
    // Receive runs from PHY to MAC, and transmit runs from MAC to PHY. The MAC
    // must not add the same delays again.
    EthernetPhyModeRgmiiId,

    // RGMII-RXID. The PHY inserts only the receive clock delay, so the MAC must
    // not add a receive delay. The board determines how to supply the transmit
    // delay. This mode does not specify it.
    EthernetPhyModeRgmiiRxId,

    // RGMII-TXID. The PHY inserts only the transmit clock delay, so the MAC must
    // not add a transmit delay. The board determines how to supply the receive
    // delay. This mode does not specify it.
    EthernetPhyModeRgmiiTxId
};

/**
 * @brief Which node names the reset line of the PHY.
 */
enum EthernetResetSource {
    // No reset line. Nothing is pulsed.
    EthernetResetNone,
    // "reset-gpios" of the PHY node, with the timings "reset-assert-us" and
    // "reset-deassert-us" of the PHY node.
    EthernetResetPhyNode,
    // The older binding: "phy-reset-gpios" of the MAC node, with the timings
    // "phy-reset-duration" and "phy-reset-post-delay" of the MAC node, in
    // milliseconds.
    EthernetResetMacNode
};

/**
 * @brief The reset line of the PHY and the times of its pulse.
 * Line names the line for the GPIO line request (ddk/devices/gpio-line.h),
 * valid unless Source is EthernetResetNone. AssertUs is how long the line
 * stays asserted, and DeassertUs how long the PHY needs after the release
 * before it answers on MDIO, both in microseconds.
 */
typedef struct EthernetReset {
    enum EthernetResetSource Source;
    DeviceGpioLine_t         Line;
    uint32_t                 AssertUs;
    uint32_t                 DeassertUs;
} EthernetReset_t;

/**
 * @brief What the reader found for one MAC.
 *
 * Mode is the wiring between MAC and PHY. For RGMII-ID, RGMII-RXID and
 * RGMII-TXID it also says which delays the PHY must insert, so the MAC must
 * not add them again. PhyAddress is the PHY's MDIO address (0 to 31), from
 * its "reg". MaxSpeed is the lower nonzero "max-speed" of MAC and PHY in
 * Mbit/s, or zero without a limit. MacPresent is nonzero when Mac holds a
 * usable station address from the firmware: zero placeholders and group
 * addresses are passed over.
 *
 * PhyNode and MdioNode are the indexes of the PHY and of its MDIO bus in the
 * MAC's node set, for the log. MdioNode is 0 when the PHY sits directly below
 * the MAC, which then uses its own MDIO registers, and MdioOffset and
 * MdioLength are zero. Otherwise they give the MDIO node's register range,
 * an offset into the MAC's first register range.
 */
typedef struct EthernetFirmware {
    enum EthernetPhyMode Mode;
    uint32_t             PhyAddress;
    uint32_t             MaxSpeed;
    uint32_t             MacPresent;
    uint8_t              Mac[6];
    uint32_t             PhyNode;
    uint32_t             MdioNode;
    uint32_t             MdioOffset;
    uint32_t             MdioLength;
    EthernetReset_t      Reset;
} EthernetFirmware_t;

/**
 * @brief What the driver tells the reader about its MAC.
 * Depth is how many levels below the MAC the PHY may sit: 1 when the PHY is a
 * child of the MAC, 2 when an MDIO node sits between them. MdioCompatible is
 * the compatible an MDIO node between MAC and PHY must have, or NULL when the
 * MAC has no such node.
 */
typedef struct EthernetFirmwareRules {
    uint32_t    Depth;
    const char* MdioCompatible;
} EthernetFirmwareRules_t;

/**
 * @brief Read the node set of the MAC from deviced and decode it with
 * EthernetFirmwareDecode. Touches no hardware, so it works before
 * DevicePrepare.
 *
 * @param device The MAC, assigned to this driver.
 * @param rules  What the driver knows about its MAC.
 * @param firmware Receives the answer. Unchanged on failure.
 * @return OS_EOK, the error of DeviceFirmwareTreeRead, or the error of
 *         EthernetFirmwareDecode. Each failure is logged once.
 */
__EXTERN oserr_t
EthernetFirmwareRead(
    _In_  uuid_t                         device,
    _In_  const EthernetFirmwareRules_t* rules,
    _Out_ EthernetFirmware_t*            firmware);

/**
 * @brief Decode the Ethernet description of a MAC from its node set.
 *
 * Refuses the following, each with one log line that names the property.
 * Only a PHY reached over MDIO is supported.
 * - A fixed link (the "fixed-link" property or a "fixed-link" child of the
 *   MAC) and a managed link ("managed").
 * - A missing or malformed "phy-handle", or one that names the MAC itself.
 * - A PHY that is not in the set, or is disabled.
 * - A PHY whose parent does not use one address cell and no size cell, whose
 *   "reg" is not one cell, or whose address is above 31.
 * - A Clause 45 PHY ("ethernet-phy-ieee802.3-c45").
 * - A PHY node, or an MDIO node between MAC and PHY, that names "clocks",
 *   "resets", "power-domains" or a "-supply" property. deviced turns on the
 *   dependencies of the MAC's own node only, so the PHY would run without
 *   them.
 * - An MDIO node that is no child of the MAC, whose compatible is not
 *   rules->MdioCompatible, or whose "reg" is not inside the MAC's first
 *   register range.
 * - A missing, malformed or unknown PHY mode, or a "phy-mode" and a
 *   "phy-connection-type" that differ.
 * - A MAC address property that is not six bytes.
 * - A "max-speed" other than 10, 100 or 1000.
 * - A reset line on both the PHY and the MAC, a reset property that is not
 *   one entry of a controller handle and two cells, or whose flags ask for
 *   more than active low.
 * - Legacy reset times together with PHY reset times, or a legacy time that
 *   does not fit in microseconds.
 *
 * Whether the reset line's controller has two GPIO cells and is a GPIO
 * controller is not checked here: the controller is outside the MAC's node
 * set, and deviced decodes the line for the MAC's dependency plan, which
 * fails the MAC's DevicePrepare when the line does not decode.
 *
 * @param device The MAC, for the reset line and the log.
 * @param tree   The node set of the MAC.
 * @param rules  What the driver knows about its MAC. Depth must match the
 *               depth tree was read with.
 * @param firmware Receives the answer. Unchanged on failure.
 * @return OS_EOK. OS_ENOENT for a PHY that is missing or disabled.
 *         OS_ENOTSUPPORTED for a supported binding the drivers cannot use.
 *         OS_EINVALPARAMS for a malformed property or a missing pointer.
 */
__EXTERN oserr_t
EthernetFirmwareDecode(
    _In_  uuid_t                         device,
    _In_  const DeviceFirmwareTree_t*    tree,
    _In_  const EthernetFirmwareRules_t* rules,
    _Out_ EthernetFirmware_t*            firmware);

/**
 * @brief Pulse the reset line of the PHY: make the line an output at the
 * asserted level, wait AssertUs, release it, and wait DeassertUs so the PHY
 * is ready for MDIO. Nothing happens without a reset line.
 *
 * The device must be prepared, as the GPIO line request requires. The waits
 * block the calling job (usched_job_sleep_us), or busy-wait when that fails.
 *
 * @param firmware The answer of the reader.
 * @return OS_EOK, or the error of a line request or a wait. Each failure is
 *         logged once, and the line keeps the level it had then.
 */
__EXTERN oserr_t
EthernetFirmwareResetPhy(
    _In_ const EthernetFirmware_t* firmware);

#endif //!__ETHERNET_FIRMWARE_H__
