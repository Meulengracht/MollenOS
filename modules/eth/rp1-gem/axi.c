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
 * AXI settings from firmware and the AMP register. See axi.h.
 */

#include <os/syslog.h>

#include "registers.h"
#include "axi.h"

/**
 * Read a one-byte property. An absent property leaves value alone and
 * reports present as zero.
 */
static oserr_t
__ReadByte(
    _In_  const DeviceFirmwareNode_t* node,
    _In_  const char*                 name,
    _Out_ uint8_t*                    value,
    _Out_ uint32_t*                   present)
{
    const uint8_t* data;
    uint32_t       length;

    data = DeviceFirmwareNodeProperty(node, name, &length);
    if (data == NULL) {
        *present = 0;
        return OS_EOK;
    }

    if (length != 1) {
        ERROR("RP1 GEM AXI: property %s is %u bytes long, 1 is required", name, length);
        return OS_EINVALPARAMS;
    }

    *value = data[0];
    *present = 1;
    return OS_EOK;
}

oserr_t
Rp1GemAxiDecode(
    _In_  const DeviceFirmwareNode_t* node,
    _Out_ Rp1GemAxi_t*                axi)
{
    Rp1GemAxi_t result = { 0 };
    uint32_t    present;
    bool        flag;
    oserr_t     status;

    status = __ReadByte(node, RP1_GEM_AXI_READ_PIPE_PROPERTY, &result.ReadPipe, &present);
    if (status != OS_EOK) {
        return status;
    }
    if (present) {
        result.Fields |= RP1_GEM_AXI_READ_PIPE;
    }

    status = __ReadByte(node, RP1_GEM_AXI_WRITE_PIPE_PROPERTY, &result.WritePipe, &present);
    if (status != OS_EOK) {
        return status;
    }
    if (present) {
        result.Fields |= RP1_GEM_AXI_WRITE_PIPE;
    }

    status = DeviceFirmwareNodeFlag(node, RP1_GEM_AXI_WRITE_FILL_PROPERTY, &flag);
    if (status != OS_EOK) {
        ERROR("RP1 GEM AXI: property %s must have no value: %u", RP1_GEM_AXI_WRITE_FILL_PROPERTY, status);
        return status;
    }
    if (flag) {
        result.Fields |= RP1_GEM_AXI_WRITE_FILL;
    }

    *axi = result;
    return OS_EOK;
}

oserr_t
Rp1GemAxiApply(
    _In_ DeviceIo_t*        registers,
    _In_ const Rp1GemAxi_t* axi)
{
    uint32_t value;
    oserr_t  status;

    // Firmware gave nothing, so the hardware values stay.
    if (axi->Fields == 0) {
        return OS_EOK;
    }

    value = Rp1GemRegisterRead(registers, RP1_GEM_AMP);
    if (axi->Fields & RP1_GEM_AXI_READ_PIPE) {
        value = (value & ~RP1_GEM_AMP_AR2R_MASK) | axi->ReadPipe;
    }
    if (axi->Fields & RP1_GEM_AXI_WRITE_PIPE) {
        value = (value & ~RP1_GEM_AMP_AW2W_MASK) | ((uint32_t)axi->WritePipe << RP1_GEM_AMP_AW2W_SHIFT);
    }
    if (axi->Fields & RP1_GEM_AXI_WRITE_FILL) {
        value |= RP1_GEM_AMP_AW2B_FILL;
    }

    status = Rp1GemRegisterWrite(registers, RP1_GEM_AMP, value);
    if (status != OS_EOK) {
        ERROR("RP1 GEM AXI: writing AMP 0x%08x failed: %u", value, status);
        return status;
    }

    // The read back also makes sure the posted write has reached the GEM.
    if (Rp1GemRegisterRead(registers, RP1_GEM_AMP) != value) {
        ERROR("RP1 GEM AXI: AMP does not read back as 0x%08x", value);
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}
