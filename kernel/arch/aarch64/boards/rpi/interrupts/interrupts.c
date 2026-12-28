/**
 * MollenOS
 *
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
 */

#include <arch/aarch64/arch.h>
#include <firmware/dt/devicetree.h>

#include <arm64/board.h>
#include "bcm2711-msi.h"
#include "brcm-l2.h"
#include "mip.h"

oserr_t
Arm64BoardInterruptInitialize(
    _In_ uint32_t gicId,
    _In_ uint32_t interruptCount)
{
    const DeviceTree_t* tree = DeviceTreeGet();
    oserr_t             status;

    if (!tree) {
        return OS_ENOENT;
    }

    status = Arm64MipInitialize(tree, gicId, interruptCount);
    if (status != OS_EOK) {
        return status;
    }

    status = Arm64Bcm2711MsiInitialize(tree, gicId, interruptCount);
    if (status != OS_EOK) {
        return status;
    }

    // An L2 controller that can't start is logged and left out. It must not
    // stop the boot, so this step has no error to return.
    Arm64BrcmL2Initialize(tree, gicId, interruptCount);
    return OS_EOK;
}
