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
 * ACPI Control Method Battery (PNP0C0A) and AC Adapter (ACPI0003) driver.
 *
 * Battery static info reads _BIX (20+ elements, ACPI 4.0+) first and falls
 * back to _BIF (13+ elements) when _BIX is missing, malformed, or fails.
 * Dynamic status reads _BST (4 integers) and preserves bit 3 (charge
 * limiting). AC adapter status reads _PSR (0 offline, 1 online).
 */

#include <firmware/acpi/power.h>
#include <os/syslog.h>
#include <string.h>

// ACPI notify codes for battery and AC adapter devices.
#define __ACPI_NOTIFY_BUS_CHECK             0x00U
#define __ACPI_NOTIFY_DEVICE_CHECK          0x01U
#define __ACPI_NOTIFY_STATUS_CHANGE         0x80U
#define __ACPI_NOTIFY_INFO_CHANGE           0x81U

// Minimum package element counts per ACPI 6.5 sections 10.2.2.1 - 10.2.2.6.
#define __ACPI_BIX_MIN_ELEMENTS             20U
#define __ACPI_BIF_MIN_ELEMENTS             13U
#define __ACPI_BST_MIN_ELEMENTS             4U

// _STA default when the method is missing (all standard + battery present bits).
#define __ACPI_POWER_STA_MISSING            0x1FU

/**
 * Whether static battery metadata (_BIX / _BIF) has been read for the current
 * seated battery pack.
 */
enum __AcpiBatteryInfoState {
    __AcpiBatteryInfoUnloaded = 0,
    __AcpiBatteryInfoLoaded
};

struct __AcpiBatteryDevice {
    ACPI_HANDLE                 Handle;
    enum __AcpiBatteryInfoState InfoState;
    struct AcpiBatterySnapshot  Snapshot;
};

struct __AcpiAcAdapterDevice {
    ACPI_HANDLE                  Handle;
    struct AcpiAcAdapterSnapshot Snapshot;
};

static struct __AcpiBatteryDevice   g_batteries[ACPI_POWER_MAX_BATTERIES];
static uint32_t                     g_batteryCount;
static struct __AcpiAcAdapterDevice g_acAdapters[ACPI_POWER_MAX_AC_ADAPTERS];
static uint32_t                     g_acAdapterCount;

/******************************************************************************
 * Helpers for reading ACPI objects.
 *****************************************************************************/

static ACPI_STATUS
__PowerGetCanonicalPath(
    _In_  ACPI_HANDLE handle,
    _Out_ char*       pathOut,
    _In_  size_t      pathSize)
{
    ACPI_BUFFER buffer = { pathSize, pathOut };
    ACPI_STATUS status;

    status = AcpiGetName(handle, ACPI_FULL_PATHNAME, &buffer);
    if (ACPI_FAILURE(status)) {
        return status;
    }
    pathOut[pathSize - 1] = '\0';
    return AE_OK;
}

static ACPI_STATUS
__PowerEvaluateInteger(
    _In_  ACPI_HANDLE handle,
    _In_  const char* name,
    _Out_ UINT64*     valueOut)
{
    ACPI_BUFFER  buffer = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_OBJECT* object;
    ACPI_STATUS  status;

    status = AcpiEvaluateObject(handle, (ACPI_STRING)name, NULL, &buffer);
    if (ACPI_FAILURE(status)) {
        return status;
    }
    object = buffer.Pointer;
    if (object == NULL || object->Type != ACPI_TYPE_INTEGER) {
        if (object != NULL) {
            AcpiOsFree(object);
        }
        return AE_TYPE;
    }
    *valueOut = object->Integer.Value;
    AcpiOsFree(object);
    return AE_OK;
}

static uint32_t
__ObjectToU32(
    _In_ const ACPI_OBJECT* object)
{
    if (object->Type != ACPI_TYPE_INTEGER) {
        return ACPI_POWER_VALUE_UNKNOWN;
    }
    if (object->Integer.Value > 0xFFFFFFFFULL) {
        return ACPI_POWER_VALUE_UNKNOWN;
    }
    return (uint32_t)object->Integer.Value;
}

