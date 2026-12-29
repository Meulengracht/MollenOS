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
 * Step sequences: a small runner for card procedures that take several
 * commands, such as card setup.
 *
 * The host never blocks. A command is submitted, and its result comes back
 * later through a completion callback on the controller worker (see the
 * execution model in host.h). Writing a procedure of fifteen commands as a
 * chain of callbacks makes it hard to read, so the procedure is written as a
 * table instead. Each row of the table is one step, and the runner walks the
 * table from the top.
 *
 * A step has a name for the log and two small functions:
 *
 * - Start runs when the step begins. It returns an SDStart_t, built with one
 *   of the SDStart* helpers. It either fills in the request for the step's
 *   command and returns SDStartSubmit(), or does its work without a command
 *   (for example a SetBus call) and returns SDStartNoCommand(), or asks for a
 *   plain wait with SDStartDelay(), or returns SDStartSkip() when the step
 *   does not apply. Two returns end the sequence with an error:
 *   SDStartFail() when the host could not do the step's work, and
 *   SDStartCheckFailed() when the host did its part but what it read shows
 *   that the card is in the wrong state, such as a data line at the wrong
 *   level.
 * - Finish runs when the submitted command has completed. It reads the result
 *   and returns an SDVerdict_t, built with one of the SDVerdict* helpers, that
 *   says what happens next: SDVerdictNext() for the next row,
 *   SDVerdictGoTo() for a named row, optionally after a delay (this is how a
 *   retry loop is written), SDVerdictEndSuccess() to end the whole sequence
 *   successfully, SDVerdictEnd() to end it early with a given outcome, or
 *   SDVerdictFail() for an error. Steps that never submit a command need no
 *   Finish.
 *
 * Each of these words has one meaning here. Finish is the second function of
 * a step. End stops the whole sequence. Done names the callback that reports
 * the outcome of the sequence (SDSequenceDoneFn).
 *
 * The runner holds the request and the work item. It submits the request,
 * uses SDHostOperations_t.Schedule for every delay, logs the step name when a
 * step fails, and calls the done callback exactly once with the outcome.
 * Running past the last row ends the sequence successfully.
 *
 * Example, a sequence of three steps that powers the card, resets it and
 * waits until the card reports ready:
 *
 *     enum { StepPower, StepReset, StepPoll };
 *
 *     static SDStart_t PowerStart(void* context, SDRequest_t* request)
 *     {
 *         // ... SetBus call, error checked ...
 *         return SDStartDelay(POWER_UP_DELAY_US);
 *     }
 *
 *     static SDStart_t ResetStart(void* context, SDRequest_t* request)
 *     {
 *         // fill in CMD0
 *         return SDStartSubmit();
 *     }
 *
 *     static SDVerdict_t ResetFinish(void* context, const SDResult_t* result)
 *     {
 *         if (result->Status != OS_EOK) {
 *             return SDVerdictFail(result->Status);
 *         }
 *         return SDVerdictNext();
 *     }
 *
 *     // PollStart fills in CMD13 the same way ResetStart fills in CMD0.
 *
 *     static SDVerdict_t PollFinish(void* context, const SDResult_t* result)
 *     {
 *         if (!CardReady(result)) {
 *             return SDVerdictGoTo(StepPoll, POLL_DELAY_US);
 *         }
 *         return SDVerdictEndSuccess();
 *     }
 *
 *     static const SDStep_t g_steps[] = {
 *         [StepPower] = { "power",  PowerStart, NULL },
 *         [StepReset] = { "reset",  ResetStart, ResetFinish },
 *         [StepPoll]  = { "status", PollStart,  PollFinish },
 *     };
 *
 * A request that ends without proof that the hardware has stopped using its
 * data buffer (SDResult_t.HardwareStopped is false) ends the sequence with
 * SDSequence_t.Failure set to SDSequenceFailureNoStopProof. The runner does
 * not call the step's Finish then. The control buffer and any mapped buffer
 * of the request must stay allocated and must not be used again until the
 * host has been reset.
 *
 * Threading: every function here runs on the controller worker, like the host
 * operations it calls. The done callback may run before SDSequenceStart or
 * SDSequenceCancel returns, for example when the first step fails at once.
 * The runner does not touch the sequence after it has called done, so the
 * callback may free or restart it.
 */

