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
 * The setup of the SCI and the SCI job (stage A4, step 2 of
 * docs/acpi-device-bus-design.md, D8). See sci.h for how the work is split
 * between the fast handler, the SCI job and ACPICA.
 *
 * The SCI job is a job of its own, not the AML thread. When firmware holds
 * the global lock, ACPICA's AcpiEvAcquireGlobalLock waits on the AML thread
 * until the global lock event arrives, and only ACPICA's SCI handler
 * delivers that event. On the AML thread it could never run. ACPICA's SCI
 * handler is written to run at interrupt level next to the interpreter. It
 * only takes ACPICA's GPE and hardware locks and queues GPE methods with
 * AcpiOsExecute, which still run on the AML thread.
 *
 * AcpiSciPrepare runs on the startup job, on the main unit of deviced,
 * before the AML thread exists. It only reads the FADT, which the table step
 * has parsed. So the ports of the event blocks are acquired as the port
 * window rule below asks. The SCI event and its I/O set are created there
 * too, as the SCI job that waits on them runs on the main unit. The AML
 * thread has no use for a libc descriptor. It may use one: libc's table of
 * descriptors has a lock (g_stdioObjectsLock).
 */

#include <ddk/interrupts/interrupt.h>
#include <firmware/acpi/acpica.h>
#include <firmware/acpi/sci.h>
#include <os/syslog.h>
#include <os/usched/job.h>

// The PM1 enable bits of the five fixed events ACPICA handles (ACPI 6.5,
// table 4.13): timer, global lock, power button, sleep button and RTC.
#define __PM1_TIMER_ENABLE        0x0001
#define __PM1_GLOBAL_LOCK_ENABLE  0x0020
#define __PM1_POWER_BUTTON_ENABLE 0x0100
#define __PM1_SLEEP_BUTTON_ENABLE 0x0200
#define __PM1_RTC_ENABLE          0x0400
#define __PM1_EVENTS (__PM1_TIMER_ENABLE | __PM1_GLOBAL_LOCK_ENABLE | __PM1_POWER_BUTTON_ENABLE | \
                      __PM1_SLEEP_BUTTON_ENABLE | __PM1_RTC_ENABLE)

// PM1 status and enable are 16-bit registers, each half of the event block.
#define __PM1_REGISTER_WIDTH 2

// The SCI is level triggered, active low and shared, unless a MADT interrupt
// source override says otherwise (ACPI 6.5, 5.2.12.5). The kernel applies an
// override when it reserves the line.
#define __SCI_LINE_FLAGS (INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE | \
                          INTERRUPT_ACPICONFORM_POLARITY | INTERRUPT_ACPICONFORM_SHAREABLE)

/**
 * How far the SCI got. Only Ready routes port accesses and accepts ACPICA's
 * handler.
 */
enum __SciState {
    __SciNotPrepared,
    __SciReady,
    __SciFailed
};

/**
 * What the SCI job does now. AcpiOsWaitEventsComplete waits while it runs
 * ACPICA's handler.
 */
enum __SciJobState {
    __SciJobWaiting,
    __SciJobRunning,
    __SciJobStopped
};

// The page shared with the fast handler. It fills a page of its own, so the
// kernel maps nothing else of deviced for the handler.
static _Alignas(4096) union {
    struct AcpiSciShared Shared;
    uint8_t              Page[4096];
} g_sciPage;

/**
 * ACPICA's SCI handler as the SCI job copied it for one round, so a handler
 * that is removed meanwhile is not read again.
 */
struct __SciHandler {
    ACPI_OSD_HANDLER Routine;
    void*            Context;
};

static struct {
    enum __SciState     State;
    struct AcpiSciState Registers;
    DeviceInterrupt_t   Interrupt;
    struct AcpiSciEvent Event;
    uuid_t              Job;
    // Lock guards Routine, Context and JobState. Idle is signalled when the
    // job stops running ACPICA's handler.
    mtx_t               Lock;
    cnd_t               Idle;
    ACPI_OSD_HANDLER    Routine;
    void*               Context;
    enum __SciJobState  JobState;
    uint32_t            FailuresLogged;
} g_sci = { .State = __SciNotPrepared, .Event = { -1, -1 }, .Job = UUID_INVALID };

_Static_assert(sizeof(struct AcpiSciShared) <= sizeof(g_sciPage.Page), "the SCI page must fit in one page");

