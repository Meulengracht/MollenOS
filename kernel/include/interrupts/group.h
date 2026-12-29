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
 * An interrupt group lets a caller manage related interrupts together. Kernel
 * callers must choose options supported by both the device and the platform.
 * System calls must pass InterruptGroupCallerProcess, so that a process reaches
 * only its own groups. Never call these functions from an interrupt handler.
 *
 * One operation runs on a group at a time. A call that finds another thread
 * working on the group waits for it, so never call with a spinlock held. The call
 * does not answer OS_EBUSY for that reason. OS_EBUSY means that the group is in
 * the wrong state for the call (enabled, still bound, cleanup not finished), or
 * that a message slot, a line or a bus handler is in use. If the other thread
 * releases the group, the call answers OS_ENOENT, as for an unknown handle. Only
 * the acknowledge of a one-shot group does not wait (InterruptGroupSetEnabled).
 */

#ifndef __VALI_INTERRUPT_GROUP_H__
#define __VALI_INTERRUPT_GROUP_H__

#include <os/types/interrupt_group.h>
#include <interrupts/types.h>
#include <os/types/interrupt.h>
#include <os/types/interrupt_bus.h>

/**
 * @brief Who asks for an operation on a group.
 * Kernel: the kernel itself. It may use every group.
 * Process: the current process, through a system call. It may use only the
 * groups it created. A group with kernel handlers, or a group of another
 * process, is refused with OS_EPERMISSIONS.
 */
typedef enum InterruptGroupCaller {
    InterruptGroupCallerKernel,
    InterruptGroupCallerProcess
} InterruptGroupCaller_t;

/**
 * @brief Reserve disabled interrupts without programming PCI hardware.
 *
 * The caller selects one resource kind; this layer never chooses PCI policy or
 * falls back to another source. Lines require an exact count of one. Messages
 * negotiate Minimum through Optimal, bounded by the controller and 2048 vectors.
 * Fixed lines require an exact controller match and an architecture backend
 * that preserves fixed routing (currently ARM). Legacy lines retain routing.
 *
 * ControllerID selects the message controller. User allocations must use an
 * ID found during platform discovery. Kernel tests can use 0 for the platform
 * controller.
 *
 * @param request Resource kind, count, controller and optional line.
 * @param kernelHandlers Nonzero for kernel handlers. Zero binds handlers in the
 *        current process.
 * @param result Receives the group handle, count and resource kind. Query
 *        messages by index after success. The result is unchanged on failure.
 * @return OS_EOK on success, or an allocation or validation error.
 */
KERNELAPI oserr_t KERNELABI
InterruptGroupCreate(
    _In_  const InterruptGroupRequest_t* request,
    _In_  int                            kernelHandlers,
    _Out_ InterruptGroupResult_t*        result);

/**
 * @brief Attach a handler and its resources to one interrupt in a disabled group.
 *
 * Finish any cleanup from an earlier disable before attaching another handler.
 * The kernel adds the bus handler already attached to this vector. The
 * device driver supplies only its handler and resources.
 *
 * @param caller Who asks, see InterruptGroupCaller_t.
 * @param handle Group handle.
 * @param index Zero-based vector index.
 * @param resources Handler and its resources.
 * @return OS_EOK on success, OS_EPERMISSIONS if the caller may not use the
 *         group or its bus attachment is closed, or an error if binding fails.
 */
KERNELAPI oserr_t KERNELABI
InterruptGroupBind(
    _In_ InterruptGroupCaller_t    caller,
    _In_ uuid_t                    handle,
    _In_ uint32_t                  index,
    _In_ InterruptResourceTable_t* resources);

/**
 * @brief Read a vector's hardware message without changing its handler.
 *
 * @param caller Who asks, see InterruptGroupCaller_t.
 * @param handle Group handle.
 * @param index Zero-based vector index.
 * @param message Receives the message address and data. Unchanged on failure.
 * @return OS_EOK on success, OS_EPERMISSIONS if the caller may not use the
 *         group, OS_ENOTSUPPORTED for line sources, or another error.
 */
KERNELAPI oserr_t KERNELABI
InterruptGroupGetMessage(
    _In_  InterruptGroupCaller_t caller,
    _In_  uuid_t                 handle,
    _In_  uint32_t               index,
    _Out_ InterruptMessage_t*    message);

/**
 * @brief Enable or disable every handler in the group.
 *
 * Bind every vector and finish pending cleanup before enabling the group. Stop
 * device messages before disabling it. Disabling waits for running handlers,
 * but it cannot stop the PCI device or clear messages already in transit.
 * If disabling fails, finish InterruptGroupDisable before enabling again. The
 * reservations may otherwise disagree with the hardware after a partial stop.
 *
 * An enable of a user group with INTERRUPT_ONESHOT that is enabled already is
 * the driver's acknowledge (docs/interrupt-oneshot-design.md, O4). It does not
 * wait for another operation on the group. It calls InterruptEndHold for the
 * group's vector, which unmasks the line if the vector holds it. It answers
 * OS_EOK, also when nothing was held.
 *
 * @param caller Who asks, see InterruptGroupCaller_t.
 * @param handle Group handle.
 * @param enable Set to 1 to enable the handlers or 0 to disable them.
 * @return OS_EOK on success, OS_EPERMISSIONS if the caller may not use the
 *         group, or to enable a group whose bus attachment is closed (by the
 *         bus, or because the bus process ended), or an error if the state
 *         change fails.
 */
