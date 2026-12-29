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
 * Step sequence runner. See sequence.h for the model.
 *
 * The runner moves between six states. Idle: nothing runs. Running: a step
 * function is on the stack. Submitted: the host has the request. Waiting: a
 * delay is scheduled. Stopping and DelayStopping: SDSequenceCancel has asked
 * the host to stop the request or the delay, and the sequence ends with
 * OS_ECANCELLED when that ends. Every way out of a sequence goes through
 * __End, which sets Idle before it calls done, and nothing touches the
 * sequence after that call.
 */

#include <ddk/utils.h>
#include <ddk/sd/sequence.h>
#include <string.h>

static void
__RunFrom(
    _In_ SDSequence_t* sequence,
    _In_ unsigned int  index);

static void
__OnRequestComplete(
    _In_ SDRequest_t* request);

static const char*
__CurrentStepName(
    _In_ const SDSequence_t* sequence)
{
    if (sequence->CurrentStep >= sequence->StepCount) {
        return "end";
    }
    return sequence->Steps[sequence->CurrentStep].Name;
}

// Ends the sequence and reports the outcome. Must be the last thing the
// runner does with the sequence, because done may free or restart it.
static void
__End(
    _In_ SDSequence_t* sequence,
    _In_ oserr_t       status)
{
    SDSequenceDoneFn done = sequence->Done;
    void*            context = sequence->Context;

    sequence->State = SDSequenceStateIdle;
    done(context, status);
}

// Ends the sequence after a failure that has been logged. A failure must
// carry an error, so done never reports success for a failed step.
static void
__EndFailed(
    _In_ SDSequence_t*          sequence,
    _In_ enum SDSequenceFailure failure,
    _In_ oserr_t                status)
{
    sequence->Failure = failure;
    __End(sequence, status == OS_EOK ? OS_EUNKNOWN : status);
}

// Ends the sequence after a failure that is not the card's answer: a step
// that could not start, a request the host refused, a delay that could not be
// scheduled, or an error in the step table. Logs which step failed.
static void
__Fail(
    _In_ SDSequence_t* sequence,
    _In_ oserr_t       status)
{
    ERROR("%s: step %s failed: %u", sequence->Name, __CurrentStepName(sequence), status);
    __EndFailed(sequence, SDSequenceFailureHost, status);
}

// Ends the sequence after an error in the step table, which is a programming
// error. It is a host-side failure, because the card had no part in it.
static void
__FailTable(
    _In_ SDSequence_t* sequence,
    _In_ const char*   what)
{
    ERROR("%s: step table error after step %s: %s", sequence->Name, __CurrentStepName(sequence), what);
    __EndFailed(sequence, SDSequenceFailureHost, OS_EINVALPARAMS);
}

// Logs the command of the current step with its result. The host engine does
// not log a command the card did not answer (see SDHCIRecoveryReport), so
// this line is where such a failure is seen. The response shows why a step
// failed on the card's answer: one word for the 48-bit formats, all four for
// R2, none when the command has no response.
static void
__LogFailedCommand(
    _In_ const SDSequence_t* sequence,
    _In_ oserr_t             status)
{
    const SDRequest_t* request = &sequence->Request;
    const SDResult_t*  result = &request->Result;

    if (request->ResponseType == SDResponseNone) {
        ERROR("%s: step %s failed: %u, CMD%u (argument 0x%08x) ended with %u, transport 0x%04x, "
              "card errors 0x%08x, no response",
              sequence->Name, __CurrentStepName(sequence), status, request->Opcode, request->Argument,
              result->Status, result->TransportErrors, result->CardErrors);
    } else if (SDResponseIsLong(request->ResponseType)) {
        ERROR("%s: step %s failed: %u, CMD%u (argument 0x%08x) ended with %u, transport 0x%04x, "
              "card errors 0x%08x, response %08x %08x %08x %08x",
              sequence->Name, __CurrentStepName(sequence), status, request->Opcode, request->Argument,
              result->Status, result->TransportErrors, result->CardErrors,
              result->Response[0], result->Response[1], result->Response[2], result->Response[3]);
    } else {
        ERROR("%s: step %s failed: %u, CMD%u (argument 0x%08x) ended with %u, transport 0x%04x, "
              "card errors 0x%08x, response 0x%08x",
              sequence->Name, __CurrentStepName(sequence), status, request->Opcode, request->Argument,
              result->Status, result->TransportErrors, result->CardErrors, result->Response[0]);
    }
}

