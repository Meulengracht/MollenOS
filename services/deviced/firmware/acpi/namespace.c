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
 * The AML thread is a C11 thread (a job of the userspace scheduler on Vali).
 * It owns two queues, both guarded by one lock and one condition variable:
 *   requests  from other jobs. The caller waits until its request is done.
 *   work      from ACPICA itself (AcpiOsExecute), run between requests.
 * The thread is started by the first AcpiNamespaceStart and runs for the
 * lifetime of deviced.
 */

#include <firmware/acpi/acpica.h>
#include <firmware/acpi/devices.h>
#include <firmware/acpi/events.h>
#include <firmware/acpi/namespace.h>
#include <firmware/acpi/pci.h>
#include <firmware/acpi/sci.h>
#include <firmware/acpi/sleep.h>
#include <firmware/acpi/tables.h>
#include <os/syslog.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>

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
    __AmlOperationPowerOffPrepare
};

/**
 * Where a request is. The caller waits until it is done.
 */
enum __AmlRequestState {
    __AmlRequestQueued,
    __AmlRequestDone
};

/**
 * One request to the AML thread. The caller fills Operation and the input,
 * queues it and waits until State is done, then reads Status and the output.
 * The request lives on the caller's stack.
 */
struct __AmlRequest {
    enum __AmlOperation        Operation;
    const struct AcpiPciQuery* PciQuery;
    union AcpiPciResult*       PciResult;
    struct AcpiNodeList*       Devices;
    oserr_t                    Status;
    enum __AmlRequestState     State;
    struct __AmlRequest*       Next;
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

static struct {
    enum __AmlThreadState State;
    thrd_t                Thread;
    mtx_t                 Lock;
    cnd_t                 Signal;
    struct __AmlRequest*  RequestHead;
    struct __AmlRequest*  RequestTail;
    struct __AmlWork*     WorkHead;
    struct __AmlWork*     WorkTail;
    uint32_t              WorkRunning;
} g_aml = { .State = __AmlThreadNotStarted };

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
 *    FADT that is not hardware-reduced, the SCI (sci.c): it takes the PM1
 *    and GPE event blocks before AML can touch their ports.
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
 * @return OS_EOK, or OS_ENOTSUPPORTED when a step up to 5 failed. The error
 *         is logged.
 */
static oserr_t
__LoadNamespace(void)
{
    ACPI_STATUS status;
    oserr_t     sciStatus;

    // Count failing methods from the start, so methods that run while the
    // tables load are counted too.
    status = AcpiInstallExceptionHandler(__CountMethodFailure);
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: installing the method failure counter failed, the counts will be 0: %s",
                AcpiFormatException(status));
    }

    AcpiPciInitializeConfig();

    // A failure is logged by AcpiSciPrepare with the reason, and the events
    // stay off.
    sciStatus = OS_ENOTSUPPORTED;
    if (!AcpiGbl_ReducedHardware) {
        sciStatus = AcpiSciPrepare();
    }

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

    status = AcpiInitializeObjects(ACPI_FULL_INITIALIZATION);
    if (ACPI_FAILURE(status)) {
        ERROR("acpi: AcpiInitializeObjects failed: %s", AcpiFormatException(status));
        return OS_ENOTSUPPORTED;
    }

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
    }

    __LogSummary();

    // A root list that is rejected is logged by the scan, and the PCI step
    // then finds no roots, as with a broken DSDT before.
    AcpiPciScan();
    return OS_EOK;
}

/******************************************************************************
 * The AML thread and its queues.
 *****************************************************************************/

