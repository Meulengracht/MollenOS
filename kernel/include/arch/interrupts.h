/**
 * MollenOS
 *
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
 * Interrupts Interface
 * - Shared kernel interface used by each architecture's interrupt code.
 */

#ifndef __VALI_ARCH_INTERRUPT_H__
#define __VALI_ARCH_INTERRUPT_H__

#include <os/osdefs.h>
#include <interrupts/types.h>

/**
 * @brief Initializes the interrupts for the platform.
 *
 * @return Status of the initialization.
 */
KERNELAPI oserr_t KERNELABI
PlatformInterruptInitialize(void);

/**
 * @brief Specifies the current interrupt mode. This is currently used on X86 in conjunction with acpi.
 *
 * @param[In] mode 0 = Pic, 1 = Apic
 */
KERNELAPI void KERNELABI
InterruptSetMode(
    _In_ int mode);

/**
 *
 * @param deviceInterrupt
 * @param flags
 * @param tableIndex
 * @return
 */
KERNELAPI oserr_t KERNELABI
InterruptResolve(
    _In_    InterruptDescriptor_t* deviceInterrupt,
    _In_    unsigned int           flags,
    _Out_   uuid_t*                tableIndex);

/**
 * @brief Checks whether an interrupt line can be a fixed device interrupt
 * source on this architecture.
 *
 * A fixed device line is a hardware interrupt line that firmware assigns to
 * one device, for example a line named in a device tree. A driver reserves
 * exactly that line, and the kernel must not move it to another line.
 *
 * Implementations only check the architecture's interrupt numbering, such as
 * which numbers are shared device lines and which belong to a single CPU.
 * This can run before the interrupt controller is set up, so it cannot know
 * whether the controller has the line. The caller checks which controller
 * owns the line, and InterruptResolve still refuses lines the controller
 * does not have.
 *
 * @param line Interrupt line as given by firmware. May be negative when a
 *             caller converted a large unsigned value.
 * @return OS_EOK if the line can be a fixed device line, OS_EINVALPARAMS if
 *         this line can never be one on this architecture, or
 *         OS_ENOTSUPPORTED if the architecture does not support fixed device
 *         lines at all.
 */
KERNELAPI oserr_t KERNELABI
InterruptValidateFixedLine(
    _In_ int line);

/**
 * Set up, enable, or disable a controller route without changing its handler.
 * @param resource Controller and hardware route for the interrupt.
 * @param enable Nonzero to enable delivery, or zero to disable it.
 * @return OS_EOK or an error from the controller.
 */
KERNELAPI oserr_t KERNELABI
InterruptConfigure(
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable);

/* InterruptsPriority
 * Set or get the current core task priority. Can be used to leverage hardware
 * prioritization for optimizing delivery of interrupts. */
KERNELAPI uint32_t KERNELABI InterruptsGetPriority(void);
KERNELAPI void     KERNELABI InterruptsSetPriority(uint32_t Priority);

/* InterruptsAcknowledge
 * Acknowledge interrupt with the source (interrupt line) and the table index, which
 * is the virtual table entry. */
KERNELAPI void KERNELABI InterruptsAcknowledge(int Source, uint32_t TableIndex);

KERNELAPI irqstate_t KERNELABI InterruptDisable(void);
KERNELAPI irqstate_t KERNELABI InterruptEnable(void);
KERNELAPI irqstate_t KERNELABI InterruptRestoreState(irqstate_t State);
KERNELAPI irqstate_t KERNELABI InterruptSaveState(void);
KERNELAPI int        KERNELABI InterruptIsDisabled(void);

/**
 * @brief Return the number of message-vector slots the platform can provide.
 */
KERNELAPI uint32_t KERNELABI InterruptMessageVectorCount(void);

/**
 * @brief Build the descriptor and hardware message for one message-vector slot.
 *
 * @param ordinal Zero-based slot number.
 * @param descriptor Receives the interrupt details.
 * @param message Receives the address and data for the device's message.
 * @return OS_EOK or an error if the platform cannot provide this slot.
 */
KERNELAPI oserr_t KERNELABI InterruptMessageVector(
    _In_ uint32_t               ordinal,
    _In_ InterruptDescriptor_t* descriptor,
    _In_ InterruptMessage_t*    message);

/**
 * @brief Create the message controller of one PCI function, on an
 * architecture where each function has a controller of its own.
 *
 * A GICv3 ITS (Interrupt Translation Service) keeps one translation table
 * per device, so on generic AArch64 every PCI function that sends message
 * interrupts through an ITS needs its own controller. The controller is
 * registered under the PciFunction identity of the function (segment and
 * requester ID). Other architectures have no such controller and answer
 * OS_ENOTSUPPORTED.
 *
 * InterruptMessageControllerResolve calls this when no controller has the
 * identity yet. Runs in thread context with no spinlock held, as it may
 * allocate, take a mutex and wait. Two callers may ask for the same function
 * at the same time. The second one then gets OS_EEXISTS.
 *
 * @param segment     PCI segment group of the function, 0 to 0xFFFF.
 * @param requesterId Requester ID of the function: the bus number in bits
 *                    15:8, the device number in bits 7:3 and the function
 *                    number in bits 2:0.
 * @param idOut       Receives the ID of the new controller. Unchanged on
 *                    failure.
 * @return OS_EOK when the controller was created. OS_ENOTSUPPORTED when the
 *         function gets no controller of its own, and its driver must use
 *         another controller or a wired interrupt. OS_EEXISTS when a
 *         controller with this identity was created meanwhile, or when the
 *         function's messages would carry the same hardware ID as another
 *         function that already has a controller. Any other error is a
 *         failure while creating the controller.
 */
KERNELAPI oserr_t KERNELABI
ArchInterruptCreatePciMessageController(
    _In_  uint32_t segment,
    _In_  uint16_t requesterId,
    _Out_ uuid_t*  idOut);


#endif //!__VALI_ARCH_INTERRUPT_H__
