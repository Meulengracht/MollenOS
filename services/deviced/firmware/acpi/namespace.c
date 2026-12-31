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
 * The AML thread and the namespace setup in deviced. See namespace.h.
 *
 * The AML thread is a detached job of the userspace scheduler: it runs on an
 * execution unit of its own (a kernel thread), so a method that spins in
 * AcpiOsStall or waits for a long time holds up only this thread, not the
 * jobs of deviced on the main unit. It owns two queues, both guarded by one
 * lock and one condition variable:
 *   requests  from other jobs. The caller waits until its request is done,
 *             or until the deadline of its kind of request has passed.
 *   work      from ACPICA itself (AcpiOsExecute), run between requests.
 * The thread is started by the first AcpiNamespaceStart and runs for the
 * lifetime of deviced.
 *
 * A request lives on the heap and holds its input and its result. A caller
 * whose deadline passes stops waiting: it frees a request that has not
 * started, and marks a running one abandoned, which the AML thread frees
 * when it finishes it. So the AML thread never writes to memory of a caller
 * that gave up.
 */

#include <firmware/acpi/acpica.h>
#include <firmware/acpi/devices.h>
#include <firmware/acpi/ec.h>
#include <firmware/acpi/evaluate.h>
#include <firmware/acpi/events.h>
#include <firmware/acpi/namespace.h>
#include <firmware/acpi/pci.h>
#include <firmware/acpi/power.h>
#include <firmware/acpi/sci.h>
#include <firmware/acpi/sleep.h>
#include <firmware/acpi/tables.h>
#include <errno.h>
#include <os/syslog.h>
#include <os/usched/job.h>
#include <os/usched/usched.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <time.h>

// How long a caller waits for each kind of request before it gives up with
// OS_ETIMEOUT. ACPICA ends a While loop of AML by itself after 30 seconds
// (ACPI_MAX_LOOP_TIMEOUT). A method can also wait without a time limit, on
// an AML mutex or event or in an operation region access, and only these
// deadlines end that wait for the caller.
//   Namespace load  runs _INI and _REG of every device, _OSC, the PCI links
//                   and the scan of the PCI roots. 120 seconds are four times
//                   ACPICA's loop limit, so the setup still finishes when a
//                   few loops run into that limit. Firmware that needs longer
//                   can't be used.
//   PCI query       runs a few short methods (_PRT, or _CRS of a root or of a
//                   link device). It normally takes milliseconds.
//   Device list     runs _STA and reads the identity of every device of the
//                   namespace, and _CRS of some. A laptop has
//                   hundreds of devices, many behind the embedded controller.
//   Power-off       runs _PTS and turns the GPEs off, after every driver has
//   preparation     stopped. The power-off goes on without it, so it gets
//                   only a few seconds.
//   Evaluation      runs one object of a device for its driver (evaluate.c).
//                   A driver's _DSM or vendor method is short. The time
//                   counts from when the request was queued, so it also
//                   covers a wait behind an earlier request.
// The host tests build this file with shorter deadlines, so these can be
// replaced at build time.
#ifndef __AML_LOAD_DEADLINE_MS
#define __AML_LOAD_DEADLINE_MS 120000U
#endif
#ifndef __AML_PCI_QUERY_DEADLINE_MS
#define __AML_PCI_QUERY_DEADLINE_MS 10000U
#endif
#ifndef __AML_DEVICE_LIST_DEADLINE_MS
#define __AML_DEVICE_LIST_DEADLINE_MS 30000U
#endif
#ifndef __AML_POWER_OFF_DEADLINE_MS
#define __AML_POWER_OFF_DEADLINE_MS 5000U
#endif
#ifndef __AML_EVALUATE_DEADLINE_MS
#define __AML_EVALUATE_DEADLINE_MS 5000U
#endif

/**
 * What a request asks the AML thread to do.
 */
enum __AmlOperation {
    // Set up the namespace and scan the PCI roots (__LoadNamespace).
    __AmlOperationLoadNamespace,
    // Answer one PCI query (AcpiPciQuery).
    __AmlOperationPciQuery,
    // List the namespace devices for the ACPI device bus (AcpiDevicesCollect).
    __AmlOperationListDevices,
    // Run _PTS and turn the ACPI events off before S5 (AcpiSleepPowerOffPrepare).
    __AmlOperationPowerOffPrepare,
    // Evaluate one object of a device for its driver (AcpiEvaluateRun).
    __AmlOperationEvaluate
};

/**
 * The name of each kind of request for the log, and how long its caller
 * waits for it (see the deadlines above).
 */
struct __AmlRequestKind {
    const char* Name;
    uint32_t    DeadlineMs;
};

static const struct __AmlRequestKind g_requestKinds[] = {
    [__AmlOperationLoadNamespace]   = { "namespace load", __AML_LOAD_DEADLINE_MS },
    [__AmlOperationPciQuery]        = { "PCI query", __AML_PCI_QUERY_DEADLINE_MS },
    [__AmlOperationListDevices]     = { "device list", __AML_DEVICE_LIST_DEADLINE_MS },
    [__AmlOperationPowerOffPrepare] = { "power-off preparation", __AML_POWER_OFF_DEADLINE_MS },
    [__AmlOperationEvaluate]        = { "evaluation", __AML_EVALUATE_DEADLINE_MS }
};

