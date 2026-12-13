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
 * The leases of the fixed interrupt lines that a bus hands to drivers. A
 * lease records which driver process holds a line with which kernel
 * interrupt allocation. The platform bus (bus/platform/requests/interrupts.c)
 * and the ACPI device bus (bus/acpi/interrupts.c) both use this code for
 * OSIOCTLREQUEST_INTERRUPT_CONTROL. Each bus keeps what is its own: how it
 * finds the line of an index, the checks only it makes, and the name of the
 * device in the log.
 *
 * A reservation runs in this order:
 * 1. The bus checks that the index has a line, then makes its own checks.
 * 2. DmInterruptLeaseCheck checks the leases of the device.
 * 3. The bus asks the kernel for the controller of the line.
 * 4. DmInterruptLeaseAttach attaches the line and records the lease.
 * Enable, disable and release go to DmInterruptLeaseControl.
 */

#ifndef __DEVICED_CORE_INTERRUPT_LEASES_H__
#define __DEVICED_CORE_INTERRUPT_LEASES_H__

#include <ddk/types/interrupt-source.h>
#include <os/osdefs.h>

/**
 * @brief Whether an interrupt line has a lease, and whether the kernel has
 * confirmed its attachment.
 */
enum DmInterruptLeaseState {
    // No lease. Principal and Allocation are UUID_INVALID. A zeroed entry
    // starts here. A reservation leaves it. A release returns here.
    DmInterruptLeaseFree = 0,
    // Reserved, but the attachment is not confirmed yet: the attach failed and
    // closing the allocation failed too. The lease may refer to a busy group
    // whose process or kind has not been checked. A later final rejection can
    // release it, and a later successful attach confirms it.
    DmInterruptLeasePending,
    // The attachment is confirmed, and must stay intact until it is closed.
    DmInterruptLeaseAttached
};

/**
 * @brief Interrupt allocation on one line and the process responsible for it.
 * On the platform bus the lease keeps the device dependencies in use until the
 * kernel attachment closes. Allocation is UUID_INVALID exactly in
 * DmInterruptLeaseFree.
 */
struct DmInterruptLease {
    uuid_t                     Principal;
    uuid_t                     Allocation;
    enum DmInterruptLeaseState State;
};

/**
 * @brief The leases of one device, as a bus passes them to the functions
 * below. The bus fills it in for each request and holds the lock of the
 * device while it is used.
 *
 * Leases has Count entries, one per interrupt line of the device in the
 * order the bus numbers them. It may be NULL when Count is 0. DeviceId is the
 * device that the kernel attachments are made for. Bus ("platform", "acpi")
 * and Name (the description or path of the device) are only used in the log.
 */
struct DmInterruptLines {
    struct DmInterruptLease* Leases;
    uint32_t                 Count;
    uuid_t                   DeviceId;
    const char*              Bus;
    const char*              Name;
};

/**
 * @brief One interrupt line as the bus resolved it for a reservation.
 * ControllerId is the kernel's interrupt controller of the line, Line the
 * line number on that controller and Flags its INTERRUPT_ACPICONFORM_* flags.
 */
struct DmInterruptLine {
    uuid_t       ControllerId;
    uint32_t     Line;
    unsigned int Flags;
};

/**
 * @brief Tells whether an interrupt line has a lease, pending or attached.
 *
 * @param lease The lease to check.
 * @return Non-zero unless the lease is DmInterruptLeaseFree.
 */
static inline int
DmInterruptLeaseInUse(
    _In_ const struct DmInterruptLease* lease)
{
    return lease->State != DmInterruptLeaseFree;
}

/**
 * @brief Tells whether any interrupt line of a device still has a lease.
 *
 * @param leases The leases of the device. May be NULL when count is 0.
 * @param count  The number of leases.
 * @param index  Receives the first line with a lease when the answer is
 *               nonzero. May be NULL.
 * @return Nonzero while a line has a lease, pending or attached.
 */
