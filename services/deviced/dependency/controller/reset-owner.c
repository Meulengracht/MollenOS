/**
 * Copyright 2026, Philip Meulengracht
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
 * The reset owner of a controller's device.
 *
 * The reset controller node behind an enabled controller gets one dependency
 * owner of kind FdtPlatformReset. switch-owner.c counts the users of each
 * line. The first user deasserts the line and the last one asserts it again,
 * both through the reset controller contract (contracts/reset.gr).
 */

#include <dependency/controller/calls.h>
#include <dependency/controller/record.h>

// Switches a line on (deassert, the device runs) or off (assert, the device
// is held in reset).
static oserr_t
__ResetSwitch(
    _In_ struct DmController* controller,
    _In_ uint32_t             line,
    _In_ int                  on)
{
    if (on) {
        return DmControllerResetDeassert(controller, line);
    }
    return DmControllerResetAssert(controller, line);
}

void
DmControllerResetsInitialize(
    _In_ struct DmController* controller)
{
    DmControllerSwitchesInitialize(&controller->Resets, controller, FdtPlatformReset, "reset line", __ResetSwitch);
}

oserr_t
DmControllerResetsRegister(
    _In_ struct DmController*             controller,
    _In_ const struct FdtControllerNodes* nodes)
{
    return DmControllerSwitchesRegister(&controller->Resets, nodes->ResetNode);
}

oserr_t
DmControllerResetsUnregister(
    _In_ struct DmController* controller)
{
    return DmControllerSwitchesUnregister(&controller->Resets);
}