/**
 * Where a request is. The lock of the AML thread guards it.
 *   Queued     On the request queue. A caller that gives up takes it off
 *              the queue and frees it, so it never runs.
 *   Running    The AML thread runs it.
 *   Done       The AML thread finished it. The caller takes the result and
 *              frees the request.
 *   Abandoned  The caller gave up while it ran. The AML thread frees it,
 *              with its result, when it finishes it.
 */
enum __AmlRequestState {
    __AmlRequestQueued,
    __AmlRequestRunning,
    __AmlRequestDone,
    __AmlRequestAbandoned
};

/**
 * One request to the AML thread. It lives on the heap and holds a copy of
 * the input and the result, so the AML thread never reads or writes memory
 * of the caller. The caller copies the result out under the lock once State
 * is done.
 *   SciStatus  Input of the namespace load: what AcpiSciPrepare answered.
 *   PciQuery   Input of the PCI query. PciResult is its result.
 *   Devices    Result of the device list. The caller takes the nodes over.
 *   Evaluation Input and result of an evaluation. The caller takes the
 *              result only when Status is OS_EOK.
 *   Started    When the AML thread took the request, on the monotonic clock.
 *              Only used for the log.
 */
struct __AmlRequest {
    enum __AmlOperation    Operation;
    oserr_t                SciStatus;
    struct AcpiPciQuery    PciQuery;
    union AcpiPciResult    PciResult;
    struct AcpiNodeList    Devices;
    struct AcpiEvaluation  Evaluation;
    oserr_t                Status;
    enum __AmlRequestState State;
    struct timespec        Started;
    struct __AmlRequest*   Next;
};

/**
 * One piece of deferred work from ACPICA (AcpiOsExecute).
 */
struct __AmlWork {
    ACPI_OSD_EXEC_CALLBACK Function;
    void*                  Context;
    struct __AmlWork*      Next;
};

enum __AmlThreadState {
    __AmlThreadNotStarted,
    __AmlThreadRunning,
    __AmlThreadFailed
};

/**
 * What became of the namespace load request. Abandoned means its caller
 * gave up while the AML thread still ran it. The namespace is failed then,
 * and pci-config.c refuses PCI configuration access from AML (see
 * AcpiNamespaceLoadAbandoned).
 */
enum __AmlLoadState {
    __AmlLoadNotFinished,
    __AmlLoadFinished,
    __AmlLoadAbandoned
};

enum __NamespaceState {
    __NamespaceNotLoaded,
    __NamespaceLoaded,
    __NamespaceAbsent,
    __NamespaceFailed
};

/**
 * Counts of methods that failed while the namespace was set up and used.
 * The exception handler adds to them on the AML thread.
 */
struct __MethodFailures {
    uint32_t Ini;
    uint32_t Sta;
    uint32_t Other;
};

// Job is the job ID of the AML thread. It is stored under Lock, which the
// thread takes before it does anything, so the thread never reads it before
// it is set. Lock also guards the queues, WorkRunning and Load.
static struct {
    enum __AmlThreadState State;
    uuid_t                Job;
    mtx_t                 Lock;
    cnd_t                 Signal;
    struct __AmlRequest*  RequestHead;
    struct __AmlRequest*  RequestTail;
    struct __AmlWork*     WorkHead;
    struct __AmlWork*     WorkTail;
    uint32_t              WorkRunning;
    enum __AmlLoadState   Load;
} g_aml = { .State = __AmlThreadNotStarted, .Job = UUID_INVALID, .Load = __AmlLoadNotFinished };

static enum __NamespaceState   g_namespaceState = __NamespaceNotLoaded;
static oserr_t                 g_namespaceFailure = OS_EOK;
static struct __MethodFailures g_methodFailures;

/******************************************************************************
 * Namespace setup. Every function here runs on the AML thread.
 *****************************************************************************/

// Called by ACPICA when a control method stops with an error. It runs inside
// the interpreter, so it only counts. The status is passed on unchanged, so
// ACPICA handles the error as it would without this handler.
static ACPI_STATUS
__CountMethodFailure(
    _In_ ACPI_STATUS amlStatus,
    _In_ ACPI_NAME   name,
    _In_ UINT16      opcode,
    _In_ UINT32      amlOffset,
    _In_ void*       context)
{
    _CRT_UNUSED(opcode);
    _CRT_UNUSED(amlOffset);
    _CRT_UNUSED(context);

    if (ACPI_COMPARE_NAMESEG(&name, METHOD_NAME__INI)) {
        g_methodFailures.Ini++;
    } else if (ACPI_COMPARE_NAMESEG(&name, METHOD_NAME__STA)) {
        g_methodFailures.Sta++;
    } else {
        g_methodFailures.Other++;
    }
    return amlStatus;
}

// Counts one device of the namespace. ACPICA creates \_SB_ and \_TZ_ as
// devices itself, so they are left out, and the count is the number of
// devices the tables define.
static ACPI_STATUS
__CountDevice(
    _In_ ACPI_HANDLE handle,
    _In_ UINT32      level,
    _In_ void*       context,
    _In_ void**      result)
{
    uint32_t*   count = context;
    char        name[ACPI_NAMESEG_SIZE + 1];
    ACPI_BUFFER buffer = { sizeof(name), name };
    ACPI_STATUS status;

    _CRT_UNUSED(result);

    if (level == 1) {
        status = AcpiGetName(handle, ACPI_SINGLE_NAME, &buffer);
        if (ACPI_SUCCESS(status) && (!strcmp(name, "_SB_") || !strcmp(name, "_TZ_"))) {
            return AE_OK;
        }
    }
    (*count)++;
    return AE_OK;
}

