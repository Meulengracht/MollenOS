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
 * Diagnostics for test images. See diagnostics.h.
 */

#include <ddk/time.h>
#include <ddk/utils.h>
#include <inttypes.h>

#include "e1000e.h"

#ifdef VALI_ETHERNET_DIAGNOSTICS
void
E1000eLogInterrupt(
    _InOut_ E1000eController_t* controller,
    _In_    uint32_t            causes)
{
    controller->Diagnostics.Interrupts++;
    if (controller->Diagnostics.Interrupts <= E1000E_LOGGED_INTERRUPTS) {
        NOTICE("e1000e %u: interrupt %" PRIu64 ", causes=0x%08x", controller->Device->Base.Id,
            controller->Diagnostics.Interrupts, causes);
    }
}

void
E1000eLogSummary(
    _InOut_ E1000eController_t* controller)
{
    const E1000eQueues_t* queues = &controller->Queues;
    uint64_t              now = DDKGetTimeMs(OSTimeSource_MONOTONIC);

    if (now < controller->Diagnostics.NextSummary) {
        return;
    }
    controller->Diagnostics.NextSummary = now + E1000E_SUMMARY_INTERVAL_MS;
    NOTICE("e1000e %u: link %s, TX producer=%u consumer=%u TDH=%u TDT=%u, RX producer=%u consumer=%u RDH=%u RDT=%u, "
        "%" PRIu64 " interrupts",
        controller->Device->Base.Id, E1000eLinkIsUp(controller) ? "up" : "down",
        queues->Transmit.Producer, queues->Transmit.Consumer,
        E1000eRegisterRead(&controller->Registers, E1000E_TDH),
        E1000eRegisterRead(&controller->Registers, E1000E_TDT),
        queues->Receive.Producer, queues->Receive.Consumer,
        E1000eRegisterRead(&controller->Registers, E1000E_RDH),
        E1000eRegisterRead(&controller->Registers, E1000E_RDT),
        controller->Diagnostics.Interrupts);
}
#endif