// Copies a battery text field from either ACPI_TYPE_STRING or ACPI_TYPE_BUFFER
// (ASCII bytes, possibly without a trailing NUL). Non-string/buffer objects
// produce an empty string.
static void
__ObjectToText(
    _In_  const ACPI_OBJECT* object,
    _Out_ char*              out,
    _In_  size_t             outSize)
{
    const char* source;
    size_t      length;

    if (outSize == 0) {
        return;
    }
    out[0] = '\0';

    if (object->Type == ACPI_TYPE_STRING) {
        source = object->String.Pointer;
        length = object->String.Length;
    } else if (object->Type == ACPI_TYPE_BUFFER) {
        source = (const char*)object->Buffer.Pointer;
        length = object->Buffer.Length;
    } else {
        return;
    }

    if (source == NULL || length == 0) {
        return;
    }

    length = strnlen(source, length);
    if (length >= outSize) {
        length = outSize - 1;
    }
    memcpy(out, source, length);
    out[length] = '\0';
}

static void
__ClearBatteryMeasurements(
    _InOut_ struct AcpiBatterySnapshot* snapshot)
{
    snapshot->Unit = AcpiBatteryUnitMwh;
    snapshot->Technology = AcpiBatteryTechPrimary;
    snapshot->State = 0;
    snapshot->Percentage = ACPI_POWER_VALUE_UNKNOWN;
    snapshot->DesignCapacity = ACPI_POWER_VALUE_UNKNOWN;
    snapshot->LastFullCapacity = ACPI_POWER_VALUE_UNKNOWN;
    snapshot->DesignVoltageMv = ACPI_POWER_VALUE_UNKNOWN;
    snapshot->WarningCapacity = ACPI_POWER_VALUE_UNKNOWN;
    snapshot->LowCapacity = ACPI_POWER_VALUE_UNKNOWN;
    snapshot->CycleCount = ACPI_POWER_VALUE_UNKNOWN;
    snapshot->PresentRate = ACPI_POWER_VALUE_UNKNOWN;
    snapshot->RemainingCapacity = ACPI_POWER_VALUE_UNKNOWN;
    snapshot->PresentVoltageMv = ACPI_POWER_VALUE_UNKNOWN;
    snapshot->Model[0] = '\0';
    snapshot->Serial[0] = '\0';
    snapshot->BatteryType[0] = '\0';
    snapshot->OemInfo[0] = '\0';
}

static void
__UpdateBatteryPercentage(
    _InOut_ struct AcpiBatterySnapshot* snapshot)
{
    uint64_t percent;

    if (snapshot->RemainingCapacity == ACPI_POWER_VALUE_UNKNOWN ||
        snapshot->LastFullCapacity == ACPI_POWER_VALUE_UNKNOWN ||
        snapshot->LastFullCapacity == 0) {
        snapshot->Percentage = ACPI_POWER_VALUE_UNKNOWN;
        return;
    }

    percent = ((uint64_t)snapshot->RemainingCapacity * 100ULL) / (uint64_t)snapshot->LastFullCapacity;
    if (percent > 100ULL) {
        percent = 100ULL;
    }
    snapshot->Percentage = (uint32_t)percent;
}

/******************************************************************************
 * Battery evaluation (_STA, _BIX, _BIF, _BST).
 *****************************************************************************/

