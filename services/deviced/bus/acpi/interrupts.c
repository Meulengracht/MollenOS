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
 * x86 it is an ISA IRQ or a GSI, and a MADT override can move an ISA IRQ to
 * another pin. The kernel applies the override when the line is reserved
 * (ArchInterruptTranslateLine), so the number stays the one firmware gives.
 *
 * The flags of the answer are the ones that the line will have, not always the ones
 * of the descriptor. On x86 the MADT or the default of the ISA bus can replace the
 * trigger and the polarity. The kernel returns the final flags with the controller. A
 * driver chooses from them how it handles the line, and the line is attached with them
 * too. The resource lines (bus-log.c) and the lines about a refusal keep the flags of
 * the descriptor, as they show what firmware says. A reservation logs one warning when
 * the kernel uses another trigger or polarity (__WarnReplacedTrigger). The kernel can't
 * log it, as the driver reserves with the final flags. A query logs nothing, as a driver
 * can ask more than once.
 *
 * The lines past the Interrupt descriptors are the GpioInt connections, in
 * their order (stage N3 of docs/acpi-input-design.md). Such a line exists
 * once the GPIO controller's driver gave its pin a line of its own
 * (connections.c), and is then an ordinary GSIV line with the flags the bus
 * chose for it. Before the line is attached for the device's driver, the
 * GPIO controller's driver sets up the hardware between pin and line, and
 * it undoes that after the line is released.
 *
 * When the process of the driver ends, AcpiInterruptsRelease releases the
 * lines it left reserved and the pins they connected.
 */

#include <bus/acpi/device.h>
#include <ddk/interrupts/bus.h>
#include <ddk/types/interrupt_source.h>
#include <os/syslog.h>
#include <os/types/interrupt_controller.h>

// Asks the kernel which controller has the line of an interrupt, and which flags the
// line will have. The kernel refuses a line the architecture can't use, for example an
// active low line on AArch64.
static oserr_t
__ResolveController(
    _In_  const struct AcpiInterrupt* interrupt,
    _Out_ uuid_t*                     controller,
    _Out_ unsigned int*               acpiConform)
{
    InterruptLineSourceIdentity_t identity = {
        .Version = 2,
        .AcpiConform = interrupt->AcpiConform,
        .Line = interrupt->Gsiv,
        .Kind = InterruptLineSourceGsiv
    };

    return DeviceInterruptLineSourceResolve(&identity, controller, acpiConform);
}

// Names the trigger and polarity of a line for the log.
static const char*
__GetTriggerName(
    _In_ unsigned int acpiConform)
{
    if (acpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE) {
        return (acpiConform & INTERRUPT_ACPICONFORM_POLARITY) ? "level, active low" : "level, active high";
    }
    return (acpiConform & INTERRUPT_ACPICONFORM_POLARITY) ? "edge, active low" : "edge, active high";
}

// Logs a warning when the kernel uses another trigger or polarity for a line than
// firmware gives. The other flags are not compared, as they do not change how the
// line behaves.
static void
__WarnReplacedTrigger(
    _In_ const struct AcpiBusDevice* device,
    _In_ uint32_t                    index,
    _In_ const struct AcpiInterrupt* interrupt,
    _In_ unsigned int                acpiConform)
{
    const unsigned int triggerFlags = INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY;

    if (((interrupt->AcpiConform ^ acpiConform) & triggerFlags) == 0) {
        return;
    }
    WARNING("acpi: line %u of %s (GSIV %u) is %s in the firmware, but the kernel uses %s",
            index, device->Node->Description.Path, interrupt->Gsiv,
            __GetTriggerName(interrupt->AcpiConform), __GetTriggerName(acpiConform));
}

// Finds the line of an index: an Interrupt descriptor of _CRS, or a routed
// GpioInt pin, whose route is returned too. A GpioInt pin without a route
// has no line.
static oserr_t
__FindLine(
    _In_  struct AcpiBusDevice*  device,
    _In_  uint32_t               index,
    _Out_ struct AcpiInterrupt*  line,
    _Out_ struct AcpiBusRoute**  route)
{
    const struct AcpiResources* resources = &device->Node->Resources;
    struct AcpiBusRoute*        routed;

    *route = NULL;
    if (index < resources->InterruptCount) {
        *line = resources->Interrupts[index];
        return OS_EOK;
    }

    routed = AcpiConnectionsRoutedLine(device, index);
    if (routed == NULL) {
        return OS_ENOTSUPPORTED;
    }
    line->Gsiv = routed->Gsiv;
    line->AcpiConform = routed->AcpiConform;
    line->WakeCapable = 0;
    *route = routed;
    return OS_EOK;
}