// Counts the tables that hold AML: the DSDT and every SSDT.
static uint32_t
__CountAmlTables(void)
{
    ACPI_TABLE_HEADER header;
    uint32_t          count = 0;
    ACPI_STATUS       status;

    status = AcpiGetTableHeader(ACPI_SIG_DSDT, 0, &header);
    if (ACPI_SUCCESS(status)) {
        count++;
    }

    // SSDT instances are counted from 1. The loop ends at the first missing
    // instance.
    for (UINT32 instance = 1; ; instance++) {
        status = AcpiGetTableHeader(ACPI_SIG_SSDT, instance, &header);
        if (ACPI_FAILURE(status)) {
            break;
        }
        count++;
    }
    return count;
}

// Logs the summary line of the namespace setup. It must fit on one line of a
// photo of a laptop screen.
static void
__LogSummary(void)
{
    uint32_t    devices = 0;
    ACPI_STATUS status;

    status = AcpiWalkNamespace(
        ACPI_TYPE_DEVICE,
        ACPI_ROOT_OBJECT,
        ACPI_UINT32_MAX,
        __CountDevice,
        NULL,
        &devices,
        NULL
    );
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: counting the namespace devices failed: %s", AcpiFormatException(status));
    }

    DEBUG("acpi: AML runs in deviced: %u AML tables, %u devices, failed _INI %u _STA %u other %u",
          __CountAmlTables(), devices, g_methodFailures.Ini, g_methodFailures.Sta,
          g_methodFailures.Other);
}

/**
 * @brief Sets up the namespace, in the order the design gives
 * (docs/acpi-device-bus-design.md, "Namespace setup in deviced"). Step 1,
 * the table manager, was done by AcpiTablesStart.
 *
 * 2. PCI configuration access from the MCFG and the SystemMemory handler,
 *    as AML may touch both while tables load and in _INI and _REG. On a
 *    FADT that is not hardware-reduced, AcpiNamespaceStart has already
 *    prepared the SCI (sci.c) on the main unit, before it queued this
 *    request: the SCI took the PM1 and GPE event blocks before AML can touch
 *    their ports.
 * 3. AcpiLoadTables, the _OSI strings, AcpiEnableSubsystem. With the SCI
 *    prepared, ACPICA enters ACPI mode and installs its SCI handler and its
 *    global lock handler. Without it, the handlers are left out and the
 *    events stay off.
 * 4. The notify and global event handlers.
 * 5. AcpiInitializeObjects, which runs _INI and _REG. A failing method is
 *    logged by ACPICA and counted, and the setup goes on (D13).
 * 6. x86: \_PIC(1). Then the platform _OSC. Then x86: the PCI link devices.
 * 7. The \_S5 values for the kernel's power-off (D9). With the SCI, the
 *    GPEs and the fixed power button (AcpiEventsEnable), once the link
 *    devices are set up.
 * 8. The summary line, then the scan of the PCI roots.
 *
 * Without the SCI nothing enables a GPE or a fixed event, so the SCI line
 * stays quiet.
 *
 * @param sciStatus What AcpiSciPrepare answered. OS_EOK when the SCI is
 *                  ready, any other value when the events stay off.
 * @return OS_EOK, or OS_ENOTSUPPORTED when a step up to 5 failed. The error
 *         is logged.
 */
