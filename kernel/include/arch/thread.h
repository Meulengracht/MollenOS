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
 *
 * Threading Support Interface
 * - Contains the shared kernel threading interface
 *   that all sub-layers / architectures must conform to
 */

#ifndef __ARCH_THREAD_H__
#define __ARCH_THREAD_H__

#include <os/osdefs.h>
#include <os/context.h>

DECL_STRUCT(Thread);
DECL_STRUCT(SystemCpuCore);

/**
 * @brief Called whenever a new thread is allocated for the platform to initialize.
 *
 * @param thread
 * @return
 */
KERNELAPI oserr_t KERNELABI
ArchThreadInitialize(
    _In_ Thread_t* thread);

/**
 * @brief Destroys any resources allocated that the platform needed for the thread.
 *
 * @param thread
 * @return
 */
KERNELAPI oserr_t KERNELABI
ArchThreadDestroy(
    _In_ Thread_t* thread);

/**
 * @brief Yields the current thread control to the scheduler
 */
KERNELAPI void KERNELABI
ArchThreadYield(void);

/**
 * @brief Saves the current state for the thread passed as parameter.
 *
 * @param thread
 */
KERNELAPI void KERNELABI
ArchThreadLeave(
    _In_ Thread_t* thread);

/**
 * @brief Restores the thread state to allow the thread to run next.
 *
 * @param[In] cpuCore
 * @param[In] thread
 */
KERNELAPI void KERNELABI
ArchThreadEnter(
        _In_ SystemCpuCore_t* cpuCore,
        _In_ Thread_t*        thread);

/**
 * @brief Initialize the idle context from the existing stack.
 * @return
 */
KERNELAPI Context_t* KERNELABI
ArchThreadContextIdle(void);

/**
 * @brief Creates a new context for a thread, a type and the flags for which
 * the thread is been created under is passed.
 *
 * @param contextType
 * @param contextSize
 * @return
 */
KERNELAPI Context_t* KERNELABI
ArchThreadContextCreate(
    _In_ int    contextType,
    _In_ size_t contextSize);

/**
 * @brief
 * @param baseContext
 * @param returnContext
 * @param contextType
 * @param contextSize
 * @param baseContextOut
 * @param contextOut
 * @return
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
 * @brief Destroys the context for the thread and releases resources.
 *
 * @param context
 * @param contextType
 * @param contextSize
 */
KERNELAPI void KERNELABI
ArchThreadContextDestroy(
    _In_ Context_t* context,
    _In_ int        contextType,
    _In_ size_t     contextSize);

/**
 * @brief Resets an already existing context to new with the given parameters.
 *
 * @param context
 * @param contextType
 * @param address
 * @param argument
 */
KERNELAPI void KERNELABI
ArchThreadContextReset(
    _In_ Context_t* context,
    _In_ int        contextType,
    _In_ uintptr_t  address,
    _In_ uintptr_t  argument);

/**
 * @brief Adds an interceptor function that runs when the thread next returns
 * to userspace. A copy of the current context is written to the user stack (or
 * to temporaryStack), and the interceptor receives its address.
 *
 * The stacks come from userspace, so the frame is written with
 * MemorySpaceTryCopyToUser. The memory space of the thread that owns the context
 * must be the active one. The call never blocks, so it can be used from
 * interrupt handlers. On failure nothing in the context is changed.
 *
 * @param context Saved userspace context to redirect.
 * @param temporaryStack Top of the stack to place the frame on, or zero for the
 *                       thread's current user stack.
 * @param address Entry address of the interceptor.
 * @param argument0 First extra argument for the interceptor.
 * @param argument1 Second extra argument for the interceptor.
 * @param argument2 Third extra argument for the interceptor.
 * @return OS_EOK, OS_EBUSY if another thread holds the mapping lock (try again
 *         later), or OS_EINVALPARAMS if the stack cannot hold the frame.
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
 * @brief Dumps the contents of the given thread context for debugging.
 *
 * @param context
 * @return
 */
KERNELAPI oserr_t KERNELABI
ArchThreadContextDump(
        _In_ Context_t *context);

#endif //!__ARCH_THREAD_H__
