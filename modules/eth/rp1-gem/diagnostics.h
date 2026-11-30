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
 * Optional GEM diagnostics: a log of the first few interrupts and a summary
 * of the queues every few seconds. Everything here compiles to nothing
 * unless VALI_ETHERNET_DIAGNOSTICS is set.
 */

#ifndef __RP1_GEM_DIAGNOSTICS_H__
#define __RP1_GEM_DIAGNOSTICS_H__

#include <os/osdefs.h>
#include <stdint.h>

#include "../common/diagnostics.h"

DECL_STRUCT(Rp1GemController);

// Number of interrupts written to the log. Later ones are only counted, so a
// busy link cannot flood the log.
#define RP1_GEM_LOGGED_INTERRUPTS 8U

// Time between two summaries.
#define RP1_GEM_PROGRESS_INTERVAL_MS 5000U

/**
 * @brief Diagnostic totals. Interrupts counts wake-ups that carried a cause.
 * NextReport is the monotonic time in milliseconds (DDKGetTimeMs) of the
 * next summary.
 */
typedef struct Rp1GemDiagnostics {
    uint64_t Interrupts;
    uint64_t NextReport;
} Rp1GemDiagnostics_t;

#ifdef VALI_ETHERNET_DIAGNOSTICS
/**
 * @brief Count a handled interrupt. Only the first RP1_GEM_LOGGED_INTERRUPTS are logged.
 * @param controller State protected by the adapter lock.
 * @param causes RP1_GEM_INT_* bits the fast handler reported.
 */
__EXTERN void
Rp1GemLogInterrupt(
    _In_ Rp1GemController_t* controller,
    _In_ uint32_t            causes);

/**
 * @brief Log the link, the queue counters and the interrupt total, at most
 * once every RP1_GEM_PROGRESS_INTERVAL_MS.
 * @param controller Ready controller, protected by the adapter lock.
 */
__EXTERN void
Rp1GemLogProgress(
    _In_ Rp1GemController_t* controller);
#else
// Arguments are not evaluated when diagnostics are disabled.
#define Rp1GemLogInterrupt(controller, causes) ((void)0)
#define Rp1GemLogProgress(controller)          ((void)0)
#endif

#endif //!__RP1_GEM_DIAGNOSTICS_H__