#ifndef __SD_SEQUENCE_H__
#define __SD_SEQUENCE_H__

#include "host.h"

// What a step's Start function asks the runner to do.
enum SDStartKind {
    // The request is filled in. Submit it and call Finish with its result.
    SDStartKindSubmit,
    // The step did its work without a command. Go on with the next step.
    SDStartKindNoCommand,
    // Wait DelayUs microseconds, then go on with the next step.
    SDStartKindDelay,
    // The step does not apply. Go on with the next step.
    SDStartKindSkip,
    // The host could not do the step's work. End the sequence with Status.
    SDStartKindFail,
    // The host did its part and the card is not in the state the step
    // checks for. End the sequence with Status.
    SDStartKindCheckFailed
};

/**
 * @brief Return value of a step's Start function. Build it with the
 * SDStart* helpers below instead of filling it in by hand.
 */
typedef struct SDStart {
    enum SDStartKind Kind;
    // Wait before the next step, for SDStartKindDelay.
    uint32_t         DelayUs;
    // Error, for SDStartKindFail.
    oserr_t          Status;
} SDStart_t;

// What a step's Finish function decides after its command completed.
enum SDVerdictKind {
    // Go on with the next step in the table.
    SDVerdictKindNext,
    // Go on with step Step, after DelayUs microseconds (zero for at once).
    SDVerdictKindGoTo,
    // End the sequence now with Status, without logging it as a failure.
    // Status OS_EOK is a successful end.
    SDVerdictKindEnd,
    // The step failed. Log it and end the sequence with Status.
    SDVerdictKindFail
};

/**
 * @brief Return value of a step's Finish function. Build it with the
 * SDVerdict* helpers below instead of filling it in by hand.
 */
typedef struct SDVerdict {
    enum SDVerdictKind Kind;
    // Target step, for SDVerdictKindGoTo. An index into the step table.
    unsigned int       Step;
    // Wait before the target step runs, for SDVerdictKindGoTo.
    uint32_t           DelayUs;
    // Outcome, for SDVerdictKindEnd and SDVerdictKindFail.
    oserr_t            Status;
} SDVerdict_t;

/**
 * Start function of a step.
 *
 * @param context The context given to SDSequenceStart.
 * @param request The request of this step, zeroed by the runner. Fill in
 *                every field the command needs, but not Complete,
 *                CompleteContext or Result, which belong to the runner.
 *                Leave it alone unless the step submits a command.
 */
typedef SDStart_t (*SDStepStartFn)(
    _In_ void*        context,
    _In_ SDRequest_t* request);

/**
 * Finish function of a step. Called once for each command the step's Start
 * function submitted, with the command's final result.
 *
 * @param context The context given to SDSequenceStart.
 * @param result Result of the request. Valid during the call only.
 */
typedef SDVerdict_t (*SDStepFinishFn)(
    _In_ void*             context,
    _In_ const SDResult_t* result);

/**
 * @brief One row of a step table.
 */
typedef struct SDStep {
    // Short name for the log, for example "CMD8 SEND_IF_COND".
    const char*    Name;
    // Required.
    SDStepStartFn  Start;
    // Required when Start can return SDStartSubmit(). NULL otherwise.
    SDStepFinishFn Finish;
} SDStep_t;

/**
 * Done callback of a sequence. Called exactly once for each successful
 * SDSequenceStart.
 *
 * @param context The context given to SDSequenceStart.
 * @param status OS_EOK when the sequence ran to its end or a step returned
 *               SDVerdictEndSuccess(). OS_ECANCELLED after SDSequenceCancel.
 *               Otherwise the error of the failed step, or the Status of
 *               SDVerdictEnd(). After a failed step, SDSequence_t.Failure says
 *               whether the command reached the card, and whether the
 *               hardware may still use the request's buffer.
 */
typedef void (*SDSequenceDoneFn)(
    _In_ void*   context,
    _In_ oserr_t status);

