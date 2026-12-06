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
 * SDHCI engine, the register steps of sampling clock tuning. At timings such
 * as MMC HS200 and SD SDR104 the host cannot sample the DAT lines at a fixed
 * point, so it looks for a working point while the card sends it known
 * blocks. The procedure is the one of the SD Host Controller Simplified
 * Specification 3.00 ("Sampling Clock Tuning") and of Linux's
 * __sdhci_execute_tuning. It is the same for both kinds of device, only the
 * tuning command and its block differ:
 *
 *   MMC device, HS200              CMD21, 128 bytes on eight lines or 64
 *                                  bytes on four
 *   SD card, SDR104, SDR50, DDR50  CMD19, 64 bytes on four lines
 *
 * The card layer picks the command and the block size (SDDataTuning in
 * ../sd/host.h). request.c checks them against the kind of device in the
 * bus settings. Linux's sdhci_send_tuning makes the same choice: 128 bytes
 * only for CMD21 on eight lines, 64 bytes otherwise.
 *
 * request.c runs one tuning request (SDDataTuning in ../sd/host.h) as one
 * run of the procedure, and calls these steps:
 *
 *   SDHCITuningBegin   Before the first tuning command: set Execute Tuning
 *                      in host control 2 and limit the interrupt enables to
 *                      the tuning bit (Linux's sdhci_start_tuning).
 *   (request.c)        Send one tuning command and wait for Buffer Read
 *                      Ready, which says the host has received the block.
 *                      Before the next CMD19, wait SDHCI_TUNING_PAUSE_US.
 *   SDHCITuningCheck   After each block: read host control 2 and say
 *                      whether the host wants another block, has found its
 *                      sampling point, or has found none.
 *   SDHCITuningEnd     After success: restore the interrupt enables (Linux's
 *                      sdhci_end_tuning). Sampling Clock Select stays set.
 *   SDHCITuningAbort   After any failure: clear both tuning bits, so the
 *                      host samples at its fixed point again (Linux's
 *                      sdhci_reset_tuning), then restore the interrupt
 *                      enables.
 *
 * Both endings then look for a card change that the host could not latch
 * while the enables were limited (SDHCICardDetectRecheck in event.h).
 * request.c keeps the waits, the deadlines and the recovery: a block that
 * did not arrive gets the engine's usual line reset, and CMD12 after CMD21
 * only, as Linux's sdhci_abort_tuning does.
 *
 * Threading: worker only.
 */

#ifndef __SDHCI_TUNING_H__
#define __SDHCI_TUNING_H__

#include <os/osdefs.h>
#include "types.h"

// The tuning commands. CMD21 SEND_TUNING_BLOCK of an MMC device at HS200,
// and CMD19 SEND_TUNING_BLOCK of an SD card at an SD UHS timing. Linux names
// them MMC_SEND_TUNING_BLOCK_HS200 and MMC_SEND_TUNING_BLOCK.
#define SDHCI_TUNING_OPCODE_MMC       21U
#define SDHCI_TUNING_OPCODE_SD        19U
// Size of one tuning block in bytes: 64 on four lines, which both kinds use,
// and 128 on eight lines, which only MMC has.
#define SDHCI_TUNING_BLOCK_SIZE_4BIT  64U
#define SDHCI_TUNING_BLOCK_SIZE_8BIT  128U

// Most tuning commands in one run. A host that still has Execute Tuning set
// after this many has failed to tune. Linux uses the same number
// (MAX_TUNING_LOOP in drivers/mmc/host/sdhci.c).
#define SDHCI_TUNING_COMMAND_LIMIT    40U
// Longest wait for the block of one tuning command, in microseconds, counted
// from the command write. Linux waits 50 ms too (sdhci_send_tuning). A
// tuning block of 64 or 128 bytes arrives within microseconds.
#define SDHCI_TUNING_BLOCK_TIMEOUT_US 50000U
// Pause in microseconds between a CMD19 tuning block that arrived and the
// next CMD19, when the host wants another block. Linux's
// sdhci_execute_tuning sets host->tuning_delay to 1 ms for CMD19 and 0 for
// CMD21, and __sdhci_execute_tuning waits that long between two commands,
// with the comment "Spec does not require a delay between tuning cycles".
// CMD21 runs back to back. 40 commands with 39 pauses take 39 ms more,
// well inside the 2 s the card layer gives the whole tuning.
#define SDHCI_TUNING_PAUSE_US         1000U

/**
 * Whether the tuning bits and the interrupt enables of a tuning are in use.
 */
enum SDHCITuningState {
    // No tuning runs. The engine has not set Execute Tuning, and the
    // interrupt enables hold their normal values.
    SDHCITuningIdle,
    // SDHCITuningBegin has started. Execute Tuning may be set and the
    // enables may be limited, also when the begin failed half way, so
    // SDHCITuningEnd or SDHCITuningAbort must run.
    SDHCITuningRunning
};

/**
 * What the host wants after a tuning block, from SDHCITuningCheck.
 */
enum SDHCITuningProgress {
    // Execute Tuning is still set: send the next tuning command.
    SDHCITuningNextBlock,
    // Execute Tuning is clear and Sampling Clock Select is set: the host has
    // found its sampling point.
    SDHCITuningTuned,
    // Execute Tuning is clear without Sampling Clock Select, or it is still
    // set after SDHCI_TUNING_COMMAND_LIMIT blocks: no sampling point works.
    SDHCITuningNoSamplingPoint
};

/**
 * @brief The tuning of the request that runs. Part of SDHCIRequestState_t,
 * changed only by the functions in this header.
 */
typedef struct SDHCITuning {
    enum SDHCITuningState State;
    // Tuning blocks that have arrived in this run, one per tuning command.
    uint32_t              BlockCount;
} SDHCITuning_t;

/**
 * @brief Start a run of the tuning procedure. Call it before the first
 * tuning command is written.
 *
 * Sets State to SDHCITuningRunning and BlockCount to zero first, so
 * SDHCITuningAbort also undoes a begin that fails half way. Then sets
 * Execute Tuning in host control 2, with a read-modify-write that keeps the
 * 1.8 V enable bit and the bus speed mode SetBus wrote, and limits the
 * interrupt enables (SDHCIInterruptLimitToTuning in interrupt.h).
 *
 * @param controller Controller whose request is a tuning request.
 * @return OS_EOK, or the error of a register write (logged by the access
 *         functions).
 */
__EXTERN oserr_t
SDHCITuningBegin(
    _In_ SDHCIController_t* controller);

/**
 * @brief Count a tuning block that arrived, and read what the host wants
 * next from host control 2.
 *
 * Logs one WARNING with the block count and host control 2 when it returns
 * SDHCITuningNoSamplingPoint.
 *
 * @param controller Controller whose tuning runs.
 * @return The next step, see enum SDHCITuningProgress.
 */
__EXTERN enum SDHCITuningProgress
SDHCITuningCheck(
    _In_ SDHCIController_t* controller);

/**
 * @brief End a tuning that found its sampling point.
 *
 * Sets State to SDHCITuningIdle, restores the interrupt enables
 * (SDHCIInterruptEndTuning) and looks for a missed card change
 * (SDHCICardDetectRecheck). Host control 2 is not written: Sampling Clock
 * Select stays set until the next SetBus or full reset.
 *
 * @param controller Controller whose tuning runs.
 * @return OS_EOK, or the error of a register write. A failure leaves the
 *         interrupt enables unknown, so it marks the controller failed
 *         (SDHCIEventMarkFailed) until a full reset restores them.
 */
__EXTERN oserr_t
SDHCITuningEnd(
    _In_ SDHCIController_t* controller);

/**
 * @brief End a tuning that failed or was stopped. Does nothing while State
 * is SDHCITuningIdle.
 *
 * Sets State to SDHCITuningIdle, clears Execute Tuning and Sampling Clock
 * Select in host control 2 with a read-modify-write, so the host samples at
 * its fixed point again, restores the interrupt enables
 * (SDHCIInterruptEndTuning) and looks for a missed card change
 * (SDHCICardDetectRecheck).
 *
 * @param controller Controller whose tuning runs.
 * @return OS_EOK, or the error of a register write. A failure leaves the
 *         tuning bits or the interrupt enables unknown, so it marks the
 *         controller failed (SDHCIEventMarkFailed) until a full reset clears
 *         and restores them.
 */
__EXTERN oserr_t
SDHCITuningAbort(
    _In_ SDHCIController_t* controller);

#endif //!__SDHCI_TUNING_H__
