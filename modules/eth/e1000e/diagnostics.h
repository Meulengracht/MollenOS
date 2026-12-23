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
 * Diagnostics for images built with VALI_ETHERNET_DIAGNOSTICS: the causes of
 * the first interrupts, and a summary of the link and the rings every few
 * seconds. Without that option everything here compiles to nothing.
 */

#ifndef __E1000E_DIAGNOSTICS_H__
#define __E1000E_DIAGNOSTICS_H__

#include <os/osdefs.h>
#include <stdint.h>

#include "../common/diagnostics.h"

DECL_STRUCT(E1000eController);

// Number of interrupts written to the log. Later ones are only counted, so a
// busy link does not fill the log.
#define E1000E_LOGGED_INTERRUPTS 8U

// Time between two summaries.
#define E1000E_SUMMARY_INTERVAL_MS 5000U

/**
 * @brief Diagnostic totals, protected by the adapter lock. Interrupts counts
 * the passes that found an interrupt of the fast handler. NextSummary is the
 * monotonic time in milliseconds (DDKGetTimeMs) of the next summary.
 */
typedef struct E1000eDiagnostics {
    uint64_t Interrupts;
    uint64_t NextSummary;
} E1000eDiagnostics_t;

#ifdef VALI_ETHERNET_DIAGNOSTICS
/**
 * @brief Count an interrupt. The first E1000E_LOGGED_INTERRUPTS are logged.
 * @param controller State protected by the adapter lock.
 * @param causes E1000E_ICR_* bits the fast handler recorded.
 */
__EXTERN void
E1000eLogInterrupt(
    _InOut_ E1000eController_t* controller,
    _In_    uint32_t            causes);

/**
 * @brief Log the link, the ring positions and the interrupt total, at most
 * once every E1000E_SUMMARY_INTERVAL_MS.
 * @param controller Ready controller, protected by the adapter lock.
 */
__EXTERN void
E1000eLogSummary(
    _InOut_ E1000eController_t* controller);
#else
// Arguments are not evaluated when diagnostics are disabled.
#define E1000eLogInterrupt(controller, causes) ((void)0)
#define E1000eLogSummary(controller)           ((void)0)
#endif

#endif //!__E1000E_DIAGNOSTICS_H__