// Where a sequence failed, for an owner that must tell a failing host from a
// failing card. Read SDSequence_t.Failure in the done callback.
enum SDSequenceFailure {
    // The sequence did not fail. It ran to its end, ended with SDVerdictEnd()
    // or SDVerdictEndSuccess(), or was cancelled.
    SDSequenceFailureNone,
    // A step failed before its command reached the card. Its Start function
    // returned SDStartFail(), for example because SetBus failed, or the host
    // refused the request, or a delay could not be scheduled. A step table
    // error counts here too: a GoTo outside the table, a verdict or start
    // kind the runner does not know, or a submitting step without Finish.
    // The card had no part in it.
    SDSequenceFailureHost,
    // A command reached the card and failed. The step's Finish returned
    // SDVerdictFail(). A step without a command that found the card in the
    // wrong state (SDStartCheckFailed()) counts here too, because the card
    // is at fault.
    SDSequenceFailureCommand,
    // A request ended without proof that the hardware stopped using its
    // buffer. The status is the request's own error (OS_EUNKNOWN when it
    // reported none). The host needs a reset before the control buffer, or
    // any buffer mapped for the request, is used again.
    SDSequenceFailureNoStopProof
};

// Where the runner is in a sequence.
enum SDSequenceState {
    // Not started, or ended. The only state in which the sequence may be
    // started again.
    SDSequenceStateIdle,
    // A step function is running right now.
    SDSequenceStateRunning,
    // A request is with the host and its completion has not arrived yet.
    SDSequenceStateSubmitted,
    // A delay is scheduled on the host's worker.
    SDSequenceStateWaiting,
    // SDSequenceCancel asked the host to stop the request. The sequence ends
    // with OS_ECANCELLED when its completion arrives.
    SDSequenceStateStopping,
    // SDSequenceCancel could not remove the scheduled delay (CancelWork
    // failed with an error outside the host contract). The sequence ends
    // with OS_ECANCELLED when the delay runs.
    SDSequenceStateDelayStopping
};

/**
 * @brief A running step sequence.
 *
 * The caller provides the memory and zeroes it once before first use. Every
 * field belongs to the runner. The memory must stay valid until the done
 * callback has been called. The request inside it is what the host sees, so
 * a sequence can run only one command at a time.
 */
typedef struct SDSequence {
    // Name for the log, for example "SD setup".
    const char*            Name;
    const SDStep_t*        Steps;
    unsigned int           StepCount;
    SDHost_t*              Host;
    SDSequenceDoneFn       Done;
    void*                  Context;

    enum SDSequenceState   State;
    // Index of the step that is running, or that submitted the request.
    unsigned int           CurrentStep;
    // Index of the step that runs when the scheduled delay ends.
    unsigned int           NextStep;
    // Where the last run failed. Set before done is called, and kept until
    // the next SDSequenceStart.
    enum SDSequenceFailure Failure;
    SDRequest_t            Request;
    SDWork_t               Work;
} SDSequence_t;

/**
 * @brief Start a sequence at its first step.
 *
 * @param sequence Zeroed or ended sequence.
 * @param host Host that runs the commands and delays.
 * @param name Name of the sequence for the log. Must stay valid while it runs.
 * @param steps Step table. Every row needs a Name and a Start function. Must
 *              stay valid while the sequence runs.
 * @param stepCount Number of rows in steps.
 * @param done Called exactly once with the outcome, maybe before this
 *             function returns.
 * @param context Passed to every step function and to done.
 * @return OS_EOK when the sequence was started. done follows exactly once.
 *         OS_EINVALPARAMS for a NULL argument, an empty table or a row
 *         without Name or Start. done is not called.
 *         OS_EBUSY when the sequence is already running. done is not called.
 */
__EXTERN oserr_t
SDSequenceStart(
    _In_ SDSequence_t*    sequence,
    _In_ SDHost_t*        host,
    _In_ const char*      name,
    _In_ const SDStep_t*  steps,
    _In_ unsigned int     stepCount,
    _In_ SDSequenceDoneFn done,
    _In_ void*            context);

/**
 * @brief Cancel a running sequence.
 *
 * A pending delay is removed with CancelWork, and done is called with
 * OS_ECANCELLED before this function returns. A request that is with the host
 * is stopped with SDHostOperations_t.Stop, and done follows with
 * OS_ECANCELLED once its completion has arrived. If that completion shows
 * that the hardware did not stop, the sequence fails with
 * SDSequenceFailureNoStopProof instead, because that is the more important
 * fact.
 *
 * When the host reports that there is nothing left to wait for (CancelWork
 * or Stop return OS_ENOENT), done is called with OS_ECANCELLED before this
 * function returns.
 *
 * Must not be called from a step function or from the done callback.
 *
 * @param sequence Sequence to cancel.
 * @return OS_EOK when the cancellation is done or on its way, also when it
 *         was already requested.
 *         OS_ENOENT when the sequence is not running.
 *         OS_EBUSY when called from inside a step function.
 *         The host's error when CancelWork or Stop failed with an error
 *         outside the host contract. The sequence then ends with
 *         OS_ECANCELLED when the delay runs or the completion arrives.
 */