static oserr_t
__LoadNamespace(
    _In_ oserr_t sciStatus)
{
    ACPI_STATUS status;

    // Count failing methods from the start, so methods that run while the
    // tables load are counted too.
    status = AcpiInstallExceptionHandler(__CountMethodFailure);
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: installing the method failure counter failed, the counts will be 0: %s",
                AcpiFormatException(status));
    }

    AcpiPciInitializeConfig();

    // Install the SystemMemory handler of the OS layer before the tables are
    // loaded. AcpiLoadTables keeps a handler that is already installed. On
    // failure, ACPICA installs its default handler instead, which does not
    // refuse unaligned accesses to Device memory. The setup continues.
    status = AcpiOsInstallSystemMemoryHandler();
    if (ACPI_FAILURE(status)) {
        ERROR("acpi: installing the SystemMemory handler failed: %s", AcpiFormatException(status));
    }

    // AcpiLoadTables goes on when a single table or AML object fails, and
    // logs each failure.
    status = AcpiLoadTables();
    if (ACPI_FAILURE(status)) {
        ERROR("acpi: loading the namespace failed: %s", AcpiFormatException(status));
        return OS_ENOTSUPPORTED;
    }

    AcpiOsiInstall();

    // On a hardware-reduced platform (every AArch64 one) there is no SCI and
    // no ACPI mode to enter, and ACPICA skips those steps. Elsewhere ACPICA
    // enters ACPI mode and disables every GPE and fixed event. With the SCI
    // prepared it also installs its SCI handler (through the OS layer, see
    // sci.c) and its global lock handler. Without it, those two handlers are
    // left out, and the global lock is then a lock of deviced only.
    if (AcpiGbl_ReducedHardware || sciStatus == OS_EOK) {
        status = AcpiEnableSubsystem(ACPI_FULL_INITIALIZATION);
    } else {
        WARNING("acpi: ACPI events are off: no SCI handler, GPEs and fixed events stay disabled");
        status = AcpiEnableSubsystem(ACPI_NO_HANDLER_INIT);
    }
    if (ACPI_FAILURE(status)) {
        ERROR("acpi: AcpiEnableSubsystem failed: %s", AcpiFormatException(status));
        return OS_ENOTSUPPORTED;
    }

    // The handlers must be installed after AcpiEnableSubsystem and before
    // _INI runs. They only log, so a failure does not stop the setup.
    status = AcpiEventsInstall();
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: notifications and events are not logged: %s", AcpiFormatException(status));
    }

    // Install any ECDT-described EmbeddedControl handler before _INI runs.
    AcpiEcInitializeEarly();

    status = AcpiInitializeObjects(ACPI_FULL_INITIALIZATION);
    if (ACPI_FAILURE(status)) {
        ERROR("acpi: AcpiInitializeObjects failed: %s", AcpiFormatException(status));
        return OS_ENOTSUPPORTED;
    }

    // Bind PNP0C09 Embedded Controllers and reconcile with any ECDT entry.
    AcpiEcBindDevices();

    // _PRT answers for the interrupt controller that \_PIC names, so \_PIC
    // runs before any _PRT is read. It does nothing outside x86.
    AcpiPciSetInterruptModel();

    // _OSC must run after AcpiInitializeObjects. Its failures are logged and
    // agree on nothing.
    AcpiInitializeOsc();

    // x86 link devices get their IRQs before the PCI roots are scanned and
    // queried. It does nothing outside x86.
    AcpiPciLinksSetup();

    AcpiSleepValuesHandOver();

    if (!AcpiGbl_ReducedHardware && sciStatus == OS_EOK) {
        AcpiEventsEnable();
        AcpiEcEnableGpes();
    }

    AcpiPowerInitialize();

    __LogSummary();

    // A root list that is rejected is logged by the scan, and the PCI step
    // then finds no roots, as with a broken DSDT before.
    AcpiPciScan();
    return OS_EOK;
}

/******************************************************************************
 * The AML thread and its queues.
 *****************************************************************************/

// Reads the monotonic clock into time. A failure is logged and leaves time
// at zero, which only makes the times in the log lines wrong.
static void
__ReadClock(
    _Out_ struct timespec* time)
{
    if (timespec_get(time, TIME_MONOTONIC) != TIME_MONOTONIC) {
        ERROR("acpi: reading the monotonic clock failed");
        time->tv_sec = 0;
        time->tv_nsec = 0;
    }
}

// Returns the milliseconds from start until now on the monotonic clock.
static uint64_t
__MillisecondsSince(
    _In_ const struct timespec* start)
{
    struct timespec now;
    int64_t         nanoseconds;

    __ReadClock(&now);
    nanoseconds = (int64_t)(now.tv_sec - start->tv_sec) * 1000000000LL + (now.tv_nsec - start->tv_nsec);
    if (nanoseconds < 0) {
        return 0;
    }
    return (uint64_t)nanoseconds / 1000000ULL;
}

// Allocates a request of the given kind, with every input and result zeroed.
// Returns NULL when there is no memory, which is logged.
static struct __AmlRequest*
__CreateRequest(
    _In_ enum __AmlOperation operation)
{
    struct __AmlRequest* request;

    request = calloc(1, sizeof(struct __AmlRequest));
    if (request == NULL) {
        ERROR("acpi: no memory for a %s request", g_requestKinds[operation].Name);
        return NULL;
    }
    request->Operation = operation;
    return request;
}

// Frees a request and the result it still holds. Nodes of a device list that
// the caller took over are no longer in the request.
static void
__FreeRequest(
    _In_ struct __AmlRequest* request)
{
    if (request->Operation == __AmlOperationListDevices) {
        AcpiNodeListDestroy(&request->Devices);
    }
    free(request);
}

// Copies the result of a finished request to the caller's storage. The nodes
// of a device list move to the caller, so freeing the request keeps them.
// Called with the lock held.
static void
__TakeResult(
    _InOut_ struct __AmlRequest* request,
    _Out_   void*                output)
{
    switch (request->Operation) {
        case __AmlOperationPciQuery:
            *(union AcpiPciResult*)output = request->PciResult;
            return;
        case __AmlOperationListDevices:
            *(struct AcpiNodeList*)output = request->Devices;
            memset(&request->Devices, 0, sizeof(request->Devices));
            return;
        case __AmlOperationEvaluate:
            // A failed evaluation leaves the caller's request as it was.
            if (request->Status == OS_EOK) {
                *(struct DeviceAcpiEvaluateRequest*)output = request->Evaluation.Call;
            }
            return;
        case __AmlOperationLoadNamespace:
        case __AmlOperationPowerOffPrepare:
            return;
    }
}