// Ends the sequence after the step's Finish failed its command.
static void
__FailCommand(
    _In_ SDSequence_t* sequence,
    _In_ oserr_t       status)
{
    __LogFailedCommand(sequence, status);
    __EndFailed(sequence, SDSequenceFailureCommand, status);
}

// Ends the sequence after a step without a command found the card in the
// wrong state (SDStartCheckFailed). No command belongs to the step, so the
// line names the step and the status only. The card is at fault, so the
// sequence fails with SDSequenceFailureCommand, as after a failed command.
static void
__FailCheck(
    _In_ SDSequence_t* sequence,
    _In_ oserr_t       status)
{
    ERROR("%s: step %s failed: %u, the card is not in the state the step checks for",
          sequence->Name, __CurrentStepName(sequence), status);
    __EndFailed(sequence, SDSequenceFailureCommand, status);
}

// Ends the sequence after a request that ended without proof that the
// hardware stopped. The status stays the request's own error.
static void
__FailWithoutStopProof(
    _In_ SDSequence_t* sequence)
{
    const SDResult_t* result = &sequence->Request.Result;

    ERROR("%s: step %s: CMD%u ended with %u without proof that the hardware stopped",
          sequence->Name, __CurrentStepName(sequence), sequence->Request.Opcode, result->Status);
    __EndFailed(sequence, SDSequenceFailureNoStopProof, result->Status);
}

// Hands the request that the current step filled in to the host. Its
// completion arrives later in __OnRequestComplete.
static void
__Submit(
    _In_ SDSequence_t* sequence)
{
    SDHost_t* host = sequence->Host;
    oserr_t   oserr;

    // A step that submits a command must have a Finish function to read the
    // result.
    if (sequence->Steps[sequence->CurrentStep].Finish == NULL) {
        __FailTable(sequence, "the step submits a command but has no Finish");
        return;
    }

    // Set after Start so a step cannot change where the completion goes.
    sequence->Request.Complete = __OnRequestComplete;
    sequence->Request.CompleteContext = sequence;
    sequence->State = SDSequenceStateSubmitted;
    oserr = host->Operations->Submit(host, &sequence->Request);
    if (oserr != OS_EOK) {
        // The host rejected the request, so no completion follows, and the
        // card never saw the command.
        __Fail(sequence, oserr);
    }
}

// Runs step index after delayUs microseconds, through the host's worker.
static void
__Wait(
    _In_ SDSequence_t* sequence,
    _In_ unsigned int  index,
    _In_ uint32_t      delayUs)
{
    SDHost_t* host = sequence->Host;
    oserr_t   oserr;

    sequence->NextStep = index;
    sequence->State = SDSequenceStateWaiting;
    oserr = host->Operations->Schedule(host, &sequence->Work, delayUs);
    if (oserr != OS_EOK) {
        __Fail(sequence, oserr);
    }
}

// Runs step index at once, or after a delay when delayUs is nonzero.
static void
__Continue(
    _In_ SDSequence_t* sequence,
    _In_ unsigned int  index,
    _In_ uint32_t      delayUs)
{
    if (delayUs == 0) {
        __RunFrom(sequence, index);
        return;
    }
    __Wait(sequence, index, delayUs);
}

