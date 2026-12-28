/**
 * Copyright 2018, Philip Meulengracht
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
 * MollenOS System Component Infrastructure
 * - Public registration and lookup interface for hardware interrupt controllers.
 */

#ifndef __VALI_INTERRUPT_CONTROLLER_H__
#define __VALI_INTERRUPT_CONTROLLER_H__

#include <os/types/interrupt_controller.h>
#include <os/types/interrupt.h>
#include <os/osdefs.h>
#include <interrupts/types.h>

typedef enum SystemInterruptControllerType {
    // Line controllers own a range of hardware interrupt lines and are usually
    // found through firmware. Some, like the GIC and the I/O APIC, interrupt the
    // CPU. Others collect their lines into one interrupt at a parent controller
    // (a cascade). Architecture or platform code creates them and gives the
    // operations of their lines.
    SystemInterruptControllerLine,
    // Message controllers provide MSI or MSI-X vectors that the kernel can
    // allocate to devices.
    SystemInterruptControllerMessage
} SystemInterruptControllerType_t;

// The operations of a line controller. The interrupt core calls them only for a
// line inside the controller's range. It never calls them for a software
// interrupt or a message. resource is the routing of the line, as
// InterruptControllerResolve filled it in. Its ControllerLine is the line
// counted from the first line of the controller, and its Line is the system line.
//
// A line can be reserved more than once when its handlers share it. Resolve and
// Release are then called once for each reservation, and SetEnabled only for the
// first enable and the last disable.
//
// Line numbers in firmware: a controller with a Resolve operation has line
// numbers of its own. A Device Tree line identity that names it counts the line
// from 0, and the architecture check of fixed lines
// (ArchInterruptValidateFixedLine) does not apply. A controller without Resolve
// uses system line numbers, also when its first line is not 0, and the
// architecture check applies.
struct InterruptLineOperations {
    // Optional. Return the interrupt table slot of a line in tableIndexOut.
    // controllerLine is counted from the first line of the controller. Without
    // this operation the architecture gives the slot (ArchInterruptTranslateLine).
    // Called when the line is reserved, before the reservation exists, so it
    // must not enable the line.
    oserr_t (*Resolve)(
        _In_  void*   context,
        _In_  int     controllerLine,
        _Out_ uuid_t* tableIndexOut);

    // Required. Program the line from its trigger and polarity and enable
    // delivery, or disable delivery. Runs with local interrupts disabled while
    // the interrupt core holds its table lock. Do not block or call back into
    // the interrupt core. Does not change the handler. On failure, leave the
    // line disabled. Must be safe against Mask and Unmask on another CPU.
    oserr_t (*SetEnabled)(
        _In_ void*                                context,
        _In_ const InterruptControllerResource_t* resource,
        _In_ int                                  enable);

    // Optional. Give back what the controller keeps for a reservation of the
    // line. Called when a reservation ends. The line is disabled already, unless
    // other reservations still use it. Also called when a reservation is undone
    // right after its table slot was found, and that call must succeed. On
    // another failure the reservation stays, so cleanup can be retried.
    oserr_t (*Release)(
        _In_ void*                                context,
        _In_ const InterruptControllerResource_t* resource);

    // CheckOneShot, Mask and Unmask are optional, but a controller has all three
    // or none. A controller without them has no one-shot lines.
    //
    // Tell whether the line can be a one-shot line, which is masked at the
    // controller each time it fires and stays masked until its driver
    // acknowledges it. Called when a line with INTERRUPT_ONESHOT is reserved,
    // outside interrupt context. The interrupt core refuses messages, software
    // interrupts and kernel reservations itself. The trigger in resource is the
    // one SetEnabled will program.
    // Return OS_EOK for a level line that Mask and Unmask can change from
    // interrupt context and from a system call on any CPU, and
    // OS_ENOTSUPPORTED for every other line, for example an edge line or a
    // line private to one CPU.
    oserr_t (*CheckOneShot)(
        _In_ void*                                context,
        _In_ const InterruptControllerResource_t* resource);

    // Stop the controller from delivering the line. Do not touch the device or
    // the rest of the line's setup (trigger, routing, vector). Return once the
    // controller has taken the change. Called from interrupt context by the
    // one-shot dispatch, and only for a line that CheckOneShot accepted. Never
    // block. Must be safe against SetEnabled and another Mask or Unmask on
    // another CPU.
    void (*Mask)(
        _In_ void*                                context,
        _In_ const InterruptControllerResource_t* resource);

