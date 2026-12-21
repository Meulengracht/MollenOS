/* MollenOS
 *
 * Copyright 2019, Philip Meulengracht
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
 */

#ifndef __PROCESS_INTERFACE__
#define __PROCESS_INTERFACE__

#include <ds/mstring.h>
#include <gracht/server.h>
#include <os/types/capabilities.h>
#include <ddk/service-caller.h>
#include <os/services/process.h>
#include <os/types/handle.h>
#include <os/types/shm.h>
#include <os/types/grants.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>
#include <time.h>
#include <pe.h>

// forward declarations
struct sys_process_inheritance_input;

/**
 * @brief Lifecycle of a process in phoenix.
 * RUNNING:     The process runs and has not reported an exit code.
 * TERMINATING: The process reported its exit code (PmTerminateProcess) and
 *              joiners have been woken. exit() reports the code before it runs
 *              the exit handlers, so the process may still be running. The
 *              record stays in the process table, so name queries and a crash
 *              report from a failing exit handler still find it.
 * EXITED:      The primary thread is gone, or the process ran longer than
 *              PROCESS_EXIT_TIMEOUT_MS after it reported its exit code. The
 *              record has left the process table and is freed when its last
 *              reference is released.
 */
enum ProcessState {
    ProcessState_RUNNING,
    ProcessState_TERMINATING,
    ProcessState_EXITED
};

/**
 * How often phoenix checks whether a TERMINATING process is gone, and the
 * longest time a TERMINATING record stays in the process table. The timeout
 * bounds the record when the primary thread never ends, or when phoenix
 * cannot look the thread up.
 */
#define PROCESS_EXIT_POLL_MS    100
#define PROCESS_EXIT_TIMEOUT_MS 30000

/**
 * @brief Whether the spawner of a process asked for the child_exited event
 * (exit_event in process_configuration).
 * NONE:      No event is sent when the process is gone.
 * REQUESTED: PmRemoveExitedProcesses sends one child_exited event to the
 *            client that sent the spawn request, when it removes the process
 *            from the process table.
 */
enum ProcessExitEvent {
    ProcessExitEvent_NONE,
    ProcessExitEvent_REQUESTED
};

/**
 * @brief How a process ended, as far as processd knows. The child_exited
 * event carries it as its crashed field.
 * EXIT:  The process reported its exit code, and no crash report came.
 * CRASH: The process sent a crash report (report_crash). The C library sends
 *        one for every fatal signal, a signal from another process included,
 *        and then reports EXIT_FAILURE as its exit code.
 */
enum ProcessEnding {
    ProcessEnding_EXIT,
    ProcessEnding_CRASH
};

/**
 * ExitEvent:       Whether the spawner asked for the child_exited event.
 * ExitEventClient: The client that sent the spawn request. Only used when
 *                  ExitEvent is ProcessExitEvent_REQUESTED.
 */
struct ProcessOptions {
    uuid_t                Scope;
    UInteger64_t          MemoryLimit;
    Capabilities_t        Capabilities;
    const char*           WorkingDirectory;
    uint32_t              InheritationBlockLength;
    uint32_t              EnvironmentBlockLength;
    const void*           DataBuffer;
    enum ProcessExitEvent ExitEvent;
    gracht_conn_t         ExitEventClient;
};

struct ProcessStartupData {
    void*    Buffer;
    uint32_t Length;
};

typedef struct Process {
    OSHandle_t                 handle;
    uuid_t                     primary_thread_id;
    Capabilities_t             capabilities;
    clock_t                    tick_base;
    enum ProcessState          state;
    struct usched_mtx          mutex;
    struct usched_cnd          condition;
    int                        references;
    struct PEImageLoadContext* load_context;
    int                        exit_code;
    struct timespec            exit_deadline;
    enum ProcessEnding         ending;
    enum ProcessExitEvent      exit_event;
    gracht_conn_t              exit_event_client;
    struct ProcessStartupData  startup_data;

    mstring_t* name;
    mstring_t* working_directory;
    mstring_t* assembly_directory;
} Process_t;

/**
 * @brief Initializes the subsystems for managing the running processes.
 */
extern void PmInitialize(void);

/**
 * @brief Initializes the debugger functionality in the process manager.
 */
extern void PmDebuggerInitialize(void);

/**
 * @brief
 *
 * @param path
 * @param bufferOut Receives the allocated file contents. NULL checks existence
 *                  without allocating or reading the contents.
 * @param bufferSizeOut Optionally receives the file size.
 * @return
 */
extern oserr_t
PmBootstrapFindRamdiskFile(
    _In_      mstring_t* path,
    _Out_Opt_ void**     bufferOut,
    _Out_Opt_ size_t*    bufferSizeOut);

/**
 * @brief Authorize the requested initial capabilities before preparing a child.
 * @param caller Authenticated request context, or NULL for an unauthenticated transport.
 * @param capabilities Requested child capability mask; zero needs no grant authority.
 * @return OS_EOK, OS_EINVALPARAMS for unknown bits, or OS_EPERMISSIONS.
 * NULL never grants authority. Service bootstrap uses a separate entry point.
 */
extern oserr_t
PmAuthorizeSpawn(
    _In_ const struct gracht_security_context* caller,
    _In_ Capabilities_t                        capabilities);

/**
 * @brief Spawn a process and return its kernel-assigned security-group identity.
 *
 * @param caller Transport-authenticated request context. NULL carries no authority.
 * @param path Executable path.
 * @param args Process arguments.
 * @param procOpts Validated process configuration and copied startup input.
 * @param resultOut Receives the process handle and principal only on success.
 * @return Creation status; resultOut is unchanged on failure.
 */
