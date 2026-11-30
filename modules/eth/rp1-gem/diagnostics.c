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
 * Optional GEM diagnostics. See diagnostics.h.
 */

#include <ddk/time.h>

#include "rp1-gem.h"

#ifdef VALI_ETHERNET_DIAGNOSTICS
void
Rp1GemLogInterrupt(
    _In_ Rp1GemController_t* controller,
    _In_ uint32_t            causes)
{
    uint64_t count;

    count = ++controller->Diagnostics.Interrupts;
    if (count <= RP1_GEM_LOGGED_INTERRUPTS) {
        ETHERNET_LOG("RP1 GEM interrupt: count=%llu causes=0x%08x", (unsigned long long)count, causes);
    }
}

void
Rp1GemLogProgress(
    _In_ Rp1GemController_t* controller)
{
    Rp1GemDiagnostics_t* diagnostics = &controller->Diagnostics;
    uint64_t             now;

    now = DDKGetTimeMs(OSTimeSource_MONOTONIC);
    if (now < diagnostics->NextReport) {
        return;
    }
    diagnostics->NextReport = now + RP1_GEM_PROGRESS_INTERVAL_MS;
    ETHERNET_LOG("RP1 GEM progress: carrier=%u speed=%u queues=%u TX=%u/%u RX=%u posted=%u "
        "TBQP=0x%08x NCR=0x%08x interrupts=%llu",
        controller->Link.Applied.Carrier, controller->Link.Applied.Speed, controller->Queues.State,
        controller->Queues.Transmit.Producer, controller->Queues.Transmit.Consumer,
        controller->Queues.Receive.Consumer, controller->Queues.Receive.PostedSlots.Count,
        Rp1GemRegisterRead(&controller->Registers, RP1_GEM_TBQP),
        Rp1GemRegisterRead(&controller->Registers, RP1_GEM_NCR),
        (unsigned long long)diagnostics->Interrupts);
}
#endif
