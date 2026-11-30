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
 * PHY link reads and the GEM speed and duplex settings. See link.h.
 */

#include <ddk/utils.h>
#include <string.h>

#include "rp1-gem.h"

/**
 * Write the speed and duplex bits of NCFGR and check that they read back.
 */
static oserr_t
__WriteMode(
    _In_ Rp1GemController_t* controller,
    _In_ uint32_t            mode)
{
    uint32_t config;
    oserr_t  status;

    config = Rp1GemRegisterRead(&controller->Registers, RP1_GEM_NCFGR);
    config = (config & ~RP1_GEM_NCFGR_LINK_MODE) | mode;
    status = Rp1GemRegisterWrite(&controller->Registers, RP1_GEM_NCFGR, config);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: writing the link mode 0x%08x failed: %u", controller->Device->Id, config, status);
        return status;
    }

    // The read back also makes sure the posted write has reached the GEM.
    if (Rp1GemRegisterRead(&controller->Registers, RP1_GEM_NCFGR) != config) {
        ERROR("RP1 GEM %u: NCFGR does not read back as 0x%08x", controller->Device->Id, config);
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

oserr_t
Rp1GemLinkApply(
    _In_ Rp1GemController_t*   controller,
    _In_ const struct PhyLink* link)
{
    enum Rp1GemQueueState state = controller->Queues.State;
    uint32_t              mode = 0;
    oserr_t               status;

    // Without a link the GEM has nothing to send to or receive from. Running
    // queues are paused, as the Linux driver does on link down. The next link
    // up writes the mode the PHY then reports.
    if (!link->Carrier) {
        if (state == RP1_GEM_QUEUES_RUNNING) {
            status = Rp1GemQueuesPause(controller);
            if (status != OS_EOK) {
                return status;
            }
        }
        ETHERNET_LOG("RP1 GEM link: down");
        controller->Link.Applied = *link;
        return OS_EOK;
    }

    // PhyLink.Speed is in Mbit/s. 10 Mbit/s is the mode with no speed bit set.
    if (link->Speed == 1000) {
        mode |= RP1_GEM_NCFGR_GBE;
    } else if (link->Speed == 100) {
        mode |= RP1_GEM_NCFGR_SPD;
    } else if (link->Speed != 10) {
        ERROR("RP1 GEM %u: link speed %u Mbit/s is not supported", controller->Device->Id, link->Speed);
        return OS_ENOTSUPPORTED;
    }
    if (link->FullDuplex) {
        mode |= RP1_GEM_NCFGR_FD;
    }

    // The mode only changes while the transmitter and receiver are off, as
    // in the Linux driver. A link that comes back with another mode before a
    // down link was seen pauses the queues first.
    if (state == RP1_GEM_QUEUES_RUNNING) {
        status = Rp1GemQueuesPause(controller);
        if (status != OS_EOK) {
            return status;
        }
    }

    status = __WriteMode(controller, mode);
    if (status != OS_EOK) {
        return status;
    }

    // Started queues come back on with the link. Stopped queues wait for start.
    if (state != RP1_GEM_QUEUES_STOPPED) {
        status = Rp1GemQueuesResume(&controller->Adapter);
        if (status != OS_EOK) {
            return status;
        }
    }

    ETHERNET_LOG("RP1 GEM link: up speed=%u duplex=%s queues=%u",
        link->Speed, link->FullDuplex ? "full" : "half", controller->Queues.State);
    controller->Link.Applied = *link;
    return OS_EOK;
}

oserr_t
Rp1GemLinkReadPhy(
    _In_  Rp1GemController_t* controller,
    _Out_ struct PhyLink*     link)
{
    oserr_t status;

    status = PhyReadLink(&controller->Phy, link);
    if (status == OS_EOK) {
        if (controller->Link.ReadFailures != 0) {
            WARNING("RP1 GEM %u: the PHY link can be read again after %u failed reads",
                controller->Device->Id, controller->Link.ReadFailures);
        }
        controller->Link.ReadFailures = 0;
        return OS_EOK;
    }

    // PhyReadLink already clears the link on failure. Clear it here too, so
    // the caller never sees a partial result.
    memset(link, 0, sizeof(*link));
    if (controller->Link.ReadFailures < UINT32_MAX) {
        controller->Link.ReadFailures++;
    }

    if (controller->Link.ReadFailures < RP1_GEM_LINK_READ_FAILURE_LIMIT) {
        WARNING("RP1 GEM %u: reading the PHY link failed (%u), failure %u of %u, reporting the link as down",
            controller->Device->Id, status, controller->Link.ReadFailures, RP1_GEM_LINK_READ_FAILURE_LIMIT);
        return OS_EOK;
    }

    // Log the limit once. Later failures repeat the same error.
    if (controller->Link.ReadFailures == RP1_GEM_LINK_READ_FAILURE_LIMIT) {
        ERROR("RP1 GEM %u: reading the PHY link failed %u times in a row (%u), reading it every %u ms from now on",
            controller->Device->Id, RP1_GEM_LINK_READ_FAILURE_LIMIT, status, RP1_GEM_LINK_POLL_FAILED_INTERVAL_MS);
    }
    return status;
}

uint32_t
Rp1GemLinkPollInterval(
    _In_ const Rp1GemController_t* controller)
{
    return controller->Link.ReadFailures >= RP1_GEM_LINK_READ_FAILURE_LIMIT ?
        RP1_GEM_LINK_POLL_FAILED_INTERVAL_MS : RP1_GEM_LINK_POLL_INTERVAL_MS;
}

oserr_t
Rp1GemLinkRead(
    _In_  EthernetDevice_t* device,
    _Out_ struct PhyLink*   link)
{
    Rp1GemController_t* controller = device->Controller;
    oserr_t             status;

    status = Rp1GemLinkReadPhy(controller, link);
    if (status != OS_EOK) {
        return status;
    }

    // A failed read that is still within the limit reports a down link, but
    // it says nothing about the cable. Leave the GEM as it is.
    if (controller->Link.ReadFailures != 0) {
        return OS_EOK;
    }

    if (memcmp(link, &controller->Link.Applied, sizeof(*link))) {
        status = Rp1GemLinkApply(controller, link);
        if (status != OS_EOK) {
            memset(link, 0, sizeof(*link));
            return status;
        }
    }
    return OS_EOK;
}