    // Allow the controller to deliver the line again after Mask. The rules of
    // Mask apply. Also called with the table lock held, when a hold ends in
    // a system call. A level line whose device still asserts it is delivered
    // again at once.
    void (*Unmask)(
        _In_ void*                                context,
        _In_ const InterruptControllerResource_t* resource);
};

// The system lines InterruptLineBase to InterruptLineBase plus
// NumberOfInterruptLines minus one belong to the controller.
typedef struct SystemInterruptLineController {
    int                            InterruptLineBase;
    int                            NumberOfInterruptLines;
    struct InterruptLineOperations Operations;
    void*                          Context;
} SystemInterruptLineController_t;

// Message interrupts need a separately allocated message for each vector.
// These operations let each platform manage those messages in its own way.
struct InterruptMessageOperations {
    // Return the number of message slots this controller can provide.
    uint32_t (*Capacity)(void* context);
    
    // Reserve a message without enabling it or creating a handler record.
    // Fill in TableIndex, Token, and Message. The interrupt core assigns the
    // message to a handler slot.
    oserr_t (*AllocateOrdinal)(
        _In_    void*                          context,
        _In_    uint32_t                       ordinal,
        _InOut_ InterruptControllerResource_t* resource);
    
    // Enable or disable hardware delivery only. The interrupt core controls
    // which handler receives the message and synchronizes handler access.
    // Runs with local interrupts disabled while the interrupt core holds its
    // table lock, which protects handler delivery. Do not block or call back
    // into the interrupt core. On failure, leave delivery off.
    oserr_t (*SetEnabled)(
        _In_ void*                                context,
        _In_ const InterruptControllerResource_t* resource,
        _In_ int                                  enable);
    
    // On failure, keep ownership so cleanup can be retried. Before a handler
    // or device can use a message, rollback must always succeed.
    // With retire set, the message stays reserved after its handler is
    // removed, so a late device write cannot reach another handler. The
    // interrupt core only asks for that on a backend with
    // InterruptMessageLateWritesArrive, for a user message that was ever
    // enabled. A backend with InterruptMessageLateWritesDropped is always
    // called with retire 0, and must make the hardware drop every later write
    // to the message before it returns. Support a kernel handler removing
    // itself during an interrupt, and keep routing valid until any
    // in-progress interrupt has finished.
    oserr_t (*Release)(
        _In_ void*                                context,
        _In_ const InterruptControllerResource_t* resource,
        _In_ int                                  retire);
};

// What the hardware of a message backend does with a device write that
// arrives after Release. The interrupt core uses it to decide whether the
// table slot of a released message can be given out again.
typedef enum InterruptMessageLateWrites {
    // A write can still reach the message number after Release. The interrupt
    // core keeps the table slot of a message that was ever enabled.
    InterruptMessageLateWritesArrive = 0,
    // Release makes the hardware drop every later write. The table slot can
    // be given out again.
    InterruptMessageLateWritesDropped
} InterruptMessageLateWrites_t;

/**
 * @brief The calls and the state of one message backend.
 * Operations and Context are used for every message of the controller.
 * LateWrites is fixed when the controller is created. Zero (Arrive) keeps
 * the behaviour of a backend that does not set it.
 */
struct InterruptMessageBackend {
    struct InterruptMessageOperations Operations;
    void*                             Context;
    InterruptMessageLateWrites_t      LateWrites;
};

/**
 * @brief The calls of a platform where each PCI function has a message
 * controller of its own.
 *
 * A GICv3 ITS (Interrupt Translation Service) keeps one translation table per
 * device, so on generic AArch64 every PCI function that sends message
 * interrupts through an ITS needs its own controller. Its platform code
 * registers this table during boot (InterruptPciMessageRegisterOperations).
 * Other platforms register none. On x86 every function shares the platform
 * controller, and on the Raspberry Pi a function uses the controller of its
 * host, which deviced finds through the device tree.
 *
 * Both calls name a function by its PCI segment group, 0 to 0xFFFF, and its
 * requester ID: the bus number in bits 15:8, the device number in bits 7:3 and
 * the function number in bits 2:0. Both run in thread context and must pick the
 * same interrupt controller for a function, so the doorbell page that a DMA
 * domain maps is always the one the function writes to.
 */