oserr_t
AcpiInterruptQuery(
    _In_    struct AcpiBusDevice* device,
    _InOut_ void*                 buffer,
    _In_    size_t                length)
{
    struct DeviceInterruptSourceQuery* query = buffer;
    struct DeviceInterruptSourceQuery  result = { 0 };
    struct AcpiInterrupt               line;
    struct AcpiInterrupt*              interrupt = &line;
    struct AcpiBusRoute*               route;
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

    if (__FindLine(device, query->Index, &line, &route) != OS_EOK) {
        WARNING("acpi: %s has no interrupt line %u (%u lines, %u of them GpioInt pins)",
                device->Node->Description.Path, query->Index, AcpiBusDeviceLineCount(device),
                device->RouteCount);
        return OS_ENOTSUPPORTED;
    }

    // The answer is written only when every step worked, so a failed query
    // leaves the request as it was.
    status = __ResolveController(interrupt, &result.ControllerID, &result.Line.AcpiConform);
    if (status != OS_EOK) {
        ERROR("acpi: line %u of %s (GSIV %u, flags 0x%x) is refused by the kernel (%u)",
              query->Index, device->Node->Description.Path, interrupt->Gsiv, interrupt->AcpiConform, status);
        return status;
    }

    result.Index = query->Index;
    result.Kind = InterruptSourceFixedLine;
    result.Line.Line = (int)interrupt->Gsiv;
    result.Line.Pin = INTERRUPT_NONE;
    *query = result;
    TRACE("acpi: line %u of %s is GSIV %u of controller %u, flags 0x%x", result.Index,
          device->Node->Description.Path, interrupt->Gsiv, result.ControllerID, result.Line.AcpiConform);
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
        .Count = AcpiBusDeviceLineCount(device),
        .DeviceId = *device->DeviceId,
        .Bus = "acpi",
        .Name = device->Node->Description.Path
    };
    return lines;
}

// Steps:
// 1. Check that the index has a line, then the leases (DmInterruptLeaseCheck).
// 2. Ask the kernel for the controller of the line and the flags it will have. Warn
//    when their trigger or polarity is not the one of the firmware.
// 3. For a routed GpioInt pin, have the GPIO controller's driver set up the
//    hardware between pin and line.
// 4. Attach the line to the allocation with the flags of step 2 and record the
//    lease (DmInterruptLeaseAttach, which cleans up on failure). The driver
//    allocated the line with the flags of its query, which are the same. The
//    kernel compares the two. A failed attach undoes step 3.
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
    struct AcpiInterrupt   interrupt;
    struct AcpiBusRoute*   route;
    struct DmInterruptLine line = { 0 };
    oserr_t                status;
    oserr_t                undo;

    if (request->Index >= lines->Count || __FindLine(device, request->Index, &interrupt, &route) != OS_EOK) {
        WARNING("acpi: %s has no interrupt line %u to reserve (%u lines)",
                device->Node->Description.Path, request->Index, lines->Count);
        return OS_EINVALPARAMS;
    }

    status = DmInterruptLeaseCheck(lines, principal, request);
    if (status != OS_EOK) {
        return status;
    }

    status = __ResolveController(&interrupt, &line.ControllerId, &line.Flags);
    if (status != OS_EOK) {
        ERROR("acpi: line %u of %s (GSIV %u, flags 0x%x) is refused by the kernel (%u)",
              request->Index, device->Node->Description.Path, interrupt.Gsiv, interrupt.AcpiConform, status);
        return status;
    }

    // A driver can repeat the request for a line it holds, after a lost answer for
    // example. The first request has logged the warning then.
    if (!DmInterruptLeaseInUse(&lines->Leases[request->Index])) {
        __WarnReplacedTrigger(device, request->Index, &interrupt, line.Flags);
    }

    if (route != NULL) {
        status = AcpiConnectionsConnectLine(device, route);
        if (status != OS_EOK) {
            return status;
        }
    }

    line.Line = interrupt.Gsiv;
    status = DmInterruptLeaseAttach(lines, principal, request, &line);
    if (status != OS_EOK && route != NULL) {
        undo = AcpiConnectionsDisconnectLine(device, route);
        if (undo != OS_EOK) {
            ERROR("acpi: line %u of %s stays connected after its attach failed (%u)",
                  request->Index, device->Node->Description.Path, undo);
        }
    }
    return status;
}

