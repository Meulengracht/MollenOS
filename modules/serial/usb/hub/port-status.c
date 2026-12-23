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
 * Reads the status and change words of a hub port. A USB 2 hub and a
 * SuperSpeed hub lay these words out differently, and every other part of
 * the driver asks the functions here in place of looking at the bits. The
 * code makes no request to the hub.
 */

#include "hub.h"

void
HubPortStateDecode(
        _In_  enum HubKind         kind,
        _In_  uint16_t             status,
        _Out_ struct HubPortState* state)
{
    // Connected, enabled, over-current and reset are the same bits on both
    // kinds of hub.
    *state = (struct HubPortState) {
        .Connected = (status & HUB_PORT_STATUS_CONNECTED) != 0,
        .Enabled = (status & HUB_PORT_STATUS_ENABLED) != 0,
        .Resetting = (status & HUB_PORT_STATUS_RESET) != 0,
        .OverCurrent = (status & HUB_PORT_STATUS_OVERCURRENT) != 0,
        .Speed = USBSPEED_FULL,
        .Link = HUB_LINK_U0
    };

    if (kind == HUB_KIND_SUPERSPEED) {
        // Only SuperSpeed devices appear behind a SuperSpeed hub. The speed
        // bits tell 5 Gbit/s from faster links, which are run as SuperSpeed.
        state->Powered = (status & HUB_SS_PORT_STATUS_POWER) != 0;
        state->Speed   = USBSPEED_SUPER;
        state->Link    = (enum HubLinkState)HUB_SS_PORT_STATUS_LINK_STATE(status);
        return;
    }

    state->Powered = (status & HUB_PORT_STATUS_POWER) != 0;
    if (status & HUB_PORT_STATUS_LOWSPEED) {
        state->Speed = USBSPEED_LOW;
    } else if (status & HUB_PORT_STATUS_HIGHSPEED) {
        state->Speed = USBSPEED_HIGH;
    }
}

bool
HubPortNeedsWarmReset(
        _In_ enum HubKind               kind,
        _In_ const struct HubPortState* state)
{
    if (kind != HUB_KIND_SUPERSPEED) {
        return false;
    }
    return state->Link == HUB_LINK_SS_INACTIVE || state->Link == HUB_LINK_COMPLIANCE;
}

unsigned int
HubPortChangesToClear(
        _In_  enum HubKind kind,
        _In_  uint16_t     change,
        _Out_ uint8_t*     features)
{
    unsigned int count = 0;

    if (change & HUB_PORT_CHANGE_RESET) {
        features[count++] = HUB_FEATURE_C_PORT_RESET;
    }

    if (kind == HUB_KIND_SUPERSPEED) {
        if (change & HUB_SS_PORT_CHANGE_BH_RESET) {
            features[count++] = HUB_FEATURE_C_BH_PORT_RESET;
        }
        if (change & HUB_SS_PORT_CHANGE_LINK_STATE) {
            features[count++] = HUB_FEATURE_C_PORT_LINK_STATE;
        }
        if (change & HUB_SS_PORT_CHANGE_CONFIG_ERROR) {
            features[count++] = HUB_FEATURE_C_PORT_CONFIG_ERROR;
        }
        return count;
    }

    // A USB 2 port also reports that it was disabled after an error and that
    // a resume has finished.
    if (change & HUB_PORT_CHANGE_DISABLE) {
        features[count++] = HUB_FEATURE_C_PORT_ENABLE;
    }
    if (change & HUB_PORT_CHANGE_SUSPEND) {
        features[count++] = HUB_FEATURE_C_PORT_SUSPEND;
    }
    return count;
}
