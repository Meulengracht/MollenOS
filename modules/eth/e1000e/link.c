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
 * PHY setup, link reads and link changes. See link.h.
 */

#include <ddk/utils.h>
#include <string.h>

#include "e1000e.h"

oserr_t
E1000eLinkStartPhy(
    _InOut_ E1000eController_t* controller)
{
    const E1000eFamily_t* family = controller->Family;
    uuid_t                deviceId = controller->Device->Base.Id;
    oserr_t               status;

    // The PHY needs no delays set up, as it sits next to the MAC or inside the
    // chip. GMII is the mode that says so and allows 1000 Mbit/s. There is no
    // speed limit.
    PhyConfiguration_t configuration = {
        .Mode = EthernetPhyModeGmii,
        .Address = family->PhyAddress,
        .MaxSpeed = 0,
        .ResetMode = family->PhyResetMode
    };

    status = MdioInitialize(
        &controller->Bus,
        family->PhyOperations,
        controller,
        family->PhyAddress
    );
    if (status != OS_EOK) {
        ERROR("e1000e %u: PHY address %u is not a valid MDIO address: %u", deviceId, family->PhyAddress, status);
        return status;
    }

    status = PhyInitialize(
        &controller->Phy,
        &controller->Bus,
        &configuration
    );
    if (status != OS_EOK) {
        ERROR("e1000e %u: setting up the PHY at address %u failed: %u", deviceId, family->PhyAddress, status);
        return status;
    }

    NOTICE("e1000e %u: PHY 0x%08x at address %u", deviceId, controller->Phy.Id, family->PhyAddress);
    if ((controller->Phy.Id & family->PhyIdMask) != family->PhyId) {
        WARNING("e1000e %u: the PHY is not the expected 0x%08x, using it with the standard registers only",
            deviceId, family->PhyId);
    }
    return OS_EOK;
}

void
E1000eLinkForget(
    _InOut_ E1000eController_t* controller)
{
    if (controller->Link.State != E1000E_LINK_LOST) {
        controller->Link.State = E1000E_LINK_UNREAD;
        controller->Link.NextPoll = 0;
    }
}

oserr_t
E1000eLinkRead(
    _In_  E1000eController_t* controller,
    _Out_ struct PhyLink*     link)
{
    uint32_t value;

    memset(link, 0, sizeof(*link));
    value = E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
    if (value == E1000E_ALL_BITS) {
        return OS_EDEVFAULT;
    }

    // Speed and duplex say nothing while the link is down.
    if (!(value & E1000E_STATUS_LU)) {
        return OS_EOK;
    }

    // Both field values with the 1000 Mbit/s bit set mean 1000 Mbit/s, so
    // that bit is checked first.
    if (value & E1000E_STATUS_SPEED_1000) {
        link->Speed = 1000;
    } else if (value & E1000E_STATUS_SPEED_100) {
        link->Speed = 100;
    } else {
        link->Speed = 10;
    }
    link->FullDuplex = (value & E1000E_STATUS_FD) != 0;
    link->Carrier = 1;
    return OS_EOK;
}

oserr_t
E1000eLinkUpdate(
    _In_  EthernetDevice_t* device,
    _Out_ struct PhyLink*   link)
{
    E1000eController_t*  controller = device->Controller;
    E1000eLink_t*        state = &controller->Link;
    enum E1000eLinkState previous = state->State;
    uuid_t               deviceId = controller->Device->Base.Id;
    oserr_t              status;

    status = E1000eLinkRead(controller, link);
    if (status != OS_EOK) {
        // Later failures repeat the same error, so only the first is logged.
        if (previous != E1000E_LINK_LOST) {
            ERROR("e1000e %u: the card stopped answering register reads (%u), reading it every %u ms from now on",
                deviceId, status, E1000E_LINK_POLL_LOST_INTERVAL_MS);
        }
        state->State = E1000E_LINK_LOST;
        return status;
    }

    if (previous == E1000E_LINK_LOST) {
        WARNING("e1000e %u: the card answers register reads again", deviceId);
    } else if (previous == E1000E_LINK_KNOWN && !memcmp(link, &state->Current, sizeof(*link))) {
        return OS_EOK;
    }

    // With the state set to unread, the next pass handles this link again when
    // the family's step fails.
    state->State = E1000E_LINK_UNREAD;
    status = controller->Family->LinkChanged(controller, link);
    if (status != OS_EOK) {
        ERROR("e1000e %u: handling the link change failed (%u), trying again", deviceId, status);
        return status;
    }
    state->Current = *link;
    state->State = E1000E_LINK_KNOWN;

    if (link->Carrier) {
        NOTICE("e1000e %u: link up at %u Mbit/s, %s duplex", deviceId, link->Speed,
            link->FullDuplex ? "full" : "half");
    } else {
        NOTICE("e1000e %u: link down", deviceId);
    }
    return OS_EOK;
}

bool
E1000eLinkIsUp(
    _In_ const E1000eController_t* controller)
{
    return controller->Link.State == E1000E_LINK_KNOWN && controller->Link.Current.Carrier;
}

uint32_t
E1000eLinkPollInterval(
    _In_ const E1000eController_t* controller)
{
    return controller->Link.State == E1000E_LINK_LOST ?
        E1000E_LINK_POLL_LOST_INTERVAL_MS : E1000E_LINK_POLL_INTERVAL_MS;
}
