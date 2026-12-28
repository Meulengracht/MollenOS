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
 * Evaluation of one object of a device for the device's driver
 * (OSIOCTLREQUEST_ACPI_EVALUATE, ddk/devices/acpi-evaluate.h). The ACPI
 * device bus (bus/acpi/device.c) checks the request with
 * AcpiEvaluateCheckRequest and hands it to AcpiNamespaceEvaluate, as the PCI
 * code does for the ACPI node of a function (bus/pci/acpi-query.c). That call
 * queues it for the AML thread (namespace.c). On the AML thread,
 * AcpiEvaluateRun (evaluate.c) finds the object, runs it and packs the
 * result. This header does not include ACPICA, so the bus cannot call it.
 *
 * Only built in builds with ACPI support.
 */

#ifndef __FIRMWARE_ACPI_EVALUATE_H__
#define __FIRMWARE_ACPI_EVALUATE_H__

#include <ddk/devices/acpi.h>
#include <ddk/devices/acpi-evaluate.h>
#include <os/osdefs.h>

/**
 * @brief The input and the result of one evaluation, as the request to the
 * AML thread holds them.
 *   Device  The ACPICA handle of the device (AcpiNode.Handle or
 *           AcpiPciNode.Handle).
 *   Path    The path of the device, which must still name Device.
 *   Call    The request of the driver: the name and the arguments on the
 *           way in, the result on the way out.
 */
struct AcpiEvaluation {
    void*                            Device;
    char                             Path[ACPI_DEVICE_MAX_PATH];
    struct DeviceAcpiEvaluateRequest Call;
};

/**
 * @brief Checks a request of a driver before the AML thread is asked: the
 * version, the name and the packed arguments. Allowed names are _DSM and
 * names that do not start with an underscore. Each character must be one a
 * name segment may hold (A to Z, 0 to 9 and the underscore, no digit
 * first). Logs one line for a refused request.
 *
 * @param path    The path of the device, for the log.
 * @param request The request.
 * @return OS_EOK. OS_EINVALPARAMS for a wrong version, a malformed name or
 *         malformed arguments. OS_EPERMISSIONS for a name that is refused.
 */
__EXTERN oserr_t
AcpiEvaluateCheckRequest(
    _In_ const char*                             path,
    _In_ const struct DeviceAcpiEvaluateRequest* request);

/**
 * @brief Evaluates one object of a device on the AML thread, and waits for
 * the answer, at most until the deadline of an evaluation (namespace.c).
 * The input is copied into the request to the AML thread first.
 *
 * @param device The ACPICA handle of the device.
 * @param path   The path of the device.
 * @param call   A request that passed AcpiEvaluateCheckRequest. Receives the
 *               result on success, and is left as it was otherwise.
 * @return OS_EOK, or what AcpiEvaluateRun answers. OS_ENOENT when the
 *         namespace is not loaded. OS_ETIMEOUT when the answer did not come
 *         before the deadline. OS_EOOM or OS_EUNKNOWN when the request could
 *         not be queued.
 */
__EXTERN oserr_t
AcpiNamespaceEvaluate(
    _In_    void*                             device,
    _In_    const char*                       path,
    _InOut_ struct DeviceAcpiEvaluateRequest* call);

/**
 * @brief Runs one evaluation (evaluate.c). Runs on the AML thread only:
 * AcpiNamespaceEvaluate queues it there.
 *
 * The device must still have its path. The object must be a direct child of
 * the device, and a method or a data object (an integer, a string, a buffer
 * or a package). Its result is packed into Call.
 *
 * @param evaluation The input. Receives the result in Call on success.
 * @return OS_EOK. OS_ENOENT when the device or the object is gone or the
 *         object is not a direct child. OS_ENOTSUPPORTED when the object or
 *         the result is of a kind that is not handed over, or the result
 *         does not fit. OS_EDEVFAULT when the AML failed. OS_EOOM when the
 *         arguments could not be allocated. OS_EPERMISSIONS when called
 *         outside the AML thread. Every error but OS_ENOENT for a missing
 *         object is logged.
 */
__EXTERN oserr_t
AcpiEvaluateRun(
    _InOut_ struct AcpiEvaluation* evaluation);

#endif //!__FIRMWARE_ACPI_EVALUATE_H__