// Releases the SCI lock. A failure is logged, as there is nothing else to do.
static void
__UnlockSci(void)
{
    int status = mtx_unlock(&g_sci.Lock);
    if (status != thrd_success) {
        ERROR("acpi: SCI: releasing the SCI lock failed (%i)", status);
    }
}

/******************************************************************************
 * The SCI job.
 *****************************************************************************/

// Takes the event counter that the fast handler raised.
static void
__TakeSignal(
    _In_ void* context)
{
    _CRT_UNUSED(context);
    AcpiSciEventTake(&g_sci.Event);
}

// Runs ACPICA's SCI handler (AcpiEvSciXruptHandler), and logs failures the
// fast handler counted since the last round.
static void
__RunHandler(
    _In_ void* context)
{
    struct __SciHandler* handler = context;
    uint32_t             failures;
    UINT32               result;

    failures = atomic_load(&g_sciPage.Shared.Failures);
    if (failures != g_sci.FailuresLogged) {
        ERROR("acpi: SCI: the fast handler failed %u times to write an enable register or to signal",
              failures - g_sci.FailuresLogged);
        g_sci.FailuresLogged = failures;
    }

    result = handler->Routine(handler->Context);
    if (result != ACPI_INTERRUPT_HANDLED) {
        TRACE("acpi: SCI: ACPICA found no event to dispatch");
    }
}

// Sets the state of the job and wakes those that wait for it to be idle.
static void
__SetJobState(
    _In_ enum __SciJobState state)
{
    int status;

    status = mtx_lock(&g_sci.Lock);
    if (status != thrd_success) {
        ERROR("acpi: SCI: taking the SCI lock failed (%i)", status);
        return;
    }
    g_sci.JobState = state;
    status = cnd_broadcast(&g_sci.Idle);
    if (status != thrd_success) {
        ERROR("acpi: SCI: waking the waiters of the SCI job failed (%i)", status);
    }
    __UnlockSci();
}

// Steps of one wakeup:
// 1. Wait on the I/O set until the fast handler signals.
// 2. Until ACPICA's handler is installed, take the signal and leave the
//    events masked. AcpiSciInstallHandler gives them back.
// 3. Otherwise run one round (rule 4): take the signal, run ACPICA's
//    handler, give the masked bits back.
// A failed wait stops the job with an error line. The events it would have
// handled then stay masked, so the line can't storm.
static void
__SciJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __SciHandler handler;
    struct AcpiSciRound round = { .TakeSignal = __TakeSignal, .RunHandler = __RunHandler, .Context = &handler };
    oserr_t             waitStatus;
    int                 status;

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    for (;;) {
        waitStatus = AcpiSciEventWait(&g_sci.Event);
        if (waitStatus != OS_EOK) {
            ERROR("acpi: SCI: the SCI job stops, ACPI events stay masked");
            __SetJobState(__SciJobStopped);
            return;
        }

        status = mtx_lock(&g_sci.Lock);
        if (status != thrd_success) {
            ERROR("acpi: SCI: taking the SCI lock failed (%i), ACPI events stop", status);
            __SetJobState(__SciJobStopped);
            return;
        }
        handler.Routine = g_sci.Routine;
        handler.Context = g_sci.Context;
        if (handler.Routine != NULL) {
            g_sci.JobState = __SciJobRunning;
        }
        __UnlockSci();

        if (handler.Routine == NULL) {
            __TakeSignal(NULL);
            continue;
        }
        AcpiSciRegistersRunRound(&g_sci.Registers, &round);
        __SetJobState(__SciJobWaiting);
    }
}

/******************************************************************************
 * The setup.
 *****************************************************************************/

/**
 * @brief Adds one event block of the FADT and its registers to the shared
 * page: one PM1 register, or one register per byte of a GPE block. A block
 * of length 0 is not used and is skipped.
 *
 * @param name    Name of the block, for the log.
 * @param address The block's generic address from the FADT.
 * @param length  The block's length in bytes from the FADT.
 * @param pm1     Non-zero for a PM1 event block, zero for a GPE block.
 * @return OS_EOK, or OS_ENOTSUPPORTED when the block is not in I/O ports, has
 *         an odd length or does not fit in the shared page (logged).
 */