struct InterruptPciMessageOperations {
    // Create the controller of the function and register it under the
    // PciFunction identity of the function (InterruptMessageControllerCreate).
    // Called when no controller has the identity yet, with no spinlock held,
    // as it may allocate, take a mutex and wait. Two callers may ask for the
    // same function at the same time. Gives the ID of the new controller in
    // idOut, and leaves idOut unchanged on failure. Returns:
    //   OS_ENOTSUPPORTED when the function gets no controller of its own. Its
    //                    driver must use another controller or a wired
    //                    interrupt.
    //   OS_EEXISTS       when a controller with this identity was created
    //                    meanwhile, or when the function's messages would
    //                    carry the same hardware ID as another function that
    //                    already has a controller.
    // Any other error is a failure while creating the controller.
    oserr_t (*CreateController)(
        _In_  uint32_t segment,
        _In_  uint16_t requesterId,
        _Out_ uuid_t*  idOut);

    // Find the 4 KiB page that holds the doorbell register the function writes
    // its messages to. Must not create a controller. Must only read data that
    // is fixed once the interrupt controllers are up, and take no lock. Gives
    // the physical address of the page in doorbellPageOut, and leaves it
    // unchanged on failure. Returns OS_ENOTSUPPORTED when the function's
    // messages reach no doorbell that the kernel knows.
    oserr_t (*GetDoorbellPage)(
        _In_  uint32_t  segment,
        _In_  uint16_t  requesterId,
        _Out_ uint64_t* doorbellPageOut);
};

typedef struct SystemInterruptMessageController {
    InterruptMessageControllerIdentity_t Source;
    struct InterruptMessageBackend       Backend;
} SystemInterruptMessageController_t;

typedef struct SystemInterruptController {
    uuid_t                          Id;
    SystemInterruptControllerType_t Type;
    union {
        SystemInterruptLineController_t    Line;
        SystemInterruptMessageController_t Message;
    };
    struct SystemInterruptController* Link;
} SystemInterruptController_t;

/**
 * @brief Registers a line controller while the kernel discovers the platform.
 * Its lines become the system lines interruptLineBase to interruptLineBase plus
 * numberOfInterrupts minus one. The kernel copies the operations. Keep Context
 * alive until shutdown. Operations run outside the component lock and must
 * protect their own state. Must not be called from interrupt context.
 *
 * @param id                 Firmware identity, such as a device tree phandle or
 *                           the ID of an I/O APIC. The ID of a controller with a
 *                           Resolve operation can't be zero, and no other line
 *                           controller can have it, as the controller is
 *                           searched by it. Controllers without Resolve can
 *                           share an ID. They are found by a system line, and
 *                           firmware can repeat the ID of an I/O APIC. No Device
 *                           Tree identity can name ID zero.
 * @param interruptLineBase  First system line of the controller.
 * @param numberOfInterrupts Number of lines of the controller.
 * @param operations         SetEnabled is required. Resolve and Release are
 *                           optional. CheckOneShot, Mask and Unmask are given
 *                           all three or not at all.
 * @param context            Passed to every operation. May be NULL.
 * @return OS_EOK, OS_EEXISTS when another line controller has the ID and one of
 *         the two has a Resolve operation, OS_EBUSY when another line controller
 *         has a line of the range, OS_EINVALPARAMS for interrupt context, an
 *         invalid range, a missing operation or ID zero with a Resolve
 *         operation, or OS_EOOM.
 */
KERNELAPI oserr_t KERNELABI
InterruptControllerCreate(
    _In_     uuid_t                                id,
    _In_     int                                   interruptLineBase,
    _In_     int                                   numberOfInterrupts,
    _In_     const struct InterruptLineOperations* operations,
    _In_Opt_ void*                                 context);

/**
 * @brief Find the line controller that owns a system interrupt line.
 *
 * @param interruptLine System line to resolve.
 * @return Controller, or NULL. Message controllers are never returned.
 */
KERNELAPI SystemInterruptController_t* KERNELABI
InterruptControllerLookupByLine(
    _In_ int interruptLine);

/**
 * @brief Register a message controller while the kernel discovers the platform.
 * The kernel copies the identity and operations. Keep Context alive until
 * shutdown. Undo allocations successfully before a handler or device can use
 * them. The interrupt core synchronizes handlers and keeps failed cleanup
 * available for retry. Callbacks run outside the component lock and must
 * protect their own state.
 *
 * @param identity Firmware identity for this message controller.
 * @param backend  Initialized message operations supplied by kernel platform code.
 * @param idOut    Receives a unique controller ID; unchanged on failure.
 * @return OS_EOK, OS_EEXISTS for duplicate identity, or an error.
 */