extern oserr_t
PmCreateProcess(
    _In_  const struct gracht_security_context* caller,
    _In_  const char*                           path,
    _In_  const char*                           args,
    _In_  struct ProcessOptions*                procOpts,
    _Out_ OSProcessIdentity_t*                  resultOut);

/**
 * @brief Create a service from processd's trusted boot service configuration.
 * Never call this entry point from an IPC handler. The kernel still checks
 * processd's grant capability. No absent or fabricated caller context is used.
 * @param path Service image path.
 * @param args Service arguments.
 * @param procOpts Configuration obtained by internal service discovery.
 * @param handleOut Receives the created process handle.
 * @return Creation status.
 */
oserr_t
PmCreateServiceProcess(
    _In_  const char*            path,
    _In_  const char*            args,
    _In_  struct ProcessOptions* procOpts,
    _Out_ uuid_t*                handleOut);

/**
 * @brief Copies startup data to a token-authorized destination.
 * The decoded transfer must have valid selector fields. The authenticated caller
 * must belong to the selected process's security group before the token is imported.
 *
 * @param caller Transport-authenticated request context.
 * @param threadHandle Primary thread identifying the process.
 * @param destination Validated transfer description.
 * @param processHandleOut Receives the process handle on success.
 * @param bytesWrittenOut Receives the complete payload length on success.
 * @return Transfer or authorization status.
 */
extern oserr_t
PmGetProcessStartupInformation(
    _In_  const struct gracht_security_context* caller,
    _In_  uuid_t                                threadHandle,
    _In_  const SHMTransfer_t*                   destination,
    _Out_ uuid_t*                               processHandleOut,
    _Out_ uint32_t*                             bytesWrittenOut);

/**
 * @brief Builds the immutable startup payload before publishing the process.
 * Call once after loading initial modules and validating the private input.
 *
 * @param process Unpublished process to prepare.
 * @param environment Validated environment block. May be NULL when environmentLength is 0.
 * @param environmentLength Environment block bytes, including the final empty string.
 * @param arguments Complete argument string.
 * @param argumentsLength Argument bytes, including the terminator.
 * @param input Decoded and contract-validated inheritance. Not consumed.
 * @return OS_EOK, or a size, allocation, module-list or import error.
 */
extern oserr_t
PmPrepareStartupInformation(
    _In_ Process_t*                                 process,
    _In_ const char*                                environment,
    _In_ size_t                                     environmentLength,
    _In_ const char*                                arguments,
    _In_ size_t                                     argumentsLength,
    _In_ const struct sys_process_inheritance_input* input);

/**
 * @brief Finds a process by its primary thread and adds a reference under the registry lock.
 * This lookup does not authorize the caller. Release a successful result with PmReleaseProcess.
 * @param threadHandle Primary thread identifying the process.
 * @param processOut Receives the referenced process.
 * @return OS_EOK, OS_ENOENT or OS_EOVERFLOW.
 */
extern oserr_t
PmReferenceProcessByThread(
    _In_  uuid_t      threadHandle,
    _Out_ Process_t** processOut);

/**
 * @brief Releases a process reference and destroys the process after the last release.
 * The caller must not hold the process mutex.
 * @param process Referenced process.
 */
extern void
PmReleaseProcess(
    _In_ Process_t* process);

/**
 * @brief Finds a process by its handle and adds a reference under the registry lock.
 * RUNNING and TERMINATING processes are found. This lookup does not authorize the
 * caller. Release a successful result with PmReleaseProcess.
 * @param handle Process handle.
 * @param processOut Receives the referenced process.
 * @return OS_EOK, OS_ENOENT or OS_EOVERFLOW.
 */
extern oserr_t
PmReferenceProcessByHandle(
    _In_  uuid_t      handle,
    _Out_ Process_t** processOut);

/**
 * @brief Records that the process sent a crash report. The child_exited
 * event of the process then has its crashed field set.
 * @param process Referenced process.
 */
extern void
PmMarkProcessCrashed(
    _In_ Process_t* process);

/**
 * @brief Removes TERMINATING processes whose primary thread is gone, or whose
 * PROCESS_EXIT_TIMEOUT_MS has passed, from the process table. Each removed
 * process becomes EXITED and is freed once its last reference is released.
 * A removed process whose spawner asked for it gets its child_exited event
 * sent here, once, as the process leaves the table on no other path.
 * Only processes that reported their exit (PmTerminateProcess) are checked.
 * A process that ends without that report stays RUNNING in the table for
 * ever and gets no event: for example when the kernel ends its primary thread
 * because the signal stack cannot be written, when it fails before the C
 * library knows its process ID, or when its report to processd fails.
 * The exit watcher job runs this every PROCESS_EXIT_POLL_MS while any process
 * is TERMINATING, and stops when this returns 0.
 * @return The number of processes that are still TERMINATING.
 */
extern int
PmRemoveExitedProcesses(void);

/**
 * @brief Retrieves the process associated by the handle. RUNNING and
 * TERMINATING processes are found. No reference is added, so the pointer is
 * only safe to use while nothing can remove the process.
 *
 * @param[In] handle
 * @return Returns NULL if the handle is invalid.
 */
extern Process_t*
PmGetProcessByHandle(
        _In_ uuid_t handle);

#endif //!__PROCESS_INTERFACE__
