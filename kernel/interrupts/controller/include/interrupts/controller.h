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
 * Internal interrupt controller API used by kernel/interrupts/core and
 * kernel/interrupts/group.
 */

#ifndef __VALI_INTERRUPTS_CONTROLLER_INTERNAL_API_H__
#define __VALI_INTERRUPTS_CONTROLLER_INTERNAL_API_H__

#include <interrupts/controller.h>

/**
 * @brief Validate a resolved controller against a fixed line before reservation.
 * line is a system line, which the architecture must accept
 * (ArchInterruptValidateFixedLine) and the named controller must own. For a
 * controller with line numbers of its own (see InterruptLineOperations), line is
 * counted from 0 and only has to be a line of the controller.
 *
 * @param controllerId  Kernel line controller identity.
 * @param line          Line of the fixed source.
 * @param systemLineOut Receives the system line to reserve. Unchanged on failure.
 * @return OS_EOK, OS_EINVALPARAMS for a line the controller or the architecture
 *         can't use, or OS_ENOTSUPPORTED. Never substitutes another controller.
 */
KERNELAPI oserr_t KERNELABI
InterruptLineSourceValidate(
    _In_  uuid_t controllerId,
    _In_  int    line,
    _Out_ int*   systemLineOut);

/**
 * @brief Find the message controller to use for an allocation.
 *
 * @param controllerId   Controller ID returned during platform discovery. Zero
 *                       selects the platform controller for kernel handlers and
 *                       no controller for user handlers.
 * @param kernelHandlers Set to nonzero when the handler runs in the kernel.
 * @param controllerOut  Receives the controller, which remains valid until shutdown.
 * @return OS_EOK, OS_ENOTSUPPORTED for no controller, or OS_ENOENT for an invalid ID.
 */
KERNELAPI oserr_t KERNELABI
InterruptMessageControllerLookup(
    _In_  uuid_t                        controllerId,
    _In_  int                           kernelHandlers,
    _Out_ SystemInterruptController_t** controllerOut);

/**
 * @brief Return the number of message slots a controller can provide.
 *
 * @param controller Message controller to query.
 * @return Number of slots, including slots that may already be reserved.
 */
KERNELAPI uint32_t KERNELABI
InterruptMessageControllerCapacity(
    _In_ SystemInterruptController_t* controller);

/**
 * @brief Return what the hardware of a controller does with a device write
 * that arrives after Release. The value is set when the controller is created
 * and never changes, as controllers live until shutdown.
 *
 * @param controller Message controller to query.
 * @return The LateWrites value of the controller's backend.
 */
KERNELAPI InterruptMessageLateWrites_t KERNELABI
InterruptMessageControllerLateWrites(
    _In_ SystemInterruptController_t* controller);

/**
 * @brief Find the controller and the table slot of one line or one software
 * interrupt. When the kernel may choose between several, the interrupt core picks
 * one and calls this for it (kernel/interrupts/core/select.c).
 *
 * A line gets its table slot from the Resolve operation of its controller, or from
 * ArchInterruptTranslateLine when the controller has none. For a software interrupt
 * (INTERRUPT_SOFT) Line is the table slot. It has no controller, and
 * resource->Controller is NULL for it.
 *
 * A Resolve operation has been called for a resource with a controller that has
 * one, so give a resource that is not used back with InterruptControllerRelease.
 *
 * @param descriptor Requested interrupt source. Firmware routing may update Line
 *                   and AcpiConform. Unchanged on failure.
 * @param flags      Interrupt options. With INTERRUPT_VECTOR the line is one of a
 *                   list, and a failure is logged as trace and not as error.
 * @param resource   Receives the route. This call does not reserve a handler slot.
 * @return OS_EOK, OS_ENOTSUPPORTED if no controller has the line, or an error if
 *         the platform cannot route the interrupt.
 */
KERNELAPI oserr_t KERNELABI
InterruptControllerResolve(
    _InOut_ InterruptDescriptor_t*         descriptor,
    _In_    unsigned int                   flags,
    _Out_   InterruptControllerResource_t* resource);

/**
 * @brief Reserve a disabled message without creating a handler record.
 *
 * @param controller Message controller to use.
 * @param ordinal    Zero-based message slot, less than the controller's capacity.
 * @param flags      Interrupt options.
 * @param resource   Receives the message details. Release them if the interrupt
 *                   core cannot reserve a handler slot.
 * @return OS_EOK or an allocation error. On failure, no resources remain reserved.
 */
KERNELAPI oserr_t KERNELABI
InterruptControllerAllocateMessage(
    _In_  SystemInterruptController_t*   controller,
    _In_  uint32_t                       ordinal,
    _In_  unsigned int                   flags,
    _Out_ InterruptControllerResource_t* resource);

/**
 * @brief Enable or disable hardware delivery for a reserved interrupt.
 * The controller does it with its own operations. A software interrupt has no
 * controller and needs no hardware change.
 *
 * @param resource Routing details for the reserved interrupt.
 * @param enable   Nonzero to enable delivery, or zero to disable it.
 * @return OS_EOK or a controller error. The interrupt core keeps ownership.
 */
KERNELAPI oserr_t KERNELABI
InterruptControllerSetEnabled(
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable);

/**
 * @brief Release a message or keep it reserved after removing its handler.
 * A line is passed to the Release operation of its controller. A line whose
 * controller has none and a software interrupt need no release.
 *
 * @param resource Routing details for the reserved message.
 * @param retire   Nonzero keeps the message reserved so late device messages
 *                 cannot reach another handler.
 * @return OS_EOK or an error. On failure, ownership stays in place for retry.
 */
KERNELAPI oserr_t KERNELABI
InterruptControllerRelease(
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  retire);

/**
 * @brief Check whether a reserved route can operate as a one-shot line.
 *
 * The controller of the line decides with its CheckOneShot operation. Messages,
 * software interrupts, and lines of a controller without one-shot operations are
 * refused with OS_ENOTSUPPORTED.
 *
 * @param resource Routing details for the reserved interrupt.
 * @return OS_EOK if the line supports one-shot masking, or OS_ENOTSUPPORTED.
 */
KERNELAPI oserr_t KERNELABI
InterruptControllerCheckOneShot(
    _In_ const InterruptControllerResource_t* resource);

/**
 * @brief Mask a one-shot line so it stops firing until unmasked.
 *
 * @param resource Routing details for the reserved line interrupt.
 */
KERNELAPI void KERNELABI
InterruptControllerMaskLine(
    _In_ const InterruptControllerResource_t* resource);

/**
 * @brief Unmask a one-shot line previously masked with InterruptControllerMaskLine.
 *
 * @param resource Routing details for the reserved line interrupt.
 */
KERNELAPI void KERNELABI
InterruptControllerUnmaskLine(
    _In_ const InterruptControllerResource_t* resource);

#endif //!__VALI_INTERRUPTS_CONTROLLER_INTERNAL_API_H__