// Takes a request that has not started off the request queue. Called with
// the lock held.
static void
__RemoveQueued(
    _In_ struct __AmlRequest* request)
{
    struct __AmlRequest** link = &g_aml.RequestHead;
    struct __AmlRequest*  previous = NULL;

    while (*link != NULL && *link != request) {
        previous = *link;
        link = &(*link)->Next;
    }
    if (*link == NULL) {
        ERROR("acpi: a queued %s request is not on the queue", g_requestKinds[request->Operation].Name);
        return;
    }
    *link = request->Next;
    if (g_aml.RequestTail == request) {
        g_aml.RequestTail = previous;
    }
    request->Next = NULL;
}

static void
__RunRequest(
    _InOut_ struct __AmlRequest* request)
{
    switch (request->Operation) {
        case __AmlOperationLoadNamespace:
            request->Status = __LoadNamespace(request->SciStatus);
            return;
        case __AmlOperationPciQuery:
            request->Status = AcpiPciQuery(&request->PciQuery, &request->PciResult);
            return;
        case __AmlOperationListDevices:
            request->Status = AcpiDevicesCollect(&request->Devices);
            return;
        case __AmlOperationPowerOffPrepare:
            request->Status = AcpiSleepPowerOffPrepare();
            return;
        case __AmlOperationEvaluate:
            request->Status = AcpiEvaluateRun(&request->Evaluation);
            return;
    }
    ERROR("acpi: the AML thread got an unknown request %u", request->Operation);
    request->Status = OS_EINVALPARAMS;
}

// Runs one piece of queued work. Called with the lock held, and returns with
// it held. The lock is dropped while the work runs, as the work may queue
// more work.
static void
__RunOneWork(void)
{
    struct __AmlWork* work = g_aml.WorkHead;
    int               status;

    g_aml.WorkHead = work->Next;
    if (g_aml.WorkHead == NULL) {
        g_aml.WorkTail = NULL;
    }
    g_aml.WorkRunning++;

    status = mtx_unlock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: releasing the AML lock failed (%i)", status);
    }

    work->Function(work->Context);
    free(work);

    status = mtx_lock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: taking the AML lock failed (%i)", status);
    }
    g_aml.WorkRunning--;

    status = cnd_broadcast(&g_aml.Signal);
    if (status != thrd_success) {
        ERROR("acpi: waking the AML waiters failed (%i)", status);
    }
}

// Ends a request the AML thread has run. A request whose caller gave up is
// freed here with its result. Otherwise it is marked done and its caller is
// woken, and from then on the caller owns it. Called with the lock held.
static void
__FinishRequest(
    _In_ struct __AmlRequest* request)
{
    int status;

    if (request->State == __AmlRequestAbandoned) {
        WARNING("acpi: the %s finished after %llu ms, after its caller gave up, and its result is dropped (%u)",
                g_requestKinds[request->Operation].Name,
                (unsigned long long)__MillisecondsSince(&request->Started), request->Status);
        __FreeRequest(request);
        return;
    }

    if (request->Operation == __AmlOperationLoadNamespace) {
        g_aml.Load = __AmlLoadFinished;
    }
    request->State = __AmlRequestDone;
    status = cnd_broadcast(&g_aml.Signal);
    if (status != thrd_success) {
        ERROR("acpi: waking the AML waiters failed (%i)", status);
    }
}

static void
__AmlThread(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __AmlRequest* request;
    int                  status;

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    status = mtx_lock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: the AML thread could not take its lock (%i) and stops", status);
        return;
    }

    for (;;) {
        while (g_aml.RequestHead == NULL && g_aml.WorkHead == NULL) {
            status = cnd_wait(&g_aml.Signal, &g_aml.Lock);
            if (status != thrd_success) {
                ERROR("acpi: the AML thread failed to wait (%i)", status);
            }
        }

        // Deferred work goes first. It was queued by an earlier request and
        // may change what the next request sees.
        if (g_aml.WorkHead != NULL) {
            __RunOneWork();
            continue;
        }

        request = g_aml.RequestHead;
        g_aml.RequestHead = request->Next;
        if (g_aml.RequestHead == NULL) {
            g_aml.RequestTail = NULL;
        }
        request->Next = NULL;

        // From here the caller can no longer take the request off the queue.
        // If it gives up, it marks the request abandoned instead.
        request->State = __AmlRequestRunning;
        __ReadClock(&request->Started);

        status = mtx_unlock(&g_aml.Lock);
        if (status != thrd_success) {
            ERROR("acpi: releasing the AML lock failed (%i)", status);
        }

        __RunRequest(request);

        status = mtx_lock(&g_aml.Lock);
        if (status != thrd_success) {
            ERROR("acpi: taking the AML lock failed (%i)", status);
        }
        __FinishRequest(request);
    }
}

/**
 * @brief Creates the lock, the condition variable and the AML thread.
 *
 * The thread is a detached job using the default job stack. Being
 * detached, it runs on an execution unit of its own, so AML that spins or
 * waits holds up only this thread. Its kernel thread loads the port map of
 * deviced when it is first switched in, so it sees the ports of the SCI,
 * which AcpiNamespaceStart acquired before (the port window rule in sci.c).
 *
 * @return OS_EOK, or OS_EUNKNOWN when one of them could not be created. The
 *         error is logged, and the thread is never started again.
 */