static oserr_t
__AddBlock(
    _In_ const char*                 name,
    _In_ const ACPI_GENERIC_ADDRESS* address,
    _In_ UINT8                       length,
    _In_ int                         pm1)
{
    struct AcpiSciBlock*    block;
    struct AcpiSciRegister* reg;
    uint32_t                half = length / 2u;
    uint32_t                count = pm1 ? 1 : half;
    uint32_t                blockIndex = g_sci.Registers.BlockCount;

    if (length == 0 || address->Address == 0) {
        return OS_EOK;
    }
    if (address->SpaceId != ACPI_ADR_SPACE_SYSTEM_IO || address->Address + length > 0x10000) {
        WARNING("acpi: ACPI events are off: the %s block at 0x%llx (space %u) is not in I/O ports",
                name, (unsigned long long)address->Address, address->SpaceId);
        return OS_ENOTSUPPORTED;
    }
    if (length % 2 != 0 || (pm1 && half < __PM1_REGISTER_WIDTH)) {
        WARNING("acpi: ACPI events are off: the %s block at 0x%llx has a length of %u",
                name, (unsigned long long)address->Address, length);
        return OS_ENOTSUPPORTED;
    }
    if (g_sciPage.Shared.RegisterCount + count > ACPI_SCI_MAX_REGISTERS) {
        WARNING("acpi: ACPI events are off: more than %u event registers", ACPI_SCI_MAX_REGISTERS);
        return OS_ENOTSUPPORTED;
    }

    block = &g_sci.Registers.Blocks[g_sci.Registers.BlockCount++];
    block->Base = (uint16_t)address->Address;
    block->Length = length;

    for (uint32_t i = 0; i < count; i++) {
        reg = &g_sciPage.Shared.Registers[g_sciPage.Shared.RegisterCount++];
        reg->Block = (uint8_t)blockIndex;
        reg->Width = pm1 ? __PM1_REGISTER_WIDTH : 1;
        reg->StatusOffset = (uint16_t)i;
        reg->EnableOffset = (uint16_t)(half + i);
        reg->Events = pm1 ? __PM1_EVENTS : 0xFF;
    }
    return OS_EOK;
}

/**
 * @brief Registers and acquires the window of every block, then reads the
 * enable values that firmware left into Shadow. No fast handler runs yet.
 *
 * The port window rule of deviced. On x86 the kernel keeps one map of the
 * I/O ports a process may use. Acquiring a window updates that map and the
 * map of the processor that acquires it, and every other processor loads
 * the map only when it switches to a thread of deviced. The kernel also
 * copies a stale map in when a port access faults and runs the access again
 * (kernel/arch/x86/interrupts/tss.c). deviced still keeps to this rule,
 * so it never depends on that fault:
 *
 *   A port window is acquired either by the execution unit that uses it, or
 *   while the other unit that will use it is asleep in the kernel. A unit
 *   reloads the port map only when its thread is switched in.
 *
 * deviced has two units: the main unit (every job but one) and the AML
 * thread (namespace.c). These windows are used by both: by the SCI job on
 * the main unit and by AML through AcpiSciPortAccess. They are acquired on
 * the main unit before the AML thread is created, so its kernel thread
 * loads the map with them when it first runs. The SCI job on the main unit
 * touches no other port: ACPICA's SCI handler reads and writes only the PM1
 * and GPE registers of these blocks (deviced installs no GPE block devices
 * and no SCI handlers of its own), and the other port windows of AML are
 * acquired and used on the AML thread (osvaliuxf.c). The ports of the
 * legacy PCI host follow the rule through pci-config.c.
 *
 * @param windowCount Receives the number of windows registered and acquired,
 *                    also on failure, for __ReleaseWindows.
 * @return OS_EOK, or the error of the registration (logged).
 */