static void
__RunRequest(
    _InOut_ struct __AmlRequest* request)
{
    switch (request->Operation) {
        case __AmlOperationLoadNamespace:
            request->Status = __LoadNamespace();
            return;
        case __AmlOperationPciQuery:
            request->Status = AcpiPciQuery(request->PciQuery, request->PciResult);
            return;
        case __AmlOperationListDevices:
            request->Status = AcpiDevicesCollect(request->Devices);
            return;
        case __AmlOperationPowerOffPrepare:
            request->Status = AcpiSleepPowerOffPrepare();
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

static int
__AmlThread(
    _In_ void* argument)
{
    struct __AmlRequest* request;
    int                  status;

    _CRT_UNUSED(argument);

    status = mtx_lock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: the AML thread could not take its lock (%i) and stops", status);
        return status;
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

        status = mtx_unlock(&g_aml.Lock);
        if (status != thrd_success) {
            ERROR("acpi: releasing the AML lock failed (%i)", status);
        }

        __RunRequest(request);

        status = mtx_lock(&g_aml.Lock);
        if (status != thrd_success) {
            ERROR("acpi: taking the AML lock failed (%i)", status);
        }

        // Once State is done and the lock is dropped, the caller may return
        // and its request is gone.
        request->State = __AmlRequestDone;
        status = cnd_broadcast(&g_aml.Signal);
        if (status != thrd_success) {
            ERROR("acpi: waking the AML waiters failed (%i)", status);
        }
    }
    return 0;
}

/**
 * @brief Creates the lock, the condition variable and the AML thread.
 *
 * @return OS_EOK, or OS_EUNKNOWN when one of them could not be created. The
 *         error is logged, and the thread is never started again.
 */
static oserr_t
__StartAmlThread(void)
{
    int status;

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

    // The state is set before the thread starts, so work that ACPICA queues
    // from the thread's first request is accepted.
    g_aml.State = __AmlThreadRunning;
    status = thrd_create(&g_aml.Thread, __AmlThread, NULL);
    if (status != thrd_success) {
        ERROR("acpi: starting the AML thread failed (%i)", status);
        g_aml.State = __AmlThreadFailed;
        cnd_destroy(&g_aml.Signal);
        mtx_destroy(&g_aml.Lock);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

/**
 * @brief Queues a request for the AML thread and waits until it is done.
 *
 * @param request The request, with Operation and its input filled in.
 * @return The Status of the request, or OS_EUNKNOWN when the request could
 *         not be queued. The error is logged.
 */
static oserr_t
__SubmitRequest(
    _InOut_ struct __AmlRequest* request)
{
    int status;

    if (g_aml.State != __AmlThreadRunning) {
        ERROR("acpi: the AML thread is not running, request %u refused", request->Operation);
        return OS_EUNKNOWN;
    }

    request->State = __AmlRequestQueued;
    request->Next = NULL;

    status = mtx_lock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: taking the AML lock for request %u failed (%i)", request->Operation, status);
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

    // The thread still holds a pointer to the request until State is done,
    // so the wait goes on even when waiting fails.
    while (request->State != __AmlRequestDone) {
        status = cnd_wait(&g_aml.Signal, &g_aml.Lock);
        if (status != thrd_success) {
            ERROR("acpi: waiting for request %u failed (%i)", request->Operation, status);
        }
    }

    status = mtx_unlock(&g_aml.Lock);
    if (status != thrd_success) {
        ERROR("acpi: releasing the AML lock after request %u failed (%i)", request->Operation, status);
    }
    return request->Status;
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
    if (thrd_equal(thrd_current(), g_aml.Thread)) {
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
    struct __AmlRequest request = { .Operation = __AmlOperationLoadNamespace };
    oserr_t             status;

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

    status = __StartAmlThread();
    if (status == OS_EOK) {
        status = __SubmitRequest(&request);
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
    struct __AmlRequest request = { .Operation = __AmlOperationPciQuery };

    if (query == NULL || result == NULL) {
        return OS_EINVALPARAMS;
    }

    // Without a loaded namespace there are no PCI roots, which is what the
    // kernel answered on a system without them.
    if (g_namespaceState != __NamespaceLoaded) {
        return OS_ENOENT;
    }

    request.PciQuery = query;
    request.PciResult = result;
    return __SubmitRequest(&request);
}

oserr_t
AcpiNamespaceListDevices(
    _Out_ struct AcpiNodeList* list)
{
    struct __AmlRequest request = { .Operation = __AmlOperationListDevices };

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

    request.Devices = list;
    return __SubmitRequest(&request);
}

oserr_t
AcpiNamespacePowerOffPrepare(void)
{
    struct __AmlRequest request = { .Operation = __AmlOperationPowerOffPrepare };

    // Without a loaded namespace there is no _PTS to run and no \_S5 values
    // were given, so the kernel refuses the power-off itself.
    if (g_namespaceState != __NamespaceLoaded) {
        DEBUG("AcpiNamespacePowerOffPrepare: no namespace, nothing to prepare");
        return OS_EOK;
    }
    return __SubmitRequest(&request);
}

int
AcpiAmlThreadIsCurrent(void)
{
    return g_aml.State == __AmlThreadRunning && thrd_equal(thrd_current(), g_aml.Thread);
}
