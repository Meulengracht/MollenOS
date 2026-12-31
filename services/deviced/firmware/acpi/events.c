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
 * ACPI notifications and events in deviced. The handlers only log in
 * this stage: devices that come and go (Notify 0x00 and 0x01), the GED and
 * handing the power button to powerd come with later stages of
 * docs/acpi-device-bus-design.md. The SCI of x86 is set up in sci.c, and
 * AcpiEventsEnable sets up the GPEs and the fixed power button once it is
 * there.
 */

#include <firmware/acpi/events.h>
#include <firmware/acpi/power.h>
#include <os/syslog.h>

/**
 * Whether deviced installed the handler of the fixed power button, so the
 * power-off preparation knows whether there is an event to turn off.
 */
enum __PowerButtonState {
    __PowerButtonNotInstalled,
    __PowerButtonInstalled
};

/**
 * The counts of the wake setup, for its summary line.
 *   Devices  present devices with a _PRW that were set up for wake.
 *   Failed   devices whose _PRW failed, was malformed or was refused.
 */
struct __WakeCounts {
    uint32_t Devices;
    uint32_t Failed;
};

static enum __PowerButtonState g_powerButton = __PowerButtonNotInstalled;

// ACPICA calls this for every Notify of AML, system notifications (below
// 0x80) and device notifications alike. ACPICA queues it with AcpiOsExecute,
// so it runs on the AML thread after the method that notified.
static void
__NotifyHandler(
    _In_ ACPI_HANDLE device,
    _In_ UINT32      notifyType,
    _In_ void*       context)
{
    ACPI_BUFFER path = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_STATUS status;

    _CRT_UNUSED(context);
    if (AcpiPowerHandleNotify(device, notifyType)) {
        return;
    }
    status = AcpiGetName(device, ACPI_FULL_PATHNAME, &path);
    if (ACPI_FAILURE(status)) {
        DEBUG("acpi: notify 0x%x for a device without a path (%s), not handled yet", notifyType,
              AcpiFormatException(status));
        return;
    }
    DEBUG("acpi: notify 0x%x for %s, not handled yet", notifyType, (const char*)path.Pointer);
    AcpiOsFree(path.Pointer);
}

// ACPICA calls this when the status of the fixed power button is set. It
// runs inside ACPICA's SCI handler, on the SCI job (sci.c), after ACPICA
// cleared the status, so it only logs. Handing the button to powerd is
// later work.
static UINT32
__PowerButtonPressed(
    _In_ void* context)
{
    _CRT_UNUSED(context);
    DEBUG("acpi: power button pressed");
    return ACPI_INTERRUPT_HANDLED;
}

// ACPICA calls this for fixed events (such as the power button) and GPEs.
// Neither exists on a hardware-reduced platform. It runs inside ACPICA's SCI
// handler, on the SCI job (sci.c), so it must not call ACPICA.
static void
__EventHandler(
    _In_ UINT32      eventType,
    _In_ ACPI_HANDLE device,
    _In_ UINT32      eventNumber,
    _In_ void*       context)
{
    _CRT_UNUSED(device);
    _CRT_UNUSED(context);

    if (eventType == ACPI_EVENT_TYPE_GPE) {
        DEBUG("acpi: GPE event 0x%x, not handled yet", eventNumber);
    } else if (eventType == ACPI_EVENT_TYPE_FIXED) {
        DEBUG("acpi: fixed event 0x%x, not handled yet", eventNumber);
    } else {
        ERROR("acpi: unknown global event type %u (number 0x%x)", eventType, eventNumber);
    }
}

ACPI_STATUS
AcpiEventsInstall(void)
{
    ACPI_STATUS status;

    status = AcpiInstallNotifyHandler(ACPI_ROOT_OBJECT, ACPI_ALL_NOTIFY, __NotifyHandler, NULL);
    if (ACPI_FAILURE(status)) {
        ERROR("AcpiEventsInstall: installing the notify handler failed: %s", AcpiFormatException(status));
        return status;
    }

    status = AcpiInstallGlobalEventHandler(__EventHandler, NULL);
    if (ACPI_FAILURE(status)) {
        ERROR("AcpiEventsInstall: installing the global event handler failed: %s", AcpiFormatException(status));
        return status;
    }
    return AE_OK;
}

/**
 * @brief Reads the wake GPE of one device from its _PRW (ACPI 6.5, 7.3.13).
 * Element 0 is the GPE number in the FADT's GPE blocks, or a package of a
 * GPE block device and the number in that block. Element 1 is the deepest
 * sleep state the device can wake from, and power resources may follow.
 *
 * @param object     The _PRW package.
 * @param gpeDevice  Receives the GPE block device, NULL for the FADT blocks.
 * @param gpeNumber  Receives the GPE number.
 * @return AE_OK, or AE_AML_OPERAND_TYPE when the package is malformed.
 */
