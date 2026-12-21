/**
 * Copyright 2022, Philip Meulengracht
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
 * Process Service Definitions & Structures
 * - This header describes the base process-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

#ifndef __OS_SERVICES_PROCESS_H__
#define __OS_SERVICES_PROCESS_H__

#include <os/osdefs.h>
#include <os/types/capabilities.h>
#include <os/types/process.h>
#include <time.h>

_CODE_BEGIN

/**
 * @brief Initializes the process configuration to default values.
 * The environment for the new process will per default inherit the
 * current environment.
 */
CRTDECL(OSProcessOptions_t*, OSProcessOptionsNew(void));

/**
 * @brief Frees any resources allocated during the use of OSProcessOptions*
 * functions.
 * @param options The options structure that should be freed.
 */
CRTDECL(void,
OSProcessOptionsDelete(
        _In_ OSProcessOptions_t* options));

/**
 * @brief Sets the process command line arguments that should be provided. The arguments
 * will be prefixed with the path of the program that is being spawned.
 * @param options The options structure to set arguments for.
 * @param arguments The arguments that should be provided for the process.
 */
CRTDECL(void,
OSProcessOptionsSetArguments(
        _In_ OSProcessOptions_t* options,
        _In_ const char*         arguments));

/**
 * @brief Sets the working directory of the process that will be spawned. This will
 * provide the process with a specific starting working directory.
 * @param options The options structure to update.
 * @param workingDirectory The working directory that should be provided for the process.
 */
CRTDECL(void,
OSProcessOptionsSetWorkingDirectory(
        _In_ OSProcessOptions_t* options,
        _In_ const char*         workingDirectory));

/**
 * @brief Sets the environment of the process that will be spawned. If no environment
 * is explicitly specified, it will inherit the current environment.
 * @param options The options structure to update.
 * @param environment The environment that should be provided for the process.
 */
CRTDECL(void,
OSProcessOptionsSetEnvironment(
        _In_ OSProcessOptions_t* options,
        _In_ const char* const*  environment));

/**
 * @brief Selects file descriptors for the next spawn. Keep the descriptor table
 * unchanged while spawn snapshots it. Unsupported selected types fail the spawn.
 *
 * @param options Process options to update.
 * @param flags Combination of PROCESS_INHERIT_* flags.
 * @param stdinDescriptor Source for child descriptor 0 when stdin is selected.
 * @param stdoutDescriptor Source for child descriptor 1 when stdout is selected.
 * @param stderrDescriptor Source for child descriptor 2 when stderr is selected.
 */
CRTDECL(void,
OSProcessOptionsSetInheritance(
    _In_ OSProcessOptions_t* options,
    _In_ unsigned int        flags,
    _In_ int                 stdinDescriptor,
    _In_ int                 stdoutDescriptor,
    _In_ int                 stderrDescriptor));

/**
 * @brief Isolates the process in the provided scope. The scope dictates every resource
 * the process wil have access to. A child scope can be created through the Scope API, in
 * which a process can be isolated.
 * @param options The options structure to update.
 * @param environment The scope that should be provided for the process.
 */
CRTDECL(void,
OSProcessOptionsSetScope(
        _In_ OSProcessOptions_t* options,
        _In_ uuid_t              scope));

/**
 * @brief Provide a memory limit for the process. This memory cannot be exceeded and
 * all memory allocations exceeding this will return NULL pointers.
 * TODO: Should be it's own Limit API entirely, and support many other types of limits.
 * @param options The options structure to update.
 * @param memoryLimit The memory limit in bytes.
 */
CRTDECL(void,
OSProcessOptionsSetMemoryLimit(
        _In_ OSProcessOptions_t* options,
        _In_ size_t              memoryLimit));

/**
 * @brief Spawn a process and return the identity used by authenticated IPC.
 * If options is NULL, inherit the current environment and use default settings
 * without inherited file descriptors or additional capabilities. Set arguments
 * through OSProcessOptionsSetArguments when supplying options. A failed request
 * may have started the child; do not automatically retry a lost reply.
 *
 * @param path Executable path, resolved in the current scope unless options sets one.
 * @param options Process configuration, or NULL for defaults.
 * @param identityOut Receives the process handle and principal only on success.
 * @return OS_EOK on success; otherwise, an error code with identityOut unchanged.
 */
CRTDECL(oserr_t,
OSProcessSpawn(
    _In_     const char*          path,
    _In_Opt_ OSProcessOptions_t*  options,
    _Out_    OSProcessIdentity_t* identityOut));

/**
 * @brief Wait for a process to terminate, and retrieve the exit code of the process.
 *
 * @param handle The handle of the process to wait for.
 * @param timeout The timeout for this operation. If 0 is given the operation returns immediately.
 * @param exitCode If this function returns OS_EOK the exit code will be a valid value.
 * @return OsTimeout if the timeout was reached without the process terminating
 *         OS_EOK if the process has terminated within the given timeout or at the time at the call
 *         OS_EUNKNOWN in any other case.
 */
