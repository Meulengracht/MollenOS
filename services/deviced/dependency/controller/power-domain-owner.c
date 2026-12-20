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
 * The power domain owner of a controller's device.
 *
 * The power domain controller node behind an enabled controller gets one
 * dependency owner of kind FdtPlatformPower. switch-owner.c counts the users
 * of each domain. The first user switches the domain on and the last one
 * switches it off again, both through the power domain controller contract
 * (contracts/power_domain.gr).
 */

#include <dependency/controller/calls.h>
#include <dependency/controller/record.h>

static oserr_t
__PowerDomainSwitch(
    _In_ struct DmController* controller,
    _In_ uint32_t             domain,
    _In_ int                  on)
{
    return DmControllerPowerDomainSetEnabled(controller, domain, on);
}

void
DmControllerPowerDomainsInitialize(
    _In_ struct DmController* controller)
{
    DmControllerSwitchesInitialize(&controller->PowerDomains, controller, FdtPlatformPower, "power domain",
                                   __PowerDomainSwitch);
}

oserr_t
DmControllerPowerDomainsRegister(
    _In_ struct DmController*             controller,
    _In_ const struct FdtControllerNodes* nodes)
{
    return DmControllerSwitchesRegister(&controller->PowerDomains, nodes->PowerDomainNode);
}

oserr_t
DmControllerPowerDomainsUnregister(
    _In_ struct DmController* controller)
{
    return DmControllerSwitchesUnregister(&controller->PowerDomains);
}