// Runs steps from index onwards until one of them submits a request, asks
// for a delay, or ends the sequence. Steps that finish without a command are
// handled in this loop, so they cost no extra trip through the worker.
// Running past the last step ends the sequence successfully.
static void
__RunFrom(
    _In_ SDSequence_t* sequence,
    _In_ unsigned int  index)
{
    SDStart_t start;

    for (;;) {
        if (index >= sequence->StepCount) {
            sequence->CurrentStep = sequence->StepCount;
            __End(sequence, OS_EOK);
            return;
        }

        sequence->CurrentStep = index;
        sequence->State = SDSequenceStateRunning;
        memset(&sequence->Request, 0, sizeof(sequence->Request));
        start = sequence->Steps[index].Start(sequence->Context, &sequence->Request);

        switch (start.Kind) {
            case SDStartKindSubmit:
                __Submit(sequence);
                return;
            case SDStartKindDelay:
                __Wait(sequence, index + 1U, start.DelayUs);
                return;
            case SDStartKindNoCommand:
            case SDStartKindSkip:
                index++;
                continue;
            case SDStartKindFail:
                __Fail(sequence, start.Status);
                return;
            case SDStartKindCheckFailed:
                __FailCheck(sequence, start.Status);
                return;
            default:
                __FailTable(sequence, "unknown start kind");
                return;
        }
    }
}

// Carries out what a step's Finish function decided.
static void
__ApplyVerdict(
    _In_ SDSequence_t* sequence,
    _In_ SDVerdict_t   verdict)
{
    switch (verdict.Kind) {
        case SDVerdictKindNext:
            __Continue(sequence, sequence->CurrentStep + 1U, 0);
            return;
        case SDVerdictKindGoTo:
            if (verdict.Step >= sequence->StepCount) {
                __FailTable(sequence, "GoTo outside the table");
                return;
            }
            __Continue(sequence, verdict.Step, verdict.DelayUs);
            return;
        case SDVerdictKindEnd:
            __End(sequence, verdict.Status);
            return;
        case SDVerdictKindFail:
            __FailCommand(sequence, verdict.Status);
            return;
        default:
            __FailTable(sequence, "unknown verdict");
            return;
    }
}

// Completion of the request, called by the host on the worker.
static void
__OnRequestComplete(
    _In_ SDRequest_t* request)
{
    SDSequence_t* sequence = request->CompleteContext;
    SDVerdict_t   verdict;

    // Without proof that the hardware stopped, the buffer of this request may
    // still be read or written by the controller. The step's Finish would
    // read that buffer, so it is not called, and the owner learns that the
    // host needs a reset before its control buffer is used again.
    if (!request->Result.HardwareStopped) {
        __FailWithoutStopProof(sequence);
        return;
    }

    switch (sequence->State) {
        case SDSequenceStateSubmitted:
            sequence->State = SDSequenceStateRunning;
            verdict = sequence->Steps[sequence->CurrentStep].Finish(sequence->Context, &request->Result);
            __ApplyVerdict(sequence, verdict);
            return;
        case SDSequenceStateStopping:
            __End(sequence, OS_ECANCELLED);
            return;
        default:
            ERROR("%s: completion of step %s in state %u ignored",
                  sequence->Name, __CurrentStepName(sequence), (unsigned int)sequence->State);
            return;
    }
}

// The scheduled delay has ended, called by the host on the worker.
static void
__OnDelayElapsed(
    _In_ SDWork_t* work)
{
    SDSequence_t* sequence = work->Context;

    switch (sequence->State) {
        case SDSequenceStateWaiting:
            __RunFrom(sequence, sequence->NextStep);
            return;
        case SDSequenceStateDelayStopping:
            __End(sequence, OS_ECANCELLED);
            return;
        default:
            ERROR("%s: delay after step %s in state %u ignored",
                  sequence->Name, __CurrentStepName(sequence), (unsigned int)sequence->State);
            return;
    }
}

static bool
__StepsValid(
    _In_ const SDStep_t* steps,
    _In_ unsigned int    stepCount)
{
    unsigned int i;

    for (i = 0; i < stepCount; i++) {
        if (steps[i].Name == NULL || steps[i].Start == NULL) {
            return false;
        }
    }
    return true;
}