// Parses _BIX package elements (ACPI 6.5, section 10.2.2.2):
//   0  Revision (0 or 1)
//   1  PowerUnit (0 mWh, 1 mAh)
//   2  DesignCapacity
//   3  LastFullChargeCapacity
//   4  BatteryTechnology
//   5  DesignVoltage (mV)
//   6  DesignCapacityOfWarning
//   7  DesignCapacityOfLow
//   8  CycleCount
//   9..15 MeasurementAccuracy / Granularity / SwappingCapability
//  16  ModelNumber
//  17  SerialNumber
//  18  BatteryType
//  19  OEMInformation
static int
__ParseBixPackage(
    _In_    const ACPI_OBJECT*          object,
    _InOut_ struct AcpiBatterySnapshot* snapshot)
{
    const ACPI_OBJECT* elements;
    uint32_t           powerUnit;
    uint32_t           technology;

    if (object == NULL || object->Type != ACPI_TYPE_PACKAGE ||
        object->Package.Count < __ACPI_BIX_MIN_ELEMENTS) {
        return 0;
    }

    elements = object->Package.Elements;
    if (elements[0].Type != ACPI_TYPE_INTEGER ||
        (elements[0].Integer.Value != 0 && elements[0].Integer.Value != 1)) {
        return 0;
    }

    powerUnit = __ObjectToU32(&elements[1]);
    technology = __ObjectToU32(&elements[4]);
    snapshot->Unit = (powerUnit == 1U) ? AcpiBatteryUnitMah : AcpiBatteryUnitMwh;
    snapshot->DesignCapacity = __ObjectToU32(&elements[2]);
    snapshot->LastFullCapacity = __ObjectToU32(&elements[3]);
    snapshot->Technology = (technology == 1U) ? AcpiBatteryTechSecondary : AcpiBatteryTechPrimary;
    snapshot->DesignVoltageMv = __ObjectToU32(&elements[5]);
    snapshot->WarningCapacity = __ObjectToU32(&elements[6]);
    snapshot->LowCapacity = __ObjectToU32(&elements[7]);
    snapshot->CycleCount = __ObjectToU32(&elements[8]);
    __ObjectToText(&elements[16], snapshot->Model, sizeof(snapshot->Model));
    __ObjectToText(&elements[17], snapshot->Serial, sizeof(snapshot->Serial));
    __ObjectToText(&elements[18], snapshot->BatteryType, sizeof(snapshot->BatteryType));
    __ObjectToText(&elements[19], snapshot->OemInfo, sizeof(snapshot->OemInfo));
    return 1;
}

// Parses _BIF package elements (ACPI 6.5, section 10.2.2.1):
//   0  PowerUnit (0 mWh, 1 mAh)
//   1  DesignCapacity
//   2  LastFullChargeCapacity
//   3  BatteryTechnology
//   4  DesignVoltage (mV)
//   5  DesignCapacityOfWarning
//   6  DesignCapacityOfLow
//   7  BatteryCapacityGranularity1
//   8  BatteryCapacityGranularity2
//   9  ModelNumber
//  10  SerialNumber
//  11  BatteryType
//  12  OEMInformation
static int
__ParseBifPackage(
    _In_    const ACPI_OBJECT*          object,
    _InOut_ struct AcpiBatterySnapshot* snapshot)
{
    const ACPI_OBJECT* elements;
    uint32_t           powerUnit;
    uint32_t           technology;

    if (object == NULL || object->Type != ACPI_TYPE_PACKAGE ||
        object->Package.Count < __ACPI_BIF_MIN_ELEMENTS) {
        return 0;
    }

    elements = object->Package.Elements;
    powerUnit = __ObjectToU32(&elements[0]);
    technology = __ObjectToU32(&elements[3]);
    snapshot->Unit = (powerUnit == 1U) ? AcpiBatteryUnitMah : AcpiBatteryUnitMwh;
    snapshot->DesignCapacity = __ObjectToU32(&elements[1]);
    snapshot->LastFullCapacity = __ObjectToU32(&elements[2]);
    snapshot->Technology = (technology == 1U) ? AcpiBatteryTechSecondary : AcpiBatteryTechPrimary;
    snapshot->DesignVoltageMv = __ObjectToU32(&elements[4]);
    snapshot->WarningCapacity = __ObjectToU32(&elements[5]);
    snapshot->LowCapacity = __ObjectToU32(&elements[6]);
    snapshot->CycleCount = ACPI_POWER_VALUE_UNKNOWN;
    __ObjectToText(&elements[9], snapshot->Model, sizeof(snapshot->Model));
    __ObjectToText(&elements[10], snapshot->Serial, sizeof(snapshot->Serial));
    __ObjectToText(&elements[11], snapshot->BatteryType, sizeof(snapshot->BatteryType));
    __ObjectToText(&elements[12], snapshot->OemInfo, sizeof(snapshot->OemInfo));
    return 1;
}

