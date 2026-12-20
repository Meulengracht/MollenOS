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
 * Holds RP1 children back from their drivers until every dependency of their
 * plan has an owner, as the platform bus does for its devices
 * (bus/platform/lifecycle/waiting.c), and the Ethernet MAC also until the
 * GPIO controller of its PHY reset line works.
 *
 * Only the UARTs and the Ethernet MAC have a plan. Their clocks get an owner
 * when the rp1 driver (modules/platform/rp1) enables the clock block as a
 * clock controller, and their pin states when it enables the GPIO block as a
 * pin controller. The MAC also waits for the GPIO controller of its PHY
 * reset line, which on the bundled trees is the same GPIO block. Until then
 * a UART or the MAC is published but not matched with a driver, which would
 * only fail its DevicePrepare or its first PHY reset. Rp1BusPublish decides
 * whether a child waits (publish.c). After each successful controller enable
 * on this bus or on another one, Rp1WaitingRelease checks the waiting
 * children and binds the ones that now have everything, from a separate job.
 * A child whose owner never appears stays published and unbound for the life
 * of deviced.
 */

#include <ddk/utils.h>

#include <dependency/consumer/consumer.h>
#include <dependency/owners.h>

#include <bus/rp1/bus.h>
#include <bus/rp1/child.h>
#include <bus/rp1/waiting.h>

int
Rp1WaitingCheck(
    _In_ struct Rp1Child*  child,
    _In_ enum DmWaitingLog log)
{
    // The plan first, so a single log line names a missing owner of the plan
    // before the reset line.
    if (DmConsumerWaitingCheck(&child->Consumer, log)) {
        return 1;
    }

    // Only the MAC has a PHY, so only its node is read as an Ethernet
    // description.
    if (!Rp1ChildIsEthernet(child)) {
        return 0;
    }
    return DmPhyResetWaits(&child->Consumer, log);
}

void
Rp1WaitingRelease(
    _In_ struct Rp1Bus* bus)
{
    struct Rp1Child* child;
    oserr_t          status;

    for (child = bus->Children; child != NULL; child = child->Next) {
        if (child->Binding != Rp1ChildBindingWaiting || Rp1WaitingCheck(child, DmWaitingLogNone)) {
            continue;
        }

        // A child that is still being published has no ID yet. Its publisher
        // sees the cleared state and lets the group bind it.
        if (child->DeviceId == UUID_INVALID) {
            child->Binding = Rp1ChildBindingAllowed;
            continue;
        }

        // The job gets the device ID, because the bus and its children may
        // be removed before the job runs. Without the job the child keeps
        // waiting, and the next release tries again.
        status = DmWaitingBindDevice(child->DeviceId, "RP1", child->Firmware.Name);
        if (status != OS_EOK) {
            continue;
        }

        child->Binding = Rp1ChildBindingAllowed;
    }
}

void
Rp1WaitingReleaseCallback(
    _In_ void* context)
{
    struct Rp1Bus* bus = context;

    usched_mtx_lock(&bus->Lock);
    if (!Rp1BusIsShuttingDown(bus)) {
        DmDependencyLock();
        Rp1WaitingRelease(bus);
        DmDependencyUnlock();
    }
    usched_mtx_unlock(&bus->Lock);
}
