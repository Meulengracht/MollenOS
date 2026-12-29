/**
 * Copyright 2017, Philip Meulengracht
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
 * Threading Support Interface
 * - Shared kernel threading and register-context hooks implemented by each
 *   architecture.
 */

#ifndef __VALI_ARCH_THREAD_H__
#define __VALI_ARCH_THREAD_H__

#include <os/osdefs.h>
#include <os/context.h>

DECL_STRUCT(Thread);
DECL_STRUCT(SystemCpuCore);

/**
 * @brief Initializes architecture-specific state for a newly allocated thread.
 *
 * @param thread Thread to initialize.
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchThreadInitialize(
    _In_ Thread_t* thread);

/**
 * @brief Destroys architecture-specific resources allocated for a thread.
 *
 * @param thread Thread to clean up.
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchThreadDestroy(
    _In_ Thread_t* thread);

/**
 * @brief Records the user-space TLS page address for a thread before entering
 * user mode.
 *
 * Architectures that store the user TLS pointer in a register (AArch64) save
 * tlsAddress in ArchThreadBlock_t and clear the page. Other architectures do
 * nothing.
 *
 * @param thread     Thread entering user mode.
 * @param tlsAddress Mapped virtual address of the thread's TLS page.
 */
KERNELAPI void KERNELABI
ArchThreadSetUserTls(
    _In_ Thread_t* thread,
    _In_ uintptr_t tlsAddress);

/**
 * @brief Yields the current thread to the scheduler.
 */
KERNELAPI void KERNELABI
ArchThreadYield(void);

/**
 * @brief Saves architecture state when switching away from a thread.
 *
 * @param thread Outgoing thread.
 */
KERNELAPI void KERNELABI
ArchThreadLeave(
    _In_ Thread_t* thread);

/**
 * @brief Restores architecture state when switching to a thread.
 *
 * @param cpuCore Calling CPU core.
 * @param thread  Incoming thread.
 */
KERNELAPI void KERNELABI
ArchThreadEnter(
    _In_ SystemCpuCore_t* cpuCore,
    _In_ Thread_t*        thread);

/**
 * @brief Initializes the idle context from the current boot stack.
 *
 * @return Pointer to the initialized idle context.
 */
KERNELAPI Context_t* KERNELABI
ArchThreadContextIdle(void);

/**
 * @brief Allocates and creates a thread execution context.
 *
 * @param contextType THREADING_CONTEXT_* identifier.
 * @param contextSize Stack size in bytes for the context.
 * @return Created context pointer, or NULL on failure.
 */
KERNELAPI Context_t* KERNELABI
ArchThreadContextCreate(
    _In_ int    contextType,
    _In_ size_t contextSize);

/**
 * @brief Duplicates a context pair for a forked thread.
 *
 * @param baseContext    Base context to fork.
 * @param returnContext  Context holding return registers.
 * @param contextType    THREADING_CONTEXT_* identifier.
 * @param contextSize    Stack size in bytes.
 * @param baseContextOut Receives the new base context.
 * @param contextOut     Receives the new active context.
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchThreadContextFork(
    _In_  Context_t*  baseContext,
    _In_  Context_t*  returnContext,
    _In_  int         contextType,
    _In_  size_t      contextSize,
    _Out_ Context_t** baseContextOut,
    _Out_ Context_t** contextOut);

/**
 * @brief Destroys a thread context and frees its resources.
 *
 * @param context     Context to destroy.
 * @param contextType THREADING_CONTEXT_* identifier.
 * @param contextSize Stack size in bytes.
 */
KERNELAPI void KERNELABI
ArchThreadContextDestroy(
    _In_ Context_t* context,
    _In_ int        contextType,
    _In_ size_t     contextSize);

/**
 * @brief Resets an existing context to start at address with argument.
 *
 * @param context     Context to reset.
 * @param contextType THREADING_CONTEXT_* identifier.
 * @param address     Entry point address.
 * @param argument    First argument passed to entry.
 */
KERNELAPI void KERNELABI
ArchThreadContextReset(
    _In_ Context_t* context,
    _In_ int        contextType,
    _In_ uintptr_t  address,
    _In_ uintptr_t  argument);

/**
 * @brief Redirects a saved userspace context to an interceptor on return.
 *
 * Copies the current context to the user stack (or temporaryStack) using
 * MemorySpaceTryCopyToUser. The owning thread's memory space must be active.
 * Never blocks. Leaves context unchanged on failure.
 *
 * @param context        Saved userspace context to redirect.
 * @param temporaryStack Top of alternate stack, or 0 for the current user stack.
 * @param address        Entry address of the interceptor.
 * @param argument0      First extra argument.
 * @param argument1      Second extra argument.
 * @param argument2      Third extra argument.
 * @return OS_EOK, OS_EBUSY if the mapping lock is held, or OS_EINVALPARAMS if
 *         the stack cannot hold the frame.
 */
KERNELAPI oserr_t KERNELABI
ArchThreadContextPushInterceptor(
    _In_ Context_t* context,
    _In_ uintptr_t  temporaryStack,
    _In_ uintptr_t  address,
    _In_ uintptr_t  argument0,
    _In_ uintptr_t  argument1,
    _In_ uintptr_t  argument2);

/**
 * @brief Logs the contents of a thread context for debugging.
 *
 * @param context Context to dump.
 * @return OS_EOK on success, or an error code.
 */
KERNELAPI oserr_t KERNELABI
ArchThreadContextDump(
    _In_ Context_t* context);

#endif //!__VALI_ARCH_THREAD_H__