__EXTERN oserr_t
SDSequenceCancel(
    _In_ SDSequence_t* sequence);

/**
 * @brief Submit the request that Start has filled in.
 */
static inline SDStart_t
SDStartSubmit(void)
{
    return (SDStart_t) { .Kind = SDStartKindSubmit, .DelayUs = 0, .Status = OS_EOK };
}

/**
 * @brief The step did its work without a command. Go on with the next step.
 */
static inline SDStart_t
SDStartNoCommand(void)
{
    return (SDStart_t) { .Kind = SDStartKindNoCommand, .DelayUs = 0, .Status = OS_EOK };
}

/**
 * @brief Wait delayUs microseconds, then go on with the next step.
 */
static inline SDStart_t
SDStartDelay(
    _In_ uint32_t delayUs)
{
    return (SDStart_t) { .Kind = SDStartKindDelay, .DelayUs = delayUs, .Status = OS_EOK };
}

/**
 * @brief The step does not apply to this card. Go on with the next step.
 */
static inline SDStart_t
SDStartSkip(void)
{
    return (SDStart_t) { .Kind = SDStartKindSkip, .DelayUs = 0, .Status = OS_EOK };
}

/**
 * @brief The host could not do the step's work, for example a SetBus call
 * failed or the host lacks something the step needs. The card had no part in
 * it. End the sequence with status and log it. The sequence fails with
 * SDSequenceFailureHost.
 */
static inline SDStart_t
SDStartFail(
    _In_ oserr_t status)
{
    return (SDStart_t) { .Kind = SDStartKindFail, .DelayUs = 0, .Status = status };
}

/**
 * @brief The host did its part, and what it read shows that the card is not
 * in the state the step checks for, for example a data line the card should
 * hold low reads high. The card is at fault, as when a Finish function fails
 * a command. End the sequence with status and log it. The sequence fails with
 * SDSequenceFailureCommand.
 */
static inline SDStart_t
SDStartCheckFailed(
    _In_ oserr_t status)
{
    return (SDStart_t) { .Kind = SDStartKindCheckFailed, .DelayUs = 0, .Status = status };
}

/**
 * @brief Go on with the next step in the table.
 */
static inline SDVerdict_t
SDVerdictNext(void)
{
    return (SDVerdict_t) { .Kind = SDVerdictKindNext, .Step = 0, .DelayUs = 0, .Status = OS_EOK };
}

/**
 * @brief Go on with the given step after delayUs microseconds. Zero runs it
 * at once.
 */
static inline SDVerdict_t
SDVerdictGoTo(
    _In_ unsigned int step,
    _In_ uint32_t     delayUs)
{
    return (SDVerdict_t) { .Kind = SDVerdictKindGoTo, .Step = step, .DelayUs = delayUs, .Status = OS_EOK };
}

/**
 * @brief End the whole sequence successfully, skipping any steps that are
 * left. The same as SDVerdictEnd(OS_EOK).
 */
static inline SDVerdict_t
SDVerdictEndSuccess(void)
{
    return (SDVerdict_t) { .Kind = SDVerdictKindEnd, .Step = 0, .DelayUs = 0, .Status = OS_EOK };
}

/**
 * @brief End the whole sequence with status without logging a failure. For
 * outcomes that are an answer, such as "this slot holds no SD card".
 */
static inline SDVerdict_t
SDVerdictEnd(
    _In_ oserr_t status)
{
    return (SDVerdict_t) { .Kind = SDVerdictKindEnd, .Step = 0, .DelayUs = 0, .Status = status };
}

/**
 * @brief The step failed. Log it with the step name and end the sequence
 * with status.
 */
static inline SDVerdict_t
SDVerdictFail(
    _In_ oserr_t status)
{
    return (SDVerdict_t) { .Kind = SDVerdictKindFail, .Step = 0, .DelayUs = 0, .Status = status };
}

#endif //!__SD_SEQUENCE_H__