static oserr_t
__StartAmlThread(void)
{
    struct usched_job_parameters parameters;
    int                          status;

    status = mtx_init(&g_aml.Lock, mtx_plain);
    if (status != thrd_success) {
        ERROR("acpi: creating the AML lock failed (%i)", status);
        g_aml.State = __AmlThreadFailed;
        return OS_EUNKNOWN;
    }

    status = cnd_init(&g_aml.Signal);
    if (status != thrd_success) {
        ERROR("acpi: creating the AML condition failed (%i)", status);
        mtx_destroy(&g_aml.Lock);
        g_aml.State = __AmlThreadFailed;
        return OS_EUNKNOWN;
    }

    usched_job_parameters_init(&parameters);
    usched_job_parameters_set_detached(&parameters, true);

    // The lock is held while the job is queued and its ID stored. The job
    // takes the lock first, so it can't read Job before it is set. The state
    // is set before the job starts, so work that ACPICA queues from the
    // job's first request is accepted.
    status = mtx_lock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: taking the AML lock to start the AML thread failed (%i)", status);
        g_aml.State = __AmlThreadFailed;
        cnd_destroy(&g_aml.Signal);
        mtx_destroy(&g_aml.Lock);
        return OS_EUNKNOWN;
    }
    g_aml.State = __AmlThreadRunning;
    g_aml.Job = usched_job_queue3(__AmlThread, NULL, &parameters);
    if (g_aml.Job == UUID_INVALID) {
        ERROR("acpi: starting the AML thread on its own execution unit failed");
        g_aml.State = __AmlThreadFailed;
        status = mtx_unlock(&g_aml.Lock);
        if (status != thrd_success) {
            ERROR("acpi: releasing the AML lock after a failed start failed (%i)", status);
        }
        cnd_destroy(&g_aml.Signal);
        mtx_destroy(&g_aml.Lock);
        return OS_EUNKNOWN;
    }

    status = mtx_unlock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: releasing the AML lock after starting the AML thread failed (%i)", status);
    }
    return OS_EOK;
}

// Gives up on a request whose deadline passed or whose wait failed. A request
// that has not started is taken off the queue and freed here, so it never
// runs. A running one is marked abandoned, and the AML thread frees it when
// it finishes. Called with the lock held, and drops it.
static void
__GiveUpRequest(
    _In_ struct __AmlRequest* request)
{
    const struct __AmlRequestKind* kind = &g_requestKinds[request->Operation];
    uint64_t                       ranMs;
    int                            status;

    if (request->State == __AmlRequestQueued) {
        __RemoveQueued(request);
        status = mtx_unlock(&g_aml.Lock);
        if (status != thrd_success) {
            ERROR("acpi: releasing the AML lock after the %s failed (%i)", kind->Name, status);
        }
        ERROR("acpi: the %s did not start within %u ms, the AML thread is still busy with an earlier request",
              kind->Name, kind->DeadlineMs);
        __FreeRequest(request);
        return;
    }

    request->State = __AmlRequestAbandoned;
    if (request->Operation == __AmlOperationLoadNamespace) {
        g_aml.Load = __AmlLoadAbandoned;
    }
    ranMs = __MillisecondsSince(&request->Started);
    status = mtx_unlock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: releasing the AML lock after the %s failed (%i)", kind->Name, status);
    }
    ERROR("acpi: the %s did not finish within %u ms (it ran for %llu ms), its caller gives up",
          kind->Name, kind->DeadlineMs, (unsigned long long)ranMs);
}

/**
 * @brief Queues a request for the AML thread and waits until it is done, at
 * most until the deadline of its kind (g_requestKinds).
 *
 * The request is owned by this call from here on. When the request is done,
 * its result is copied to output and it is freed. When the deadline passes,
 * the request is left behind as __GiveUpRequest describes, and output is not
 * touched, then or later.
 *
 * @param request The request from __CreateRequest, with its input filled in.
 * @param output  Where the result goes: a union AcpiPciResult for the PCI
 *                query, a struct AcpiNodeList for the device list, a struct
 *                DeviceAcpiEvaluateRequest for an evaluation, NULL for the
 *                others.
 * @return The Status of the request. OS_ETIMEOUT when the deadline passed.
 *         OS_EUNKNOWN when the request could not be queued or the wait
 *         failed. Errors of this call are logged.
 */