oserr_t
SDSequenceStart(
    _In_ SDSequence_t*    sequence,
    _In_ SDHost_t*        host,
    _In_ const char*      name,
    _In_ const SDStep_t*  steps,
    _In_ unsigned int     stepCount,
    _In_ SDSequenceDoneFn done,
    _In_ void*            context)
{
    if (sequence == NULL || host == NULL || host->Operations == NULL || name == NULL ||
        steps == NULL || stepCount == 0 || done == NULL) {
        return OS_EINVALPARAMS;
    }
    if (!__StepsValid(steps, stepCount)) {
        return OS_EINVALPARAMS;
    }
    if (sequence->State != SDSequenceStateIdle) {
        return OS_EBUSY;
    }

    sequence->Name = name;
    sequence->Steps = steps;
    sequence->StepCount = stepCount;
    sequence->Host = host;
    sequence->Done = done;
    sequence->Context = context;
    sequence->CurrentStep = 0;
    sequence->NextStep = 0;
    sequence->Failure = SDSequenceFailureNone;

    // The work item is not scheduled while the sequence is idle, so it may be
    // set up again here.
    memset(&sequence->Work, 0, sizeof(sequence->Work));
    sequence->Work.Function = __OnDelayElapsed;
    sequence->Work.Context = sequence;

    __RunFrom(sequence, 0);
    return OS_EOK;
}

// Removes the pending delay and ends the sequence. OS_ENOENT from CancelWork
// means the item is not scheduled, so nothing would ever end the wait, and
// the sequence ends here as well. Any other error leaves the item scheduled
// as far as the runner knows, and __OnDelayElapsed ends the sequence.
static oserr_t
__CancelDelay(
    _In_ SDSequence_t* sequence)
{
    SDHost_t* host = sequence->Host;
    oserr_t   oserr;

    oserr = host->Operations->CancelWork(host, &sequence->Work);
    if (oserr != OS_EOK && oserr != OS_ENOENT) {
        ERROR("%s: removing the delay of step %s failed: %u",
              sequence->Name, __CurrentStepName(sequence), oserr);
        sequence->State = SDSequenceStateDelayStopping;
        return oserr;
    }
    if (oserr == OS_ENOENT) {
        WARNING("%s: the delay of step %s was not scheduled, ending the sequence",
                sequence->Name, __CurrentStepName(sequence));
    }
    __End(sequence, OS_ECANCELLED);
    return OS_EOK;
}

// Asks the host to stop the request. Its completion follows, and
// __OnRequestComplete then ends the sequence. OS_ENOENT from Stop means the
// host does not hold the request, so no completion follows, and the
// sequence ends here. Any other error leaves the request with the host, and
// its completion ends the sequence.
static oserr_t
__CancelRequest(
    _In_ SDSequence_t* sequence)
{
    SDHost_t* host = sequence->Host;
    oserr_t   oserr;

    sequence->State = SDSequenceStateStopping;
    oserr = host->Operations->Stop(host, &sequence->Request);
    if (oserr == OS_EOK) {
        return OS_EOK;
    }
    if (oserr != OS_ENOENT) {
        ERROR("%s: stopping the request of step %s failed: %u",
              sequence->Name, __CurrentStepName(sequence), oserr);
        return oserr;
    }
    WARNING("%s: the host does not hold the request of step %s, ending the sequence",
            sequence->Name, __CurrentStepName(sequence));
    __End(sequence, OS_ECANCELLED);
    return OS_EOK;
}

oserr_t
SDSequenceCancel(
    _In_ SDSequence_t* sequence)
{
    if (sequence == NULL) {
        return OS_EINVALPARAMS;
    }

    switch (sequence->State) {
        case SDSequenceStateSubmitted:
            return __CancelRequest(sequence);
        case SDSequenceStateWaiting:
            return __CancelDelay(sequence);
        case SDSequenceStateStopping:
        case SDSequenceStateDelayStopping:
            return OS_EOK;
        case SDSequenceStateRunning:
            return OS_EBUSY;
        default:
            return OS_ENOENT;
    }
}