static void
__ReadBatteryStaticInfo(
    _InOut_ struct __AcpiBatteryDevice* battery)
{
    ACPI_BUFFER buffer = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_STATUS status;
    int         parsed = 0;

    status = AcpiEvaluateObject(battery->Handle, "_BIX", NULL, &buffer);
    if (ACPI_SUCCESS(status)) {
        parsed = __ParseBixPackage(buffer.Pointer, &battery->Snapshot);
        if (!parsed) {
            WARNING("acpi: battery %s: malformed _BIX package, trying _BIF",
                    battery->Snapshot.Path);
        }
        if (buffer.Pointer != NULL) {
            AcpiOsFree(buffer.Pointer);
        }
    } else if (status != AE_NOT_FOUND) {
        WARNING("acpi: battery %s: _BIX failed (%s), trying _BIF",
                battery->Snapshot.Path, AcpiFormatException(status));
    }

    if (parsed) {
        battery->InfoState = __AcpiBatteryInfoLoaded;
        return;
    }

    buffer.Length = ACPI_ALLOCATE_BUFFER;
    buffer.Pointer = NULL;
    status = AcpiEvaluateObject(battery->Handle, "_BIF", NULL, &buffer);
    if (ACPI_SUCCESS(status)) {
        parsed = __ParseBifPackage(buffer.Pointer, &battery->Snapshot);
        if (!parsed) {
            WARNING("acpi: battery %s: malformed _BIF package", battery->Snapshot.Path);
        }
        if (buffer.Pointer != NULL) {
            AcpiOsFree(buffer.Pointer);
        }
    } else if (status != AE_NOT_FOUND) {
        WARNING("acpi: battery %s: _BIF failed: %s",
                battery->Snapshot.Path, AcpiFormatException(status));
    }

    if (parsed) {
        battery->InfoState = __AcpiBatteryInfoLoaded;
    }
}

static void
__ReadBatteryDynamicStatus(
    _InOut_ struct __AcpiBatteryDevice* battery)
{
    ACPI_BUFFER        buffer = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_OBJECT*       object;
    const ACPI_OBJECT* elements;
    ACPI_STATUS        status;

    status = AcpiEvaluateObject(battery->Handle, "_BST", NULL, &buffer);
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: battery %s: _BST failed: %s",
                battery->Snapshot.Path, AcpiFormatException(status));
        battery->Snapshot.State = 0;
        battery->Snapshot.PresentRate = ACPI_POWER_VALUE_UNKNOWN;
        battery->Snapshot.RemainingCapacity = ACPI_POWER_VALUE_UNKNOWN;
        battery->Snapshot.PresentVoltageMv = ACPI_POWER_VALUE_UNKNOWN;
        battery->Snapshot.Percentage = ACPI_POWER_VALUE_UNKNOWN;
        return;
    }

    object = buffer.Pointer;
    if (object == NULL || object->Type != ACPI_TYPE_PACKAGE ||
        object->Package.Count < __ACPI_BST_MIN_ELEMENTS) {
        WARNING("acpi: battery %s: malformed _BST package", battery->Snapshot.Path);
        if (object != NULL) {
            AcpiOsFree(object);
        }
        battery->Snapshot.State = 0;
        battery->Snapshot.PresentRate = ACPI_POWER_VALUE_UNKNOWN;
        battery->Snapshot.RemainingCapacity = ACPI_POWER_VALUE_UNKNOWN;
        battery->Snapshot.PresentVoltageMv = ACPI_POWER_VALUE_UNKNOWN;
        battery->Snapshot.Percentage = ACPI_POWER_VALUE_UNKNOWN;
        return;
    }

    elements = object->Package.Elements;
    battery->Snapshot.State = (elements[0].Type == ACPI_TYPE_INTEGER) ?
        (uint32_t)(elements[0].Integer.Value & 0x0FU) : 0U;
    battery->Snapshot.PresentRate = __ObjectToU32(&elements[1]);
    battery->Snapshot.RemainingCapacity = __ObjectToU32(&elements[2]);
    battery->Snapshot.PresentVoltageMv = __ObjectToU32(&elements[3]);
    AcpiOsFree(object);

    __UpdateBatteryPercentage(&battery->Snapshot);
}