static oserr_t
__AcquireWindows(
    _Out_ uint32_t* windowCount)
{
    struct AcpiSciBlock*    block;
    struct AcpiSciRegister* reg;
    oserr_t                 status;
    oserr_t                 cleanup;

    *windowCount = 0;
    for (uint32_t i = 0; i < g_sci.Registers.BlockCount; i++) {
        block = &g_sci.Registers.Blocks[i];
        status = DeviceIoCreatePort(&block->Io, block->Base, block->Length);
        if (status != OS_EOK) {
            WARNING("acpi: ACPI events are off: registering ports 0x%x-0x%x failed: %u",
                    block->Base, block->Base + block->Length - 1, status);
            return status;
        }
        status = DeviceIoAcquire(&block->Io);
        if (status != OS_EOK) {
            WARNING("acpi: ACPI events are off: acquiring ports 0x%x-0x%x failed: %u",
                    block->Base, block->Base + block->Length - 1, status);
            cleanup = DeviceIoDestroy(&block->Io);
            if (cleanup != OS_EOK) {
                ERROR("acpi: SCI: removing the registration of ports 0x%x failed: %u", block->Base, cleanup);
            }
            return status;
        }
        (*windowCount)++;
    }

    for (uint32_t i = 0; i < g_sciPage.Shared.RegisterCount; i++) {
        reg = &g_sciPage.Shared.Registers[i];
        atomic_store(&reg->Shadow, (uint16_t)DeviceIoRead(&g_sci.Registers.Blocks[reg->Block].Io,
                                                          reg->EnableOffset, reg->Width));
        atomic_store(&reg->Masked, 0);
    }
    return OS_EOK;
}

// Releases and removes the first count windows. Used when the setup fails.
static void
__ReleaseWindows(
    _In_ uint32_t count)
{
    struct AcpiSciBlock* block;
    oserr_t              status;

    for (uint32_t i = 0; i < count; i++) {
        block = &g_sci.Registers.Blocks[i];
        status = DeviceIoRelease(&block->Io);
        if (status != OS_EOK) {
            ERROR("acpi: SCI: releasing ports 0x%x failed: %u", block->Base, status);
            continue;
        }
        status = DeviceIoDestroy(&block->Io);
        if (status != OS_EOK) {
            ERROR("acpi: SCI: removing the registration of ports 0x%x failed: %u", block->Base, status);
        }
    }
}

/**
 * @brief Reserves the SCI line with the fast handler, its resources and the
 * event, and enables it.
 *
 * @return OS_EOK, or the error of the step that failed (logged). On failure
 *         the reservation is gone.
 */
static oserr_t
__EnableInterrupt(void)
{
    uint32_t count;
    oserr_t  status;
    oserr_t  cleanup;

    DeviceInterruptInitialize(&g_sci.Interrupt, NULL);
    g_sci.Interrupt.Line.Line = (int)AcpiGbl_FADT.SciInterrupt;
    g_sci.Interrupt.Line.Pin = INTERRUPT_NONE;
    g_sci.Interrupt.Line.AcpiConform = __SCI_LINE_FLAGS;

    status = DeviceInterruptAllocate(&g_sci.Interrupt, 1, 1, &count);
    if (status != OS_EOK) {
        WARNING("acpi: ACPI events are off: reserving the SCI on IRQ %u failed: %u",
                AcpiGbl_FADT.SciInterrupt, status);
        return status;
    }

    status = DeviceInterruptSetDescriptor(&g_sci.Interrupt, 0, g_sci.Event.Descriptor);
    if (status != OS_EOK) {
        WARNING("acpi: ACPI events are off: giving the SCI its event failed: %u", status);
        goto failure;
    }
    for (uint32_t i = 0; i < g_sci.Registers.BlockCount; i++) {
        status = DeviceInterruptAddIoResource(&g_sci.Interrupt, 0, &g_sci.Registers.Blocks[i].Io);
        if (status != OS_EOK) {
            WARNING("acpi: ACPI events are off: giving the SCI the ports at 0x%x failed: %u",
                    g_sci.Registers.Blocks[i].Base, status);
            goto failure;
        }
    }
    status = DeviceInterruptAddMemoryResource(&g_sci.Interrupt, 0, (uintptr_t)&g_sciPage.Shared, sizeof(g_sciPage.Shared), 0);
    if (status != OS_EOK) {
        WARNING("acpi: ACPI events are off: giving the SCI its shared page failed: %u", status);
        goto failure;
    }
    status = DeviceInterruptSetHandler(&g_sci.Interrupt, 0, AcpiSciFastHandler);
    if (status != OS_EOK) {
        WARNING("acpi: ACPI events are off: setting the SCI handler failed: %u", status);
        goto failure;
    }
    status = DeviceInterruptEnable(&g_sci.Interrupt);
    if (status != OS_EOK) {
        WARNING("acpi: ACPI events are off: enabling the SCI on IRQ %u failed: %u",
                AcpiGbl_FADT.SciInterrupt, status);
        goto failure;
    }
    return OS_EOK;

failure:
    cleanup = DeviceInterruptDestroy(&g_sci.Interrupt);
    if (cleanup != OS_EOK) {
        ERROR("acpi: SCI: releasing the SCI reservation failed: %u", cleanup);
    }
    return status;
}

