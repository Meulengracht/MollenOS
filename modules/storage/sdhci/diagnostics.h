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
 * SDHCI engine, diagnostics of a failed request. When a request fails,
 * request.c reads the registers that describe the failure before the line
 * reset changes them (SDHCIDiagnosticsCapture), resets the lines
 * (SDHCIBusResetLines in bus.h), and then logs one record with the result of
 * that reset (SDHCIDiagnosticsReport). Identical errors in a row are logged
 * once per run, so a card that keeps failing the same command does not fill
 * the log. Payload data is never logged.
 *
 * Threading: worker only.
 */

#ifndef __SDHCI_DIAGNOSTICS_H__
#define __SDHCI_DIAGNOSTICS_H__

#include <os/osdefs.h>
#include "types.h"

// After this many identical errors in a row, the next one is logged again
// with the count. A card that keeps failing the same command would otherwise
// fill the log.
#define SDHCI_ERROR_LOG_REPEAT_LIMIT 100U

/**
 * @brief Last error that was logged, to rate-limit identical ones.
 */
typedef struct SDHCIErrorLog {
    uint8_t  Opcode;
    oserr_t  Status;
    uint32_t TransportErrors;
    // Identical errors since the last one that was logged.
    uint32_t Repeats;
} SDHCIErrorLog_t;

/**
 * @brief Register values of one failed request, read by
 * SDHCIDiagnosticsCapture before the line reset changes them, and logged by
 * SDHCIDiagnosticsReport after it.
 *
 * Wanted is false for a request that gets no record: one stopped on request
 * or one that ended with the card's removal. request.c has logged those.
 */
typedef struct SDHCIDiagnostics {
    bool     Wanted;
    uint32_t PresentState;
    uint16_t AutoCommandStatus;
    uint8_t  AdmaErrorStatus;
    uint64_t AdmaAddress;
    // Table entry at AdmaAddress, or -1 when the address is outside the
    // table. With ADMA state ST_FDS it is the faulty entry, with ST_TFR and
    // ST_STOP the entry after it (see SDHCI_ADMA_ERROR_STATUS in registers.h).
    int      AdmaEntry;
    // Host control 2, read only for a tuning request. Zero otherwise.
    uint16_t HostControl2;
} SDHCIDiagnostics_t;

/**
 * @brief Read the registers that describe the failed request, before
 * recovery changes any of them. Only registers are read, never the data
 * buffer.
 *
 * @param controller Controller with an accepted request whose Result holds
 *                   the failure.
 * @param diagnostics Receives the register values, see SDHCIDiagnostics_t.
 */
__EXTERN void
SDHCIDiagnosticsCapture(
    _In_  SDHCIController_t*  controller,
    _Out_ SDHCIDiagnostics_t* diagnostics);

/**
 * @brief Log the record of the failed request, once the line reset has
 * shown whether the hardware stopped.
 *
 * The record holds the controller identity, opcode, argument, direction,
 * block count, result status and transport bits, the interrupt status seen,
 * and the registers from SDHCIDiagnosticsCapture: present state, Auto CMD
 * status, ADMA error state, the ADMA address register and the descriptor
 * index found with SDHCIAdmaTableFindEntry. Payload data is never logged.
 *
 * A command the card did not answer at all is a TRACE line, not an error.
 * That is Status OS_ETIMEOUT with only SD_TRANSPORT_COMMAND_TIMEOUT in the
 * transport bits, and stopProven set. An empty slot without a card detect
 * line gets such answers on every probe, and the card layer logs the cases
 * where the missing answer is a failure, with its own context.
 *
 * Every other failure is logged as two ERROR lines, because the system log
 * keeps at most 128 characters of a line. The first holds the opcode,
 * argument, direction, block count, status, transport bits, stop status and
 * repeat count. The second holds the opcode again, the interrupt status seen
 * and the registers. For a tuning request the second line holds present
 * state, host control 2 and the number of tuning blocks that arrived, in
 * place of the Auto CMD and ADMA registers. A run of identical errors (same
 * opcode, status and transport bits) is logged once, then again every
 * SDHCI_ERROR_LOG_REPEAT_LIMIT errors with the count. TRACE lines do not take
 * part in that count.
 *
 * @param controller Controller with an accepted request.
 * @param diagnostics Values from SDHCIDiagnosticsCapture for this request.
 * @param stopProven True when the line reset finished and no transfer is
 *                   active, the stop proof of HardwareStopped.
 */
__EXTERN void
SDHCIDiagnosticsReport(
    _In_ SDHCIController_t*        controller,
    _In_ const SDHCIDiagnostics_t* diagnostics,
    _In_ bool                      stopProven);

#endif //!__SDHCI_DIAGNOSTICS_H__
