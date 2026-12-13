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
 * The interrupt lines of a device of the ACPI device bus (stage B2 of
 * docs/acpi-device-bus-design.md, "Interrupt lines (D18)"). The lines come
 * from the interrupt descriptors of _CRS, in descriptor order, so the index a
 * driver asks for is the position of the line there.
 *
 * The kernel names an ACPI line by its GSIV: the bus resolves an identity of
 * the GSIV kind, with the trigger, polarity and sharing of the descriptor,
 * and the kernel's architecture hook (ArchInterruptResolveGsiv) decides which
 * line and controller that is, or refuses it. The driver then reserves the
 * line, and the bus attaches it to the driver's allocation with
 * DeviceInterruptBusAttach. Reserve, enable, disable and release use the
 * lease code that the platform bus uses too (core/interrupt-leases.c). This
 * file only finds the line of an index and names the device in the log. An
 * ACPI device has no prepare stage, unlike a platform device: the device
 * manager only passes requests from the bound driver.
 *
 * The answer gives the GSIV as the line, which is the line on AArch64. On
 * x86 a MADT override can move an ISA IRQ to another pin, and the kernel
 * refuses fixed lines there until stage A4.
 */

#include <bus/acpi/device.h>
#include <ddk/interrupts/bus.h>
#include <ddk/types/interrupt-source.h>
#include <ddk/utils.h>
#include <os/types/interrupt_controller.h>

// Asks the kernel which controller has the line of an interrupt. The kernel
// refuses a line the architecture can't use, for example an active low line
// on AArch64.
static oserr_t
__ResolveController(
    _In_  const struct AcpiInterrupt* interrupt,
    _Out_ uuid_t*                     controller)
{
    InterruptLineSourceIdentity_t identity = {
        .Version = 2,
        .AcpiConform = interrupt->AcpiConform,
        .Line = interrupt->Gsiv,
        .Kind = InterruptLineSourceGsiv
    };

    return DeviceInterruptLineSourceResolve(&identity, controller);
}

oserr_t
AcpiInterruptQuery(
    _In_    struct AcpiBusDevice* device,
    _InOut_ void*                 buffer,
    _In_    size_t                length)
{
    const struct AcpiResources*        resources = &device->Node->Resources;
    struct DeviceInterruptSourceQuery* query = buffer;
    struct DeviceInterruptSourceQuery  result = { 0 };
    const struct AcpiInterrupt*        interrupt;
    oserr_t                            status;

    if (query == NULL || length != sizeof(*query)) {
        WARNING("acpi: %s got an interrupt query buffer %p of length %zu",
                device->Node->Description.Path, buffer, length);
        return OS_EINVALPARAMS;
    }

    if (query->Kind || query->ControllerID || query->Line.Line || query->Line.Pin || query->Line.AcpiConform) {
        WARNING("acpi: %s got an interrupt query for line %u with fields set (kind %u, controller %u)",
                device->Node->Description.Path, query->Index, query->Kind, query->ControllerID);
        return OS_EINVALPARAMS;
    }

    if (query->Index >= resources->InterruptCount) {
        WARNING("acpi: %s has %u interrupt lines, line %u was asked for",
                device->Node->Description.Path, resources->InterruptCount, query->Index);
        return OS_ENOTSUPPORTED;
    }

    // The answer is written only when every step worked, so a failed query
    // leaves the request as it was.
    interrupt = &resources->Interrupts[query->Index];
    status = __ResolveController(interrupt, &result.ControllerID);
    if (status != OS_EOK) {
        ERROR("acpi: line %u of %s (GSIV %u, flags 0x%x) is refused by the kernel (%u)",
              query->Index, device->Node->Description.Path, interrupt->Gsiv, interrupt->AcpiConform, status);
        return status;
    }

    result.Index = query->Index;
    result.Kind = InterruptSourceFixedLine;
    result.Line.Line = (int)interrupt->Gsiv;
    result.Line.Pin = INTERRUPT_NONE;
    result.Line.AcpiConform = interrupt->AcpiConform;
    *query = result;
    TRACE("acpi: line %u of %s is GSIV %u of controller %u", result.Index, device->Node->Description.Path,
          interrupt->Gsiv, result.ControllerID);
    return OS_EOK;
}

// Gives the leases of a device to the shared lease code
// (core/interrupt-leases.h).
static struct DmInterruptLines
__InterruptLines(
    _In_ struct AcpiBusDevice* device)
{
    struct DmInterruptLines lines = {
        .Leases = device->Leases,
        .Count = device->Node->Resources.InterruptCount,
        .DeviceId = *device->DeviceId,
        .Bus = "acpi",
        .Name = device->Node->Description.Path
    };
    return lines;
}

// Steps:
// 1. Check that the index has a line, then the leases (DmInterruptLeaseCheck).
// 2. Ask the kernel for the controller of the line.
// 3. Attach the line to the allocation with the flags of the descriptor and
//    record the lease (DmInterruptLeaseAttach, which cleans up on failure).
// The checks run before the attach, so a refused request changes nothing.
// Step 2 sits between the two shared calls because only this bus knows how
// to name its line, and the kernel is asked only for an allowed request.
static oserr_t
__Reserve(
    _In_    struct AcpiBusDevice*                      device,
    _InOut_ struct DmInterruptLines*                   lines,
    _In_    uuid_t                                     principal,
    _In_    const struct DeviceInterruptSourceRequest* request)
{
    const struct AcpiInterrupt* interrupt;
    struct DmInterruptLine      line = { 0 };
    oserr_t                     status;

    if (request->Index >= lines->Count) {
        WARNING("acpi: %s has %u interrupt lines, line %u was reserved",
                device->Node->Description.Path, lines->Count, request->Index);
        return OS_EINVALPARAMS;
    }

    status = DmInterruptLeaseCheck(lines, principal, request);
    if (status != OS_EOK) {
        return status;
    }

    interrupt = &device->Node->Resources.Interrupts[request->Index];
    status = __ResolveController(interrupt, &line.ControllerId);
    if (status != OS_EOK) {
        ERROR("acpi: line %u of %s (GSIV %u, flags 0x%x) is refused by the kernel (%u)",
              request->Index, device->Node->Description.Path, interrupt->Gsiv, interrupt->AcpiConform, status);
        return status;
    }
    line.Line = interrupt->Gsiv;
    line.Flags = interrupt->AcpiConform;
    return DmInterruptLeaseAttach(lines, principal, request, &line);
}

// Steps:
// 1. Check the buffer, the process, the allocation and the operation
//    (DmInterruptRequestCheck).
// 2. A reservation goes to __Reserve.
// 3. Enable, disable and release go to DmInterruptLeaseControl, which finds
//    the lease by its allocation and checks its process before any change.
oserr_t
AcpiInterruptControl(
    _InOut_ struct AcpiBusDevice* device,
    _In_    uuid_t                principal,
    _In_    void*                 buffer,
    _In_    size_t                length)
{
    const struct DeviceInterruptSourceRequest* request = buffer;
    struct DmInterruptLines                    lines = __InterruptLines(device);
    oserr_t                                    status;

    status = DmInterruptRequestCheck(&lines, principal, buffer, length);
    if (status != OS_EOK) {
        return status;
    }

    if (request->Operation == DeviceInterruptSourceReserve) {
        return __Reserve(device, &lines, principal, request);
    }
    return DmInterruptLeaseControl(&lines, principal, request);
}