__EXTERN int
DmInterruptLeasesInUse(
    _In_      const struct DmInterruptLease* leases,
    _In_      uint32_t                       count,
    _Out_Opt_ uint32_t*                      index);

/**
 * @brief Checks the buffer, principal, allocation and operation of an
 * OSIOCTLREQUEST_INTERRUPT_CONTROL request. Changes nothing. Failures are
 * logged.
 *
 * @param lines     The leases of the device.
 * @param principal The process of the driver, verified by the transport.
 * @param buffer    The request buffer.
 * @param length    The size of the buffer.
 * @return OS_EOK when buffer holds a struct DeviceInterruptSourceRequest with
 *         a known operation. OS_EINVALPARAMS for a bad buffer or operation.
 *         OS_EPERMISSIONS when the principal or the allocation is UUID_INVALID.
 */
__EXTERN oserr_t
DmInterruptRequestCheck(
    _In_ const struct DmInterruptLines* lines,
    _In_ uuid_t                         principal,
    _In_ const void*                    buffer,
    _In_ size_t                         length);

/**
 * @brief Checks a reservation against the leases of the device: the lease of
 * the line is free or held by the same allocation of the same process, and
 * the allocation holds no other line. Changes nothing. Failures are logged.
 *
 * @param lines     The leases of the device.
 * @param principal The process of the driver.
 * @param request   A checked reservation. Its Index must be below lines->Count.
 * @return OS_EOK, OS_EBUSY when another allocation or process holds the
 *         line, or OS_EINVALPARAMS when the allocation holds another line.
 */
__EXTERN oserr_t
DmInterruptLeaseCheck(
    _In_ const struct DmInterruptLines*             lines,
    _In_ uuid_t                                     principal,
    _In_ const struct DeviceInterruptSourceRequest* request);

/**
 * @brief Attaches a line to the allocation of a reservation with
 * DeviceInterruptBusAttach and records the lease. Call it only after
 * DmInterruptLeaseCheck accepted the request.
 *
 * When the attach fails and the line had no lease, the allocation is closed
 * again, because the line may be attached when only the copy of the answer
 * failed. When that close fails too, the lease is kept as
 * DmInterruptLeasePending so the line is not given to another allocation.
 *
 * @param lines     The leases of the device.
 * @param principal The process of the driver.
 * @param request   The reservation.
 * @param line      The line of request->Index as the bus resolved it.
 * @return OS_EOK, or the error of the attach, which is logged. OS_EBUSY from
 *         the kernel becomes OS_EUNKNOWN when the lease may have changed, so
 *         the driver cleans up instead of retrying.
 */
__EXTERN oserr_t
DmInterruptLeaseAttach(
    _InOut_ struct DmInterruptLines*                   lines,
    _In_    uuid_t                                     principal,
    _In_    const struct DeviceInterruptSourceRequest* request,
    _In_    const struct DmInterruptLine*              line);

/**
 * @brief Runs an enable, disable or release request. The request must have
 * passed DmInterruptRequestCheck and must not be a reservation. The lease is
 * found by the allocation of the request.
 *
 * Disable needs nothing here: the DDK stops delivery itself. Enable asks the
 * kernel whether the allocation is still attached. Release closes the
 * allocation and clears the lease.
 *
 * @param lines     The leases of the device.
 * @param principal The process of the driver.
 * @param request   The request.
 * @return OS_EOK. OS_EINVALPARAMS when Index is not 0. OS_EPERMISSIONS when
 *         another process holds the allocation. OS_ENOENT when an enable
 *         finds no lease. The error of the kernel otherwise. Failures are
 *         logged.
 */
__EXTERN oserr_t
DmInterruptLeaseControl(
    _InOut_ struct DmInterruptLines*                   lines,
    _In_    uuid_t                                     principal,
    _In_    const struct DeviceInterruptSourceRequest* request);

#endif //!__DEVICED_CORE_INTERRUPT_LEASES_H__