// Releases a lease, then has the GPIO controller's driver undo the hardware
// of a routed line once no lease of the line is left. A lease whose release
// the kernel refused keeps its line connected.
static oserr_t
__Release(
    _In_    struct AcpiBusDevice*                      device,
    _InOut_ struct DmInterruptLines*                   lines,
    _In_    uuid_t                                     principal,
    _In_    const struct DeviceInterruptSourceRequest* request)
{
    struct AcpiInterrupt interrupt;
    struct AcpiBusRoute* route = NULL;
    uint32_t             index = UINT32_MAX;
    oserr_t              status;

    // The request names the allocation. The line is the one of its lease.
    for (uint32_t i = 0; i < lines->Count; i++) {
        if (lines->Leases[i].State != DmInterruptLeaseFree && lines->Leases[i].Allocation == request->Allocation &&
            lines->Leases[i].Principal == principal) {
            index = i;
            break;
        }
    }

    status = DmInterruptLeaseControl(lines, principal, request);
    if (status != OS_EOK || index == UINT32_MAX || lines->Leases[index].State != DmInterruptLeaseFree) {
        return status;
    }

    if (__FindLine(device, index, &interrupt, &route) == OS_EOK && route != NULL &&
        route->Line != AcpiRouteLineIdle) {
        // The line is released either way. A failed disconnect is logged
        // once and leaves the pin in the unknown state. The next reservation
        // then disconnects it again before it connects it
        // (AcpiConnectionsConnectLine), so the controller counts it once.
        (void)AcpiConnectionsDisconnectLine(device, route);
    }
    return OS_EOK;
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
    if (request->Operation == DeviceInterruptSourceRelease) {
        return __Release(device, &lines, principal, request);
    }
    return DmInterruptLeaseControl(&lines, principal, request);
}

void
AcpiInterruptsRelease(
    _InOut_ struct AcpiBusDevice* device)
{
    struct DeviceInterruptSourceRequest request;
    uint32_t                            count = AcpiBusDeviceLineCount(device);
    uint32_t                            first = device->Node->Resources.InterruptCount;
    uuid_t                              principal;
    oserr_t                             status;

    for (uint32_t i = 0; i < count; i++) {
        if (!DmInterruptLeaseInUse(&device->Leases[i])) {
            continue;
        }

        // A release names the allocation and always uses index 0. The lease
        // is found by its allocation and checked against its own process.
        principal = device->Leases[i].Principal;
        request.Operation = DeviceInterruptSourceRelease;
        request.Allocation = device->Leases[i].Allocation;
        request.Index = 0;
        status = AcpiInterruptControl(device, principal, &request, sizeof(request));
        if (status != OS_EOK) {
            ERROR("acpi: line %u of %s, allocation %u of process %u, stays reserved (%u)",
                  i, device->Node->Description.Path, request.Allocation, principal, status);
        }
    }

    // A pin whose disconnect failed is in the unknown state. The next
    // reservation would disconnect it first, but the device may get no other
    // driver, so it is disconnected now. A line that is still leased keeps
    // its pin.
    for (uint32_t r = 0; r < device->RouteCount; r++) {
        if (device->Routes[r].Line == AcpiRouteLineIdle || DmInterruptLeaseInUse(&device->Leases[first + r])) {
            continue;
        }

        // The disconnect logs a failure only once per route, so the cleanup
        // adds its own line.
        status = AcpiConnectionsDisconnectLine(device, &device->Routes[r]);
        if (status != OS_EOK) {
            ERROR("acpi: route %u of %s stays connected (%u)", r, device->Node->Description.Path, status);
        }
    }
}