CRTDECL(oserr_t,
OSProcessJoin(
	_In_  uuid_t handle,
    _In_  size_t timeout,
    _Out_ int*   exitCodeOut));

/**
 * @brief Dispatches a signal to the target process, the target process must be listening to asynchronous signals
 * otherwise the signal is ignored. Both SIGKILL and SIGQUIT will terminate the process in any event, if security
 * checks are passed.
 * @param handle The handle of the target process
 * @param signal The signal that should be sent to the process
 * @return       The status of the operation
 */
CRTDECL(oserr_t,
OSProcessSignal(
    _In_ uuid_t handle,
    _In_ int    signal));

/**
 * @brief Retrieves the current process identifier.
 * @return The ID of the current process.
 */
CRTDECL(uuid_t,
OSProcessCurrentID(void));

/**
 * @brief Signals to the process server that this process is terminating. This does not
 * exit the current process, but it should exit as quickly as possible after invoking this.
 * @param exitCode The exit code this process resulted with.
 * @return The status of the termination.
 */
CRTDECL(oserr_t,
OSProcessTerminate(
        _In_ int exitCode));

/**
 * @brief Retrieves the current process tick base. The tick base is set upon process startup. The
 * frequency can be retrieved by CLOCKS_PER_SEC in time.h
 * @param tickOut Receives the current process tick base.
 * @return OS_EOK on success; otherwise, an error code.
 */
CRTDECL(oserr_t,
OSProcessTickBase(
    _Out_ clock_t* tickOut));

/**
 * @brief Retrieves a copy of the command line that the current process was invoked with.
 * @param buffer The buffer to store the command line in.
 * @param length If buffer is NULL then length will be set the length of the command line. Otherwise
 *               this shall be the max length of the buffer provided. This parameter will also be updated
 *               to the actual length of data stored into the buffer.
 * @return OsInvalidParameters if both parameters are invalid.
 */
CRTDECL(oserr_t,
OSProcessCommandLine(
        _In_    char*   buffer,
        _InOut_ size_t* length));

/**
 * @brief Retrieves the current process name.
 * @param buffer The buffer to store the name in.
 * @param maxLength The maximum number of bytes to be stored in the provided buffer.
 * @return OsInvalidParameters if either of the inputs are nil.
 */
CRTDECL(oserr_t,
OSProcessCurrentName(
        _In_ char*  buffer,
        _In_ size_t maxLength));

/**
 * @brief Retrieves the current assembly directory of a process handle. Use UUID_INVALID for the
 * current process.
 * @param handle Handle of the process to get the assembly directory of.
 * @param buffer The buffer to store the path in.
 * @param maxLength The maximum number of bytes to be stored in the provided buffer.
 * @return OsNotExists if the handle was invalid,
 *         OsInvalidParameters if either of buffer/length are invalid.
 */
CRTDECL(oserr_t,
OSProcessAssemblyDirectory(
        _In_ uuid_t handle,
        _In_ char*  buffer,
        _In_ size_t maxLength));

/**
 * @brief Retrieves the current working directory of a process handle. Use UUID_INVALID for the
 * current process.
 * @param handle Handle of the process to get the working directory of.
 * @param buffer The buffer to store the path in.
 * @param maxLength The maximum number of bytes to be stored in the provided buffer.
 * @return OsNotExists if the handle was invalid,
 *         OsInvalidParameters if either of buffer/length are invalid.
 */
CRTDECL(oserr_t,
OSProcessWorkingDirectory(
        _In_ uuid_t handle,
        _In_ char*  buffer,
        _In_ size_t maxLength));

/**
 * @brief Sets the working directory of the current process.
 * @param path New working directory path.
 * @return OS_EOK on success; otherwise, an error code.
 */
CRTDECL(oserr_t,
OSProcessSetWorkingDirectory(
    _In_ const char* path));

// TODO: OSProcessAssemblyPath
// TODO: OSProcessMemoryLimit

/**
 * @brief Request initial child capabilities. Defaults to zero.
 * @param options Process options to update.
 * @param capabilities Defined capability bits to grant. Nonzero masks require
 * the sender to hold CAPABILITY_GRANT_CAPABILITY when it submits the request.
 * The grant authority permits bits the caller does not itself hold.
 */
CRTDECL(void,
OSProcessOptionsSetCapabilities(
    _In_ OSProcessOptions_t* options,
    _In_ Capabilities_t      capabilities));

/**
 * @brief Asks processd for one child_exited event (protocols/process.gr) when
 * the child is gone. Defaults to false. processd sends the event to the
 * client that sends the spawn request, which is the runtime's client
 * (GetGrachtClient). Register the events of the sys_process protocol on that
 * client to receive it. The event can arrive before OSProcessSpawn returns,
 * when the child ends at once.
 * @param options Process options to update.
 * @param enabled true to ask for the event.
 */
CRTDECL(void,
OSProcessOptionsSetExitEvent(
    _In_ OSProcessOptions_t* options,
    _In_ bool                enabled));

_CODE_END

#endif //!__OS_SERVICES_PROCESS_H__
