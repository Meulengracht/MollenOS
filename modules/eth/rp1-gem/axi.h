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
 * AXI bus settings of the GEM DMA. AXI is the bus the GEM uses to reach
 * memory. The device tree can limit how many reads and writes the DMA keeps
 * open at once, and choose the channel that write data waits on. These
 * settings belong to the Cadence binding, so the driver reads them from its
 * own firmware node instead of the shared Ethernet configuration.
 */

#ifndef __RP1_GEM_AXI_H__
#define __RP1_GEM_AXI_H__

#include <ddk/devices/firmware-node.h>
#include <ddk/io.h>

// Device tree properties, as in the Linux driver (macb_probe).
#define RP1_GEM_AXI_READ_PIPE_PROPERTY  "cdns,ar2r-max-pipe"
#define RP1_GEM_AXI_WRITE_PIPE_PROPERTY "cdns,aw2w-max-pipe"
#define RP1_GEM_AXI_WRITE_FILL_PROPERTY "cdns,use-aw2b-fill"

// Bits of Rp1GemAxi_t.Fields, one for each property firmware gave.
#define RP1_GEM_AXI_READ_PIPE  (1U << 0)
#define RP1_GEM_AXI_WRITE_PIPE (1U << 1)
#define RP1_GEM_AXI_WRITE_FILL (1U << 2)

/**
 * @brief AXI settings from firmware.
 * Fields has an RP1_GEM_AXI_* bit for each property firmware gave. A field
 * without its bit keeps the value the hardware already has, as in Linux
 * (gem_init_axi). ReadPipe and WritePipe are the most reads and writes the
 * DMA may have open at once.
 */
typedef struct Rp1GemAxi {
    uint32_t Fields;
    uint8_t  ReadPipe;
    uint8_t  WritePipe;
} Rp1GemAxi_t;

/**
 * @brief Decode the AXI settings from the GEM's firmware node.
 * The two pipeline properties must be exactly one byte long (/bits/ 8 in the
 * device tree source). The fill property must have no value.
 * @param node Checked description of the GEM node.
 * @param axi Receives the settings. Unchanged on failure.
 * @return OS_EOK, also when no property is present, or OS_EINVALPARAMS for a
 *         property of the wrong length.
 */
__EXTERN oserr_t
Rp1GemAxiDecode(
    _In_  const DeviceFirmwareNode_t* node,
    _Out_ Rp1GemAxi_t*                axi);

/**
 * @brief Write the settings to the AMP register. Fields without their bit in
 * Fields keep their current value.
 * @param registers Mapped GEM window. The DMA must be stopped.
 * @param axi Settings from Rp1GemAxiDecode.
 * @return OS_EOK, OS_EDEVFAULT if AMP does not read back, or the register
 *         write error.
 */
__EXTERN oserr_t
Rp1GemAxiApply(
    _In_ DeviceIo_t*        registers,
    _In_ const Rp1GemAxi_t* axi);

#endif //!__RP1_GEM_AXI_H__