static oserr_t
__SubmitRequest(
    _In_  struct __AmlRequest* request,
    _Out_ void*                output)
{
    const struct __AmlRequestKind* kind = &g_requestKinds[request->Operation];
    struct timespec                deadline;
    oserr_t                        result;
    int                            status;

    if (g_aml.State != __AmlThreadRunning) {
        ERROR("acpi: the AML thread is not running, the %s is refused", kind->Name);
        __FreeRequest(request);
        return OS_EUNKNOWN;
    }

    // The deadline is on the monotonic clock, as every wait of usched takes
    // it. usched_cnd_timedwait is used for the same reason: the C11
    // cnd_timedwait takes a wall clock time.
    if (usched_deadline_after_us((uint64_t)kind->DeadlineMs * 1000U, &deadline) != 0) {
        ERROR("acpi: reading the clock for the deadline of the %s failed (errno %i)", kind->Name, errno);
        __FreeRequest(request);
        return OS_EUNKNOWN;
    }

    request->State = __AmlRequestQueued;
    request->Next = NULL;

    status = mtx_lock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: taking the AML lock for the %s failed (%i)", kind->Name, status);
        __FreeRequest(request);
        return OS_EUNKNOWN;
    }

    if (g_aml.RequestTail == NULL) {
        g_aml.RequestHead = request;
    } else {
        g_aml.RequestTail->Next = request;
    }
    g_aml.RequestTail = request;

    status = cnd_broadcast(&g_aml.Signal);
    if (status != thrd_success) {
        ERROR("acpi: waking the AML thread failed (%i)", status);
    }

    // State is checked again after every wake, so a request that finished
    // right at its deadline still counts as done.
    while (request->State != __AmlRequestDone) {
        if (usched_cnd_timedwait(&g_aml.Signal, &g_aml.Lock, &deadline) == 0) {
            continue;
        }
        if (request->State == __AmlRequestDone) {
            break;
        }
        if (errno == ETIME) {
            result = OS_ETIMEOUT;
        } else {
            ERROR("acpi: waiting for the %s failed (errno %i)", kind->Name, errno);
            result = OS_EUNKNOWN;
        }
        __GiveUpRequest(request);
        return result;
    }

    __TakeResult(request, output);
    result = request->Status;
    status = mtx_unlock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: releasing the AML lock after the %s failed (%i)", kind->Name, status);
    }
    __FreeRequest(request);
    return result;
}

ACPI_STATUS
AcpiAmlQueueWork(
    _In_ ACPI_EXECUTE_TYPE      type,
    _In_ ACPI_OSD_EXEC_CALLBACK function,
    _In_ void*                  context)
{
    struct __AmlWork* work;
    int               status;

    if (function == NULL) {
        return AE_BAD_PARAMETER;
    }

    if (g_aml.State != __AmlThreadRunning) {
        ERROR("acpi: work of type %u was queued, but the AML thread is not running", type);
        return AE_NOT_EXIST;
    }

    work = malloc(sizeof(struct __AmlWork));
    if (work == NULL) {
        ERROR("acpi: no memory to queue work of type %u", type);
        return AE_NO_MEMORY;
    }
    work->Function = function;
    work->Context = context;
    work->Next = NULL;

    status = mtx_lock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: taking the AML lock to queue work of type %u failed (%i)", type, status);
        free(work);
        return AE_ERROR;
    }

    if (g_aml.WorkTail == NULL) {
        g_aml.WorkHead = work;
    } else {
        g_aml.WorkTail->Next = work;
    }
    g_aml.WorkTail = work;

    status = cnd_broadcast(&g_aml.Signal);
    if (status != thrd_success) {
        ERROR("acpi: waking the AML thread for work of type %u failed (%i)", type, status);
    }

    status = mtx_unlock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: releasing the AML lock after queueing work failed (%i)", status);
    }
    return AE_OK;
}

void
AcpiAmlWaitWork(void)
{
    int status;

    if (g_aml.State != __AmlThreadRunning) {
        return;
    }

    status = mtx_lock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: taking the AML lock to wait for work failed (%i)", status);
        return;
    }

    // ACPICA calls this from inside the interpreter, on the AML thread, for
    // example while it removes a handler. That thread can't wait for itself,
    // so it runs the queued work here.
    if (usched_job_current() == g_aml.Job) {
        while (g_aml.WorkHead != NULL) {
            __RunOneWork();
        }
    } else {
        while (g_aml.WorkHead != NULL || g_aml.WorkRunning != 0) {
            status = cnd_wait(&g_aml.Signal, &g_aml.Lock);
            if (status != thrd_success) {
                ERROR("acpi: waiting for queued work failed (%i)", status);
                break;
            }
        }
    }

    status = mtx_unlock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: releasing the AML lock after waiting for work failed (%i)", status);
    }
}

/******************************************************************************
 * The calls of namespace.h.
 *****************************************************************************/

void
AcpiNamespaceStart(
    _Out_ struct DmStartupResult* result)
{
    struct __AmlRequest* request;
    oserr_t              sciStatus = OS_ENOTSUPPORTED;
    oserr_t              status;

    switch (g_namespaceState) {
        case __NamespaceLoaded:
        case __NamespaceAbsent:
            __DmStartupFromStatus(OS_EOK, result);
            return;
        case __NamespaceFailed:
            result->Status  = g_namespaceFailure;
            result->Outcome = DmStartupFailed;
            return;
        case __NamespaceNotLoaded:
            break;
    }

    // The table step (AcpiTablesStart) runs first and starts the table
    // manager. Without tables there is nothing to load. If that step failed,
    // the namespace can't be loaded either.
    status = AcpiTablesStatus();
    if (status == OS_ENOENT) {
        g_namespaceState = __NamespaceAbsent;
        __DmStartupFromStatus(OS_EOK, result);
        return;
    }
    if (status != OS_EOK) {
        ERROR("AcpiNamespaceStart: the ACPI tables are not available (%u)", status);
        g_namespaceState = __NamespaceFailed;
        g_namespaceFailure = status;
        result->Status  = status;
        result->Outcome = DmStartupFailed;
        return;
    }

    // The SCI is prepared here, on the main unit, before the AML thread
    // exists: it acquires the ports of the PM1 and GPE event blocks, which
    // the SCI job on this unit and AML on the AML thread both use (the port
    // window rule in sci.c). It only reads the FADT, which the table step
    // has parsed. A failure is logged by AcpiSciPrepare with the reason, and
    // the load then leaves the events off.
    if (!AcpiGbl_ReducedHardware) {
        sciStatus = AcpiSciPrepare();
    }

    // A timed out load is not tried again. The AML thread may still be
    // running it, so a new request would wait behind it, and ACPICA can't
    // load a namespace twice.
    status = __StartAmlThread();
    if (status == OS_EOK) {
        request = __CreateRequest(__AmlOperationLoadNamespace);
        if (request == NULL) {
            status = OS_EOOM;
        } else {
            request->SciStatus = sciStatus;
            status = __SubmitRequest(request, NULL);
        }
    }
    if (status != OS_EOK) {
        ERROR("AcpiNamespaceStart: the namespace could not be loaded (%u)", status);
        g_namespaceState = __NamespaceFailed;
        g_namespaceFailure = status;
        result->Status  = status;
        result->Outcome = DmStartupFailed;
        return;
    }

    g_namespaceState = __NamespaceLoaded;
    __DmStartupFromStatus(OS_EOK, result);
}