KERNELAPI oserr_t KERNELABI
InterruptGroupSetEnabled(
    _In_ InterruptGroupCaller_t caller,
    _In_ uuid_t                 handle,
    _In_ int                    enable);

/**
 * @brief Stop dispatch and remove handler mappings in one serialized operation.
 *
 * Device delivery must be stopped first. Waits for active handlers before
 * unmapping their resources and keeps the reservation and the bus attachment.
 * Failed cleanup blocks binding and enabling until Disable or Release succeeds.
 * Kernel callers that intentionally retain bindings may use SetEnabled instead.
 *
 * @param caller Who asks, see InterruptGroupCaller_t.
 * @param handle Group handle.
 * @return OS_EOK once all mappings are removed, OS_EPERMISSIONS if the caller
 *         may not use the group, or a retryable cleanup error.
 */
KERNELAPI oserr_t KERNELABI
InterruptGroupDisable(
    _In_ InterruptGroupCaller_t caller,
    _In_ uuid_t                 handle);

/**
 * @brief Disable the group, remove its handlers, and release it.
 *
 * Stop device messages first. An attached bus must close its attachment
 * before the group can be released. When the bus process ends, the kernel
 * closes it (InterruptReleaseProcess). Keep the handle and retry if cleanup fails.
 *
 * After release, enabled user message interrupts stay reserved, disabled, and
 * unbound until reboot. That keeps a late PCI message from reaching another
 * device's handler.
 *
 * @param caller Who asks, see InterruptGroupCaller_t.
 * @param handle Group handle. It is invalid after a successful release.
 * @return OS_EOK on success, OS_EPERMISSIONS if the caller may not use the
 *         group, or a cleanup error.
 */
KERNELAPI oserr_t KERNELABI
InterruptGroupRelease(
    _In_ InterruptGroupCaller_t caller,
    _In_ uuid_t                 handle);

/**
 * @brief Release everything a process holds in the interrupt layer, after it ended.
 *
 * The kernel runs device handlers and bus handlers from kernel mappings of the
 * process's pages (MemorySpaceCloneMapping). Those mappings must be gone before
 * the page frames are freed, so MemorySpaceDelete calls this for the root
 * memory space of a process, before ArchMmuDestroyVirtualSpace. The steps, in order:
 * 1. Every user group the process created is released: disabled, running
 *    handlers waited for, kernel mappings removed and bus handler references
 *    dropped. Message slots that late device writes can still reach stay
 *    reserved until reboot.
 * 2. Every group of another process attached to the process as its bus is
 *    disabled and loses its bus handlers. The group stays with its owner,
 *    reserved, with its handlers bound. Its attachment is closed, so enable
 *    and bind answer OS_EPERMISSIONS, and the owner can only disable and
 *    release it.
 * 3. Every bus handler the process created is unmapped and freed.
 * A group or bus handler that another thread is changing is waited for. A failed
 * step leaves its handlers disabled, is logged once with the handle and status,
 * and the cleanup goes on with the rest. A process that held something gets
 * one summary line at debug level.
 *
 * Call from an ordinary kernel thread (the handle janitor), never from an
 * interrupt handler or with a spinlock held, as it waits for running handlers.
 *
 * @param process Process context ID (MSContextSecurity_t GlobalHandleID), the
 *        Owner of its groups and bus handlers.
 */
KERNELAPI void KERNELABI
InterruptReleaseProcess(
    _In_ uuid_t process);

/**
 * @brief Attach a bus to a disabled message or validated fixed-line group.
 *
 * The group takes one reference to each bus handler, or none if attachment fails.
 * System calls must check the permissions of the bus before calling this function.
 * A native fixed group has one source, no bus handler and no message.
 * Its controller, INTID and trigger flags must match the bus's description;
 * legacy/manual line groups cannot use this attachment path.
 *
 * @param request Kernel copy of the request and vector array. Principal must be
 *        the driver's identity verified by the bus's message transport.
 *        Each vector receives its reserved hardware message. Driver binds then
 *        use these bus handlers without adding them to the driver API.
 * @return OS_EOK or an ownership, validation, or bus handler availability error.
 *         Retrying the same request returns the same messages without taking
 *         extra bus handler references. A closed group cannot be attached again.
 */
KERNELAPI oserr_t KERNELABI
InterruptGroupBusAttach(
    _In_ const InterruptBusAttachRequest_t* request);

/**
 * @brief Check whether the child group of a bus is enabled.
 *
 * @param handle Child group handle.
 * @param principal Child process identity verified by the bus.
 * @param device Child device identity that the bus uses.
 * @return OS_EOK if enabled, OS_EBUSY if inactive, or an ownership/lookup error.
 *         This check does not prevent the child from disabling the group later.
 */
KERNELAPI oserr_t KERNELABI
InterruptGroupBusStatus(
    _In_ uuid_t handle,
    _In_ uuid_t principal,
    _In_ uuid_t device);

/**
 * @brief Close an attachment after blocking interrupts and unbinding handlers.
 *
 * This drops the group's references to its bus handlers. The bus can
 * release their handles once no other group uses them. System calls must check
 * the permissions of the bus before calling this function.
 *
 * @param handle Child group handle.
 * @param principal Child process identity verified by the bus.
 * @param device Child device identity that the bus uses.
 * @return OS_EOK on closure or an identical retry, OS_EBUSY while bound or
 *         enabled, or an ownership/lookup error. This also closes a group that
 *         was never attached.
 */
KERNELAPI oserr_t KERNELABI
InterruptGroupBusClose(
    _In_ uuid_t handle,
    _In_ uuid_t principal,
    _In_ uuid_t device);

#endif