static ACPI_STATUS
__ReadPrw(
    _In_  const ACPI_OBJECT* object,
    _Out_ ACPI_HANDLE*       gpeDevice,
    _Out_ UINT32*            gpeNumber)
{
    const ACPI_OBJECT* gpe;

    if (object->Type != ACPI_TYPE_PACKAGE || object->Package.Count < 2 ||
        object->Package.Elements[1].Type != ACPI_TYPE_INTEGER) {
        return AE_AML_OPERAND_TYPE;
    }

    gpe = &object->Package.Elements[0];
    if (gpe->Type == ACPI_TYPE_INTEGER) {
        *gpeDevice = NULL;
        *gpeNumber = (UINT32)gpe->Integer.Value;
        return AE_OK;
    }
    if (gpe->Type == ACPI_TYPE_PACKAGE && gpe->Package.Count == 2 &&
        gpe->Package.Elements[0].Type == ACPI_TYPE_LOCAL_REFERENCE &&
        gpe->Package.Elements[1].Type == ACPI_TYPE_INTEGER) {
        *gpeDevice = gpe->Package.Elements[0].Reference.Handle;
        *gpeNumber = (UINT32)gpe->Package.Elements[1].Integer.Value;
        return AE_OK;
    }
    return AE_AML_OPERAND_TYPE;
}

// Logs, at debug level, why the wake GPE of a device was not set up, with
// the device's path.
static void
__LogWakeFailure(
    _In_ ACPI_HANDLE device,
    _In_ const char* what,
    _In_ ACPI_STATUS reason)
{
    ACPI_BUFFER path = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_STATUS status;

    status = AcpiGetName(device, ACPI_FULL_PATHNAME, &path);
    if (ACPI_FAILURE(status)) {
        DEBUG("acpi: %s of a device without a path failed: %s", what, AcpiFormatException(reason));
        return;
    }
    DEBUG("acpi: %s of %s failed: %s", what, (const char*)path.Pointer, AcpiFormatException(reason));
    AcpiOsFree(path.Pointer);
}

// Called by ACPICA for each present device. A device with a _PRW gets its
// GPE marked for wake (AcpiSetupGpeForWake), so AcpiUpdateAllGpes leaves it
// disabled at runtime. A failure is counted and logged at debug level, as it
// can repeat per device, and the walk goes on.
static ACPI_STATUS
__SetupWakeGpe(
    _In_ ACPI_HANDLE device,
    _In_ UINT32      level,
    _In_ void*       context,
    _In_ void**      returnValue)
{
    struct __WakeCounts* counts = context;
    ACPI_BUFFER          buffer = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_HANDLE          gpeDevice;
    UINT32               gpeNumber;
    ACPI_STATUS          status;

    _CRT_UNUSED(level);
    _CRT_UNUSED(returnValue);

    status = AcpiEvaluateObject(device, "_PRW", NULL, &buffer);
    if (status == AE_NOT_FOUND) {
        return AE_OK;
    }
    if (ACPI_FAILURE(status)) {
        __LogWakeFailure(device, "_PRW", status);
        counts->Failed++;
        return AE_OK;
    }

    status = __ReadPrw(buffer.Pointer, &gpeDevice, &gpeNumber);
    if (ACPI_FAILURE(status)) {
        __LogWakeFailure(device, "reading _PRW", status);
        counts->Failed++;
        AcpiOsFree(buffer.Pointer);
        return AE_OK;
    }
    status = AcpiSetupGpeForWake(device, gpeDevice, gpeNumber);
    if (ACPI_FAILURE(status)) {
        __LogWakeFailure(device, "setting up the wake GPE", status);
        counts->Failed++;
    } else {
        counts->Devices++;
    }
    AcpiOsFree(buffer.Pointer);
    return AE_OK;
}

void
AcpiEventsEnable(void)
{
    struct __WakeCounts counts = { 0 };
    ACPI_STATUS         status;

    // ACPICA wants AcpiUpdateAllGpes after the _PRW methods ran
    // (evxfgpe.c): a GPE that a _PRW names is only for wake and stays
    // disabled, every other GPE with a _Lxx or _Exx method is enabled.
    status = AcpiGetDevices(NULL, __SetupWakeGpe, &counts, NULL);
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: walking the namespace for _PRW failed: %s", AcpiFormatException(status));
    }
    status = AcpiUpdateAllGpes();
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: enabling the GPEs failed: %s", AcpiFormatException(status));
    }

    // A FADT with ACPI_FADT_POWER_BUTTON has a control method button
    // (PNP0C0C) instead, whose Notify 0x80 the notify handler logs.
    if (!(AcpiGbl_FADT.Flags & ACPI_FADT_POWER_BUTTON)) {
        status = AcpiInstallFixedEventHandler(ACPI_EVENT_POWER_BUTTON, __PowerButtonPressed, NULL);
        if (ACPI_FAILURE(status)) {
            WARNING("acpi: the power button is not logged: %s", AcpiFormatException(status));
        } else {
            g_powerButton = __PowerButtonInstalled;
        }
    }

    if (counts.Failed != 0) {
        WARNING("acpi: %u devices with _PRW could not be set up for wake", counts.Failed);
    }
    DEBUG("acpi: GPEs enabled, %u wake GPEs from _PRW, fixed power button %s", counts.Devices,
          g_powerButton == __PowerButtonInstalled ? "logged" : "absent");
}

ACPI_STATUS
AcpiEventsStop(void)
{
    ACPI_STATUS status;

    if (g_powerButton != __PowerButtonInstalled) {
        return AE_OK;
    }
    status = AcpiDisableEvent(ACPI_EVENT_POWER_BUTTON, 0);
    if (ACPI_FAILURE(status)) {
        ERROR("acpi: turning the power button event off failed: %s", AcpiFormatException(status));
    }
    return status;
}