// Steps, in the order of the fast handler's needs:
// 1. The event blocks and their registers (in I/O ports only).
// 2. The lock of the job and the write lock of the protocol.
// 3. The windows, and Shadow from what firmware left.
// 4. The event and its I/O set, then the interrupt. From here the fast
//    handler can run. It masks what is pending and signals.
// 5. The SCI job. It keeps events masked until ACPICA's handler comes.
// A failed step undoes the earlier ones, so deviced goes on with events off.
oserr_t
AcpiSciPrepare(void)
{
    struct usched_job_parameters parameters;
    uint32_t                     windows = 0;
    oserr_t                      status;
    int                          result;

    if (g_sci.State != __SciNotPrepared) {
        return g_sci.State == __SciReady ? OS_EOK : OS_ENOTSUPPORTED;
    }
    g_sci.State = __SciFailed;

#if defined(__i386__) || defined(__amd64__)
    g_sci.Registers.Shared = &g_sciPage.Shared;
    status = __AddBlock("PM1a event", &AcpiGbl_FADT.XPm1aEventBlock, AcpiGbl_FADT.Pm1EventLength, 1);
    if (status == OS_EOK && g_sci.Registers.BlockCount == 0) {
        WARNING("acpi: ACPI events are off: the FADT has no PM1a event block");
        status = OS_ENOTSUPPORTED;
    }
    if (status == OS_EOK) {
        status = __AddBlock("PM1b event", &AcpiGbl_FADT.XPm1bEventBlock, AcpiGbl_FADT.Pm1EventLength, 1);
    }
    if (status == OS_EOK) {
        status = __AddBlock("GPE0", &AcpiGbl_FADT.XGpe0Block, AcpiGbl_FADT.Gpe0BlockLength, 0);
    }
    if (status == OS_EOK) {
        status = __AddBlock("GPE1", &AcpiGbl_FADT.XGpe1Block, AcpiGbl_FADT.Gpe1BlockLength, 0);
    }
    if (status != OS_EOK) {
        return status;
    }
#else
    WARNING("acpi: ACPI events are off: this architecture has no I/O ports for the SCI");
    return OS_ENOTSUPPORTED;
#endif

    result = mtx_init(&g_sci.Lock, mtx_plain);
    if (result != thrd_success) {
        ERROR("acpi: ACPI events are off: creating the SCI lock failed (%i)", result);
        return OS_EUNKNOWN;
    }
    result = mtx_init(&g_sci.Registers.WriteLock, mtx_plain);
    if (result != thrd_success) {
        ERROR("acpi: ACPI events are off: creating the SCI write lock failed (%i)", result);
        return OS_EUNKNOWN;
    }
    result = cnd_init(&g_sci.Idle);
    if (result != thrd_success) {
        ERROR("acpi: ACPI events are off: creating the SCI condition failed (%i)", result);
        return OS_EUNKNOWN;
    }

    status = __AcquireWindows(&windows);
    if (status != OS_EOK) {
        goto release;
    }
    status = AcpiSciEventCreate(&g_sci.Event);
    if (status != OS_EOK) {
        goto release;
    }
    status = __EnableInterrupt();
    if (status != OS_EOK) {
        AcpiSciEventDestroy(&g_sci.Event);
        goto release;
    }

    // The state must be Ready before the job runs: from here ACPICA's port
    // accesses to the blocks go through the protocol. The SCI job runs
    // ACPICA's SCI handler, so it gets the stack of the jobs that run ACPICA
    // (ACPI_JOB_STACK_BYTES). It stays on the main unit.
    g_sci.JobState = __SciJobWaiting;
    g_sci.State = __SciReady;
    usched_job_parameters_init(&parameters);
    parameters.stack_size = ACPI_JOB_STACK_BYTES;
    g_sci.Job = usched_job_queue3(__SciJob, NULL, &parameters);
    if (g_sci.Job == UUID_INVALID) {
        // The interrupt stays: the fast handler keeps the line quiet by
        // masking, and the blocks must keep going through the protocol.
        ERROR("acpi: SCI: starting the SCI job with a %u KiB stack failed, ACPI events stay masked",
              ACPI_JOB_STACK_BYTES / 1024U);
        g_sci.JobState = __SciJobStopped;
        return OS_EOK;
    }

    DEBUG("acpi: SCI on IRQ %u, %u event blocks, %u event registers", AcpiGbl_FADT.SciInterrupt,
          g_sci.Registers.BlockCount, g_sciPage.Shared.RegisterCount);
    return OS_EOK;

release:
    __ReleaseWindows(windows);
    return status;
}

