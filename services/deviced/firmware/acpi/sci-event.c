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
 * The event of the SCI (sci.h): the event descriptor that the fast handler
 * signals, and the I/O set the SCI job waits on. It is the same pattern as
 * the interrupt event of the PS/2 driver. It sits in its own file so the
 * host tests can put a fake in its place.
 */

#include <errno.h>
#include <event.h>
#include <firmware/acpi/sci.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <os/syslog.h>

oserr_t
AcpiSciEventCreate(
    _Out_ struct AcpiSciEvent* event)
{
    struct ioset_event setEvent = { .events = IOSETSYN };
    int                nonBlocking = 1;

    event->Set = -1;
    event->Descriptor = eventd(0, EVT_RESET_EVENT);
    if (event->Descriptor < 0) {
        WARNING("acpi: ACPI events are off: creating the SCI event failed (%i)", errno);
        return OS_EUNKNOWN;
    }
    if (ioctl(event->Descriptor, FIONBIO, &nonBlocking)) {
        WARNING("acpi: ACPI events are off: making the SCI event non-blocking failed (%i)", errno);
        goto failure;
    }

    event->Set = ioset(0);
    if (event->Set < 0) {
        WARNING("acpi: ACPI events are off: creating the I/O set of the SCI failed (%i)", errno);
        goto failure;
    }
    setEvent.data.iod = event->Descriptor;
    if (ioset_ctrl(event->Set, IOSET_ADD, event->Descriptor, &setEvent)) {
        WARNING("acpi: ACPI events are off: adding the SCI event to its I/O set failed (%i)", errno);
        goto failure;
    }
    return OS_EOK;

failure:
    AcpiSciEventDestroy(event);
    return OS_EUNKNOWN;
}

void
AcpiSciEventDestroy(
    _InOut_ struct AcpiSciEvent* event)
{
    if (event->Set >= 0 && close(event->Set)) {
        ERROR("acpi: SCI: closing the I/O set failed (%i)", errno);
    }
    if (event->Descriptor >= 0 && close(event->Descriptor)) {
        ERROR("acpi: SCI: closing the SCI event failed (%i)", errno);
    }
    event->Set = -1;
    event->Descriptor = -1;
}

oserr_t
AcpiSciEventWait(
    _In_ struct AcpiSciEvent* event)
{
    struct ioset_event setEvent;
    int                count;

    // ioset_wait waits through the job's asynchronous context, so other jobs
    // of deviced run meanwhile.
    count = ioset_wait(event->Set, &setEvent, 1, NULL);
    if (count < 0) {
        ERROR("acpi: SCI: waiting for the interrupt event failed (%i)", errno);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

void
AcpiSciEventTake(
    _In_ struct AcpiSciEvent* event)
{
    unsigned int value;
    int          raised = 0;

    // libc does not set errno when the read fails, so errno is cleared first.
    if (ioctl(event->Descriptor, FIONREAD, &raised)) {
        WARNING("acpi: SCI: querying the interrupt event failed: %i", errno);
        return;
    }
    if (raised > 0) {
        errno = 0;
        if (read(event->Descriptor, &value, sizeof(unsigned int)) != sizeof(unsigned int)) {
            WARNING("acpi: SCI: taking the interrupt event failed: %i", errno);
        }
    }
}