KERNELAPI oserr_t KERNELABI
InterruptMessageControllerCreate(
    _In_  const InterruptMessageControllerIdentity_t* identity,
    _In_  const struct InterruptMessageBackend*       backend,
    _Out_ uuid_t*                                     idOut);

/**
 * @brief Register the calls that serve the message interrupts of single PCI
 * functions. The kernel copies the table.
 *
 * Platform code calls this at most once, on the boot CPU, while the interrupt
 * controllers are set up. The other CPUs and user space start later, and only
 * they use the table (InterruptMessageControllerResolve and
 * InterruptPciMessageGetDoorbellPage). The table never changes after that, so
 * it is read without a lock.
 *
 * @param operations CreateController and GetDoorbellPage, both required.
 * @return OS_EOK, OS_EINVALPARAMS when a call is missing, or OS_EEXISTS when a
 *         table is registered already. The registered table stays in use then.
 */
KERNELAPI oserr_t KERNELABI
InterruptPciMessageRegisterOperations(
    _In_ const struct InterruptPciMessageOperations* operations);

/**
 * @brief Find the doorbell page that a PCI function writes its message
 * interrupts to.
 *
 * A message interrupt is a DMA write to the doorbell register of an interrupt
 * controller. When an IOMMU translates the function's DMA, the doorbell must
 * be mapped in the function's DMA domain, and ScDmaDomainCreate asks here which
 * page to map. Creates no controller and takes no lock. Call it from thread
 * context.
 *
 * @param segment         PCI segment group of the function, 0 to 0xFFFF.
 * @param requesterId     Requester ID of the function: the bus number in bits
 *                        15:8, the device number in bits 7:3 and the function
 *                        number in bits 2:0.
 * @param doorbellPageOut Receives the physical address of the 4 KiB page
 *                        that holds the doorbell register. Unchanged on
 *                        failure.
 * @return OS_EOK with the page. OS_ENOTSUPPORTED when the function's messages
 *         reach no doorbell that the kernel knows, and so need no mapping.
 *         That is every function on a platform that registered no
 *         InterruptPciMessageOperations.
 */
KERNELAPI oserr_t KERNELABI
InterruptPciMessageGetDoorbellPage(
    _In_  uint32_t  segment,
    _In_  uint16_t  requesterId,
    _Out_ uint64_t* doorbellPageOut);

/**
 * @brief Resolve a kernel-owned message allocator.
 *
 * @param query Platform or PCI host firmware identity.
 * @param idOut Receives the controller ID on success.
 * @return OS_EOK, OS_ENOTSUPPORTED if absent, or OS_EINVALPARAMS.
 */
KERNELAPI oserr_t KERNELABI
InterruptMessageControllerResolve(
    _In_  const InterruptMessageControllerIdentity_t* query,
    _Out_ uuid_t*                                     idOut);

/**
 * @brief Resolve a fixed firmware source without allocating or granting
 * device access.
 *
 * A Device Tree identity (version 1, or version 2 with that kind) names the
 * controller by its phandle. Its line is a system line, or is counted from 0
 * for a controller with line numbers of its own (see InterruptLineOperations).
 * An identity of the GSIV kind (version 2) names an ACPI interrupt:
 * ArchInterruptResolveGsiv turns the GSIV into a line, and the controller that
 * owns the line is the answer.
 *
 * @param query          Firmware identity of the line.
 * @param idOut          Kernel line controller ID; unchanged on failure.
 * @param acpiConformOut GSIV kind: the INTERRUPT_ACPICONFORM_* flags that the line
 *                       will have when it is reserved. Their trigger and polarity can
 *                       differ from the ones in the query. Device Tree kind: 0, as
 *                       such an identity carries no flags. Unchanged on failure.
 * @return OS_EOK, OS_EINVALPARAMS for a bad identity or a line that can't be
 *         a device line, or OS_ENOTSUPPORTED when no controller owns the line
 *         or the architecture can't use it.
 */
KERNELAPI oserr_t KERNELABI
InterruptLineSourceResolve(
    _In_  const InterruptLineSourceIdentity_t* query,
    _Out_ uuid_t*                              idOut,
    _Out_ unsigned int*                        acpiConformOut);

#endif //!__VALI_INTERRUPT_CONTROLLER_H__
