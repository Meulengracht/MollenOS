/**
 * Copyright, Philip Meulengracht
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
 * Processor Interface
 * - Core identity, secondary core startup, idle/halt, IPIs, and CPU features.
 */

#ifndef __VALI_ARCH_CPU_H__
#define __VALI_ARCH_CPU_H__

#include <os/osdefs.h>

DECL_STRUCT(SystemCpuCore);

/**
 * @brief Returns the calling processor core ID.
 *
 * @return Hardware core ID used to index the kernel core table.
 */
KERNELAPI uuid_t KERNELABI
ArchProcessorCoreId(void);

/**
 * @brief Starts a registered secondary processor core.
 *
 * @param core Core record with its architecture startup fields populated.
 */
KERNELAPI void KERNELABI
ArchProcessorStartCore(
    _In_ SystemCpuCore_t* core);

/**
 * @brief Halts the calling core until its next interrupt.
 *
 * Call with interrupts disabled. The implementation enables interrupts itself,
 * and an interrupt that is already pending or arrives during the call ends the
 * halt. The caller can check for work with interrupts disabled and then halt
 * without missing a wakeup. Returns with interrupts enabled after the waking
 * interrupt has been handled. Only CpuCoreIdleStep calls this.
 */
KERNELAPI void KERNELABI
ArchProcessorIdle(void);

/**
 * @brief Halts the calling core permanently.
 */
KERNELAPI void KERNELABI
ArchProcessorHalt(void);

/**
 * @brief Sends an inter-processor interrupt to one CPU core.
 *
 * Delivers a software interrupt to coreId, which may be the calling core.
 * Shared memory stores made before the call become visible to the target core
 * before the interrupt arrives. Returns an error instead of panicking so the
 * caller chooses how to handle delivery failure.
 *
 * @param coreId      Target processor core ID. On x86 this is the Local APIC
 *                    ID. On AArch64 it is the logical CPU index.
 * @param interruptId Interrupt handle returned by InterruptRegister, or a raw
 *                    software interrupt vector or SGI ID such as
 *                    INTERRUPT_SCHEDULER. Only the low 16 bits
 *                    (LOWORD(interruptId)) are used.
 * @return OS_EOK when the local interrupt controller accepts the request,
 *         OS_EINVALPARAMS when coreId or the vector/SGI is out of range,
 *         OS_ENOENT when the target core does not exist or is not ready,
 *         OS_ENOTSUPPORTED when the local controller is not initialized, or
 *         OS_ETIMEOUT when the controller stays busy.
 */
KERNELAPI oserr_t KERNELABI
ArchProcessorSendInterrupt(
    _In_ uuid_t coreId,
    _In_ uuid_t interruptId);

/**
 * @brief Returns userspace CPU feature flags common to all cores that can run
 * code.
 *
 * Cores that never started, timed out during startup, or failed setup are
 * excluded. Architectures without exported userspace feature flags return 0.
 *
 * @return OSSystemCPUFeatures bitmask. A core that is still starting contributes
 *         no flags until it publishes its own.
 */
KERNELAPI unsigned int KERNELABI
ArchProcessorGetFeatures(void);

#endif //!__VALI_ARCH_CPU_H__
