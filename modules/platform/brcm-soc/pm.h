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
 * The V3D power domain and reset of the power management ("pm") block of the
 * BCM2711 (Raspberry Pi 4, "brcm,bcm2711-pm") and BCM2712 (Raspberry Pi 5,
 * "brcm,bcm2712-pm"). See pm.c.
 */

#ifndef __BRCM_SOC_PM_H__
#define __BRCM_SOC_PM_H__

#include <ddk/devices/firmware-node.h>
#include <ddk/io.h>
#include <os/osdefs.h>

// The password every write to the pm block and to a bridge block carries in
// its top byte. A write without it is ignored. Only the low 24 bits of a
// value reach the register.
#define PM_PASSWORD      0x5a000000U
#define PM_PASSWORD_MASK 0x00ffffffU

// Offset of the GRAFX register in the pm block of each chip.
#define PM_GRAFX_BCM2711 0x10cU
#define PM_GRAFX_BCM2712 0x304U

// Bit 6 (V3DRSTN) of the GRAFX register. Set lets the GPU out of reset.
#define PM_GRAFX_V3D_RUN (1U << 6)

// Registers of the bus bridge of the GPU, inside the "rpivid_asb" range.
#define PM_BRIDGE_SLAVE_CONTROL  0x08U
#define PM_BRIDGE_MASTER_CONTROL 0x0cU
#define PM_BRIDGE_IDENTITY       0x20U

// Value of the identity register: "brdg" in ASCII.
#define PM_BRIDGE_IDENTITY_VALUE 0x62726467U

// Bits of a bridge control register. Bit 0 asks the side to stop, bit 1
// reports that it has stopped.
#define PM_BRIDGE_STOP_REQUEST     (1U << 0)
#define PM_BRIDGE_STOP_ACKNOWLEDGE (1U << 1)

// The bridge range must reach the end of the identity register. deviced
// publishes it with that length, see firmware/boards/bcm.c.
#define PM_BRIDGE_MINIMUM_LENGTH (PM_BRIDGE_IDENTITY + 4U)

// How many times a bridge control register is read before a missing answer
// fails the step. See pm.c.
#define PM_BRIDGE_ACKNOWLEDGE_READS 1000U

// The numbers the block serves: the cell after the pm node's handle in
// "power-domains" (GRAFX_V3D) and in "resets" (V3D).
#define PM_DOMAIN_GRAFX_V3D 1U
#define PM_RESET_V3D        0U

/**
 * @brief The chip of a pm block, from its compatible.
 */
enum PmChip {
    // "brcm,bcm2711-pm": GRAFX at 0x10c and a bus bridge in "rpivid_asb".
    PmChipBcm2711,
    // "brcm,bcm2712-pm": GRAFX at 0x304 and no bridge.
    PmChipBcm2712
};

/**
 * @brief What the driver knows about the GPU.
 */
enum PmGpu {
    // The driver has not powered the GPU on, or has powered it off. The
    // firmware may have left it on before the driver started. A zeroed
    // block starts here.
    PmGpuOff = 0,
    // The reset bit is set and both bridge sides run.
    PmGpuOn,
    // An undo step failed. See pm.c.
    PmGpuFaulted
};

/**
 * @brief One pm block. PmRange and BridgeRange are the indexes of the "pm"
 * and "rpivid_asb" ranges in the device's resources, from "reg-names".
 * Pm and Bridge are the acquired register windows, valid from PmAttach until
 * the caller releases them. Bridge is NULL on the BCM2712.
 */
typedef struct PmBlock {
    uuid_t      DeviceId;
    enum PmChip Chip;
    uint32_t    GrafxOffset;
    uint32_t    PmRange;
    uint32_t    BridgeRange;
    DeviceIo_t* Pm;
    DeviceIo_t* Bridge;
    enum PmGpu  Gpu;
} PmBlock_t;

/**
 * @brief Set up a block record and find its register ranges by name in the
 * firmware node. Touches no register.
 *
 * @param block    Block to set up.
 * @param deviceId Device ID that deviced gave the block.
 * @param chip     The chip, from the compatible.
 * @param node     Firmware node of the device.
 * @return OS_EOK, or OS_ENOTSUPPORTED when "reg-names" lacks "pm", or
 *         "rpivid_asb" on the BCM2711.
 */
__EXTERN oserr_t
PmDescribe(
    _Out_ PmBlock_t*                  block,
    _In_  uuid_t                      deviceId,
    _In_  enum PmChip                 chip,
    _In_  const DeviceFirmwareNode_t* node);

/**
 * @brief Check that the register windows are long enough and attach them.
 * Reads and writes nothing.
 *
 * @param block  Described block.
 * @param pm     The "pm" window. Must stay valid while attached.
 * @param bridge The "rpivid_asb" window on the BCM2711, NULL on the BCM2712.
 * @return OS_EOK, or OS_ENOTSUPPORTED for a window that is not memory or too
 *         short.
 */
__EXTERN oserr_t
PmAttach(
    _InOut_ PmBlock_t*  block,
    _In_    DeviceIo_t* pm,
    _In_    DeviceIo_t* bridge);

/**
 * @brief Switch power domain 1 on or off. It changes nothing, see pm.c.
 *
 * @return OS_EOK for domain 1, OS_EINVALPARAMS for any other domain.
 */
__EXTERN oserr_t
PmDomainSetEnabled(
    _In_ PmBlock_t* block,
    _In_ uint32_t   domain,
    _In_ int        enabled);

/**
 * @brief Assert (power off) or deassert (power on) reset 0 of the GPU. The
 * caller serializes all calls for one block.
 *
 * @param block    Attached block.
 * @param reset    Reset number. Only 0 is served.
 * @param asserted Nonzero to power the GPU off.
 * @return OS_EOK, OS_EINVALPARAMS for any other reset, OS_EDEVFAULT for a
 *         bridge that does not identify itself or a GPU that faulted
 *         earlier, OS_ETIMEOUT for a bridge side that did not answer, or the
 *         error of a register write.
 */
__EXTERN oserr_t
PmResetSet(
    _In_ PmBlock_t* block,
    _In_ uint32_t   reset,
    _In_ int        asserted);

#endif //!__BRCM_SOC_PM_H__
