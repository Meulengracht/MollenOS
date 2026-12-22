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
 * RP1 children that wait for a dependency owner before they are given to a
 * driver. See waiting.c. For the files in bus/rp1 only.
 */

#ifndef __DEVICED_RP1_WAITING_H__
#define __DEVICED_RP1_WAITING_H__

#include <dependency/consumer/consumer.h>
#include <os/osdefs.h>

struct Rp1Bus;
struct Rp1Child;

/**
 * @brief Hand the waiting children of a bus to their drivers once nothing is
 * missing. Queues a job per child that enables driver binding, then sets the
 * child's Binding to Rp1ChildBindingAllowed. Binding cannot run here, because
 * the caller holds the bus lock and the dependency lock. Binding takes the
 * DMA and registry locks and may start the driver. A child whose job could
 * not be queued keeps waiting, and the next call tries again.
 * Needs the dependency lock as well as the bus lock.
 *
 * @param bus Bus whose waiting children are checked.
 */
void
Rp1WaitingRelease(
    _In_ struct Rp1Bus* bus);

/**
 * @brief Lock bus->Lock and the dependency lock, then call
 * Rp1WaitingRelease. Skips a bus that is shutting down. Used as the
 * cross-bus listener callback of the bus and as the ReleaseWaiting entry of
 * its request rules, after a controller enable of one of its own children.
 * Takes both locks itself, so the caller holds neither.
 */
void
Rp1WaitingReleaseCallback(
    _In_ void* context);

#endif //!__DEVICED_RP1_WAITING_H__