/******************************************************************************
 * The calls of the OS layer (acvaliu.h).
 *****************************************************************************/

ACPI_STATUS
AcpiSciPortAccess(
    ACPI_IO_ADDRESS address,
    UINT32          width,
    UINT32*         value,
    int             write)
{
    oserr_t status;

    if (g_sci.State != __SciReady) {
        return AE_NOT_FOUND;
    }

    status = AcpiSciRegistersAccess(&g_sci.Registers, (uint32_t)address, width, value, write);
    switch (status) {
        case OS_EOK:
            return AE_OK;
        case OS_ENOENT:
            return AE_NOT_FOUND;
        case OS_EINVALPARAMS:
            return AE_AML_ILLEGAL_ADDRESS;
        default:
            return AE_ERROR;
    }
}

ACPI_STATUS
AcpiSciInstallHandler(
    UINT32           interruptNumber,
    ACPI_OSD_HANDLER routine,
    void*            context)
{
    int status;

    if (g_sci.State != __SciReady) {
        ERROR("AcpiOsInstallInterruptHandler: interrupt %u: the SCI is not prepared", interruptNumber);
        return AE_NOT_EXIST;
    }
    if (interruptNumber != AcpiGbl_FADT.SciInterrupt || routine == NULL) {
        ERROR("AcpiOsInstallInterruptHandler: interrupt %u is not the SCI (IRQ %u)",
              interruptNumber, AcpiGbl_FADT.SciInterrupt);
        return AE_BAD_PARAMETER;
    }

    status = mtx_lock(&g_sci.Lock);
    if (status != thrd_success) {
        ERROR("AcpiOsInstallInterruptHandler: taking the SCI lock failed (%i)", status);
        return AE_ERROR;
    }
    if (g_sci.Routine != NULL) {
        __UnlockSci();
        return AE_ALREADY_EXISTS;
    }
    g_sci.Routine = routine;
    g_sci.Context = context;
    __UnlockSci();

    // Events that were masked before the handler came go back now. One that
    // is still pending raises the line again, and the job hands it to ACPICA.
    AcpiSciRegistersGiveBack(&g_sci.Registers);
    return AE_OK;
}

ACPI_STATUS
AcpiSciRemoveHandler(
    UINT32           interruptNumber,
    ACPI_OSD_HANDLER routine)
{
    int status;

    if (g_sci.State != __SciReady || interruptNumber != AcpiGbl_FADT.SciInterrupt) {
        return AE_NOT_EXIST;
    }

    status = mtx_lock(&g_sci.Lock);
    if (status != thrd_success) {
        ERROR("AcpiOsRemoveInterruptHandler: taking the SCI lock failed (%i)", status);
        return AE_ERROR;
    }
    if (g_sci.Routine != routine) {
        __UnlockSci();
        return AE_NOT_EXIST;
    }
    g_sci.Routine = NULL;
    g_sci.Context = NULL;
    __UnlockSci();

    // The fast handler stays and keeps masking. The job may still run the
    // old routine, so this waits for it.
    AcpiSciWaitIdle();
    return AE_OK;
}

void
AcpiSciWaitIdle(void)
{
    int status;

    // The job itself can't wait for its own round.
    if (g_sci.State != __SciReady || usched_job_current() == g_sci.Job) {
        return;
    }

    status = mtx_lock(&g_sci.Lock);
    if (status != thrd_success) {
        ERROR("acpi: SCI: taking the SCI lock to wait for the SCI job failed (%i)", status);
        return;
    }
    while (g_sci.JobState == __SciJobRunning) {
        status = cnd_wait(&g_sci.Idle, &g_sci.Lock);
        if (status != thrd_success) {
            ERROR("acpi: SCI: waiting for the SCI job failed (%i)", status);
            break;
        }
    }
    __UnlockSci();
}