static void
__EvaluateBattery(
    _InOut_ struct __AcpiBatteryDevice* battery,
    _In_    int                         reloadStaticInfo)
{
    UINT64                  sta = __ACPI_POWER_STA_MISSING;
    enum AcpiBatteryPresence wasPresent = battery->Snapshot.Presence;
    ACPI_STATUS             status;

    status = __PowerEvaluateInteger(battery->Handle, METHOD_NAME__STA, &sta);
    if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
        WARNING("acpi: battery %s: _STA failed: %s",
                battery->Snapshot.Path, AcpiFormatException(status));
        sta = 0;
    }

    if (!(sta & ACPI_STA_BATTERY_PRESENT)) {
        battery->Snapshot.Presence = AcpiBatteryAbsent;
        battery->InfoState = __AcpiBatteryInfoUnloaded;
        __ClearBatteryMeasurements(&battery->Snapshot);
        DEBUG("acpi: battery %s: absent", battery->Snapshot.Path);
        AcpiPowerReportBattery(&battery->Snapshot);
        return;
    }

    battery->Snapshot.Presence = AcpiBatteryPresent;
    if (reloadStaticInfo || wasPresent == AcpiBatteryAbsent ||
        battery->InfoState == __AcpiBatteryInfoUnloaded) {
        __ReadBatteryStaticInfo(battery);
    }
    __ReadBatteryDynamicStatus(battery);

    if (battery->Snapshot.Percentage == ACPI_POWER_VALUE_UNKNOWN) {
        DEBUG("acpi: battery %s: present state=0x%x pct=unknown model=%s",
              battery->Snapshot.Path, battery->Snapshot.State, battery->Snapshot.Model);
    } else {
        DEBUG("acpi: battery %s: present state=0x%x %u%% model=%s",
              battery->Snapshot.Path, battery->Snapshot.State,
              battery->Snapshot.Percentage, battery->Snapshot.Model);
    }
    AcpiPowerReportBattery(&battery->Snapshot);
}

/******************************************************************************
 * AC adapter evaluation (_PSR).
 *****************************************************************************/

static const char*
__AcStateLabel(
    _In_ enum AcpiAcAdapterState state)
{
    switch (state) {
        case AcpiAcOffline: return "offline";
        case AcpiAcOnline:  return "online";
        default:            return "unknown";
    }
}

static void
__EvaluateAcAdapter(
    _InOut_ struct __AcpiAcAdapterDevice* adapter)
{
    UINT64      psr = 0;
    ACPI_STATUS status;

    status = __PowerEvaluateInteger(adapter->Handle, "_PSR", &psr);
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: AC adapter %s: _PSR failed: %s",
                adapter->Snapshot.Path, AcpiFormatException(status));
        adapter->Snapshot.State = AcpiAcUnknown;
    } else if (psr == 0) {
        adapter->Snapshot.State = AcpiAcOffline;
    } else if (psr == 1) {
        adapter->Snapshot.State = AcpiAcOnline;
    } else {
        WARNING("acpi: AC adapter %s: unexpected _PSR value 0x%llx",
                adapter->Snapshot.Path, (unsigned long long)psr);
        adapter->Snapshot.State = AcpiAcUnknown;
    }

    DEBUG("acpi: AC adapter %s: %s",
          adapter->Snapshot.Path, __AcStateLabel(adapter->Snapshot.State));
    AcpiPowerReportAcAdapter(&adapter->Snapshot);
}

/******************************************************************************
 * Namespace discovery and Notify dispatch.
 *****************************************************************************/

static ACPI_STATUS
__BatteryInitCallback(
    _In_ ACPI_HANDLE handle,
    _In_ UINT32      level,
    _In_ void*       context,
    _In_ void**      returnValue)
{
    char                        path[ACPI_DEVICE_MAX_PATH];
    struct __AcpiBatteryDevice* battery;
    ACPI_STATUS                 status;

    _CRT_UNUSED(level);
    _CRT_UNUSED(context);
    _CRT_UNUSED(returnValue);

    status = __PowerGetCanonicalPath(handle, path, sizeof(path));
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: battery path lookup failed: %s", AcpiFormatException(status));
        return AE_OK;
    }

    if (g_batteryCount >= ACPI_POWER_MAX_BATTERIES) {
        WARNING("acpi: battery %s ignored, maximum of %u reached",
                path, ACPI_POWER_MAX_BATTERIES);
        return AE_OK;
    }

    battery = &g_batteries[g_batteryCount++];
    memset(battery, 0, sizeof(*battery));
    battery->Handle = handle;
    battery->InfoState = __AcpiBatteryInfoUnloaded;
    strncpy(battery->Snapshot.Path, path, sizeof(battery->Snapshot.Path) - 1);
    battery->Snapshot.Path[sizeof(battery->Snapshot.Path) - 1] = '\0';
    __ClearBatteryMeasurements(&battery->Snapshot);

    __EvaluateBattery(battery, 1);
    return AE_OK;
}