oserr_t
AcpiNamespacePciQuery(
    _In_  const struct AcpiPciQuery* query,
    _Out_ union AcpiPciResult*       result)
{
    struct __AmlRequest* request;

    if (query == NULL || result == NULL) {
        return OS_EINVALPARAMS;
    }

    // Without a loaded namespace there are no PCI roots, which is what the
    // kernel answered on a system without them.
    if (g_namespaceState != __NamespaceLoaded) {
        return OS_ENOENT;
    }

    request = __CreateRequest(__AmlOperationPciQuery);
    if (request == NULL) {
        return OS_EOOM;
    }
    request->PciQuery = *query;
    return __SubmitRequest(request, result);
}

oserr_t
AcpiNamespaceListDevices(
    _Out_ struct AcpiNodeList* list)
{
    struct __AmlRequest* request;

    if (list == NULL) {
        return OS_EINVALPARAMS;
    }

    // The namespace step ran before the bus. Without ACPI tables there is no
    // namespace and so no device. A failed namespace has none either, and
    // the bus reports that failure.
    switch (g_namespaceState) {
        case __NamespaceLoaded:
            break;
        case __NamespaceAbsent:
            return OS_ENOENT;
        case __NamespaceFailed:
            return g_namespaceFailure;
        case __NamespaceNotLoaded:
            ERROR("AcpiNamespaceListDevices: the namespace step has not run yet");
            return OS_EINCOMPLETE;
    }

    request = __CreateRequest(__AmlOperationListDevices);
    if (request == NULL) {
        return OS_EOOM;
    }
    return __SubmitRequest(request, list);
}

oserr_t
AcpiNamespaceEvaluate(
    _In_    void*                             device,
    _In_    const char*                       path,
    _InOut_ struct DeviceAcpiEvaluateRequest* call)
{
    struct __AmlRequest* request;

    if (device == NULL || path == NULL || call == NULL) {
        return OS_EINVALPARAMS;
    }

    // The bus only has devices when the namespace was loaded.
    if (g_namespaceState != __NamespaceLoaded) {
        return OS_ENOENT;
    }

    if (strlen(path) >= sizeof(request->Evaluation.Path)) {
        ERROR("AcpiNamespaceEvaluate: the path %s is too long", path);
        return OS_EINVALPARAMS;
    }

    // The request holds its own copy of the input. The caller's request is
    // only written by __TakeResult, once the evaluation is done.
    request = __CreateRequest(__AmlOperationEvaluate);
    if (request == NULL) {
        return OS_EOOM;
    }
    request->Evaluation.Device = device;
    strcpy(request->Evaluation.Path, path);
    request->Evaluation.Call = *call;
    return __SubmitRequest(request, call);
}

oserr_t
AcpiNamespacePowerOffPrepare(void)
{
    struct __AmlRequest* request;

    // Without a loaded namespace there is no _PTS to run and no \_S5 values
    // were given, so the kernel refuses the power-off itself.
    if (g_namespaceState != __NamespaceLoaded) {
        DEBUG("AcpiNamespacePowerOffPrepare: no namespace, nothing to prepare");
        return OS_EOK;
    }

    request = __CreateRequest(__AmlOperationPowerOffPrepare);
    if (request == NULL) {
        return OS_EOOM;
    }
    return __SubmitRequest(request, NULL);
}

int
AcpiNamespaceLoadAbandoned(void)
{
    enum __AmlLoadState load;
    int                 status;

    // Without the AML thread there is no load, and no lock to take.
    if (g_aml.State != __AmlThreadRunning) {
        return 0;
    }

    status = mtx_lock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: taking the AML lock to read the state of the load failed (%i)", status);
        return 0;
    }
    load = g_aml.Load;
    status = mtx_unlock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: releasing the AML lock after reading the state of the load failed (%i)", status);
    }
    return load == __AmlLoadAbandoned;
}

int
AcpiAmlThreadIsCurrent(void)
{
    return g_aml.State == __AmlThreadRunning && usched_job_current() == g_aml.Job;
}