static ACPI_STATUS
__AcAdapterInitCallback(
    _In_ ACPI_HANDLE handle,
    _In_ UINT32      level,
    _In_ void*       context,
    _In_ void**      returnValue)
{
    char                          path[ACPI_DEVICE_MAX_PATH];
    struct __AcpiAcAdapterDevice* adapter;
    ACPI_STATUS                   status;

    _CRT_UNUSED(level);
    _CRT_UNUSED(context);
    _CRT_UNUSED(returnValue);

    status = __PowerGetCanonicalPath(handle, path, sizeof(path));
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: AC adapter path lookup failed: %s", AcpiFormatException(status));
        return AE_OK;
    }

    if (g_acAdapterCount >= ACPI_POWER_MAX_AC_ADAPTERS) {
        WARNING("acpi: AC adapter %s ignored, maximum of %u reached",
                path, ACPI_POWER_MAX_AC_ADAPTERS);
        return AE_OK;
    }

    adapter = &g_acAdapters[g_acAdapterCount++];
    memset(adapter, 0, sizeof(*adapter));
    adapter->Handle = handle;
    adapter->Snapshot.State = AcpiAcUnknown;
    strncpy(adapter->Snapshot.Path, path, sizeof(adapter->Snapshot.Path) - 1);
    adapter->Snapshot.Path[sizeof(adapter->Snapshot.Path) - 1] = '\0';

    __EvaluateAcAdapter(adapter);
    return AE_OK;
}

void
AcpiPowerInitialize(void)
{
    ACPI_STATUS status;

    g_batteryCount = 0;
    g_acAdapterCount = 0;

    status = AcpiGetDevices("PNP0C0A", __BatteryInitCallback, NULL, NULL);
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: walking namespace for PNP0C0A batteries failed: %s",
                AcpiFormatException(status));
    }

    status = AcpiGetDevices("ACPI0003", __AcAdapterInitCallback, NULL, NULL);
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: walking namespace for ACPI0003 AC adapters failed: %s",
                AcpiFormatException(status));
    }
}

int
AcpiPowerHandleNotify(
    _In_ ACPI_HANDLE device,
    _In_ UINT32      notifyType)
{
    for (uint32_t i = 0; i < g_batteryCount; i++) {
        if (g_batteries[i].Handle != device) {
            continue;
        }
        switch (notifyType) {
            case __ACPI_NOTIFY_STATUS_CHANGE:
                __EvaluateBattery(&g_batteries[i], 0);
                break;
            case __ACPI_NOTIFY_INFO_CHANGE:
            case __ACPI_NOTIFY_BUS_CHECK:
            case __ACPI_NOTIFY_DEVICE_CHECK:
                __EvaluateBattery(&g_batteries[i], 1);
                break;
            default:
                TRACE("acpi: battery %s: unhandled notify 0x%x",
                      g_batteries[i].Snapshot.Path, notifyType);
                break;
        }
        return 1;
    }

    for (uint32_t i = 0; i < g_acAdapterCount; i++) {
        if (g_acAdapters[i].Handle != device) {
            continue;
        }
        switch (notifyType) {
            case __ACPI_NOTIFY_STATUS_CHANGE:
            case __ACPI_NOTIFY_BUS_CHECK:
            case __ACPI_NOTIFY_DEVICE_CHECK:
                __EvaluateAcAdapter(&g_acAdapters[i]);
                break;
            default:
                TRACE("acpi: AC adapter %s: unhandled notify 0x%x",
                      g_acAdapters[i].Snapshot.Path, notifyType);
                break;
        }
        return 1;
    }

    return 0;
}
