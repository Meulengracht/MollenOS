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
 * Battery and AC adapter registry for powerd.
 * Each slot stores fixed-size copies of its strings so updates never allocate
 * heap memory, and readers copy out under the lock into caller-owned buffers.
 */

#include <os/syslog.h>
#include <os/usched/mutex.h>
#include <string.h>

#include "supply.h"

/**
 * One stored battery entry in powerd's fixed table.
 */
struct __BatterySlot {
    enum PowerSupplySlotState State;
    struct sys_battery_info   Info;
    PowerBatteryStorage_t     Strings;
};

/**
 * One stored AC adapter entry in powerd's fixed table.
 */
struct __AcAdapterSlot {
    enum PowerSupplySlotState  State;
    struct sys_ac_adapter_info Info;
    PowerAcAdapterStorage_t    Strings;
};

static struct usched_mtx     g_supplyLock;
static struct __BatterySlot  g_batteries[POWERD_MAX_BATTERIES];
static struct __AcAdapterSlot g_acAdapters[POWERD_MAX_AC_ADAPTERS];
static uint32_t              g_nextBatteryId = 1U;
static uint32_t              g_nextAcAdapterId = 1U;

// Copies a NUL-terminated string into dst, truncating if needed.
// A NULL source produces an empty string.
static void
__CopyOptionalText(
    _Out_ char*       dst,
    _In_  size_t      dstSize,
    _In_  const char* src)
{
    size_t length;

    if (src == NULL) {
        dst[0] = '\0';
        return;
    }

    length = strnlen(src, dstSize - 1);
    memcpy(dst, src, length);
    dst[length] = '\0';
}

// Rebinds the string pointers of a battery_info struct to its backing storage.
static void
__BindBatteryStrings(
    _InOut_ struct sys_battery_info* info,
    _In_    PowerBatteryStorage_t*   storage)
{
    info->name = storage->Name;
    info->model = storage->Model;
    info->serial = storage->Serial;
    info->battery_type = storage->BatteryType;
    info->oem_info = storage->OemInfo;
}

// Copies a stored battery entry out into caller-owned memory.
static void
__ExportBattery(
    _In_  const struct __BatterySlot* slot,
    _Out_ struct sys_battery_info*    infoOut,
    _Out_ PowerBatteryStorage_t*      storage)
{
    *storage = slot->Strings;
    *infoOut = slot->Info;
    __BindBatteryStrings(infoOut, storage);
}

// Copies a stored AC adapter entry out into caller-owned memory.
static void
__ExportAcAdapter(
    _In_  const struct __AcAdapterSlot* slot,
    _Out_ struct sys_ac_adapter_info*   infoOut,
    _Out_ PowerAcAdapterStorage_t*      storage)
{
    *storage = slot->Strings;
    *infoOut = slot->Info;
    infoOut->name = storage->Name;
}

static int
__IsValidBatteryInfo(
    _In_ const struct sys_battery_info* info)
{
    size_t nameLength;

    if (info->name == NULL) {
        return 0;
    }
    nameLength = strnlen(info->name, POWERD_MAX_SUPPLY_NAME);
    if (nameLength == 0 || nameLength >= POWERD_MAX_SUPPLY_NAME) {
        return 0;
    }

    if (info->presence != SYS_BATTERY_PRESENCE_ABSENT &&
        info->presence != SYS_BATTERY_PRESENCE_PRESENT) {
        return 0;
    }
    if (info->unit != SYS_BATTERY_UNIT_MWH &&
        info->unit != SYS_BATTERY_UNIT_MAH) {
        return 0;
    }
    if (info->technology != SYS_BATTERY_TECHNOLOGY_PRIMARY &&
        info->technology != SYS_BATTERY_TECHNOLOGY_SECONDARY) {
        return 0;
    }
    return 1;
}

static int
__IsValidAcAdapterInfo(
    _In_ const struct sys_ac_adapter_info* info)
{
    size_t nameLength;

    if (info->name == NULL) {
        return 0;
    }
    nameLength = strnlen(info->name, POWERD_MAX_SUPPLY_NAME);
    if (nameLength == 0 || nameLength >= POWERD_MAX_SUPPLY_NAME) {
        return 0;
    }

    if (info->state != SYS_AC_ADAPTER_STATE_OFFLINE &&
        info->state != SYS_AC_ADAPTER_STATE_ONLINE &&
        info->state != SYS_AC_ADAPTER_STATE_UNKNOWN) {
        return 0;
    }
    return 1;
}

static const char*
__AcStateName(
    _In_ enum sys_ac_adapter_state state)
{
    switch (state) {
        case SYS_AC_ADAPTER_STATE_OFFLINE: return "offline";
        case SYS_AC_ADAPTER_STATE_ONLINE:  return "online";
        default:                           return "unknown";
    }
}

void
PowerSupplyInitialize(void)
{
    usched_mtx_init(&g_supplyLock, USCHED_MUTEX_PLAIN);
    memset(g_batteries, 0, sizeof(g_batteries));
    memset(g_acAdapters, 0, sizeof(g_acAdapters));
    g_nextBatteryId = 1U;
    g_nextAcAdapterId = 1U;
}

oserr_t
PowerSupplyReportBattery(
    _In_  const struct sys_battery_info* info,
    _Out_ uint32_t*                      idOut,
    _Out_ struct sys_battery_info*       storedOut,
    _Out_ PowerBatteryStorage_t*         storage)
{
    struct __BatterySlot* target = NULL;
    struct __BatterySlot* freeSlot = NULL;
    uint32_t              assignedId;

    if (info == NULL || idOut == NULL || storedOut == NULL || storage == NULL) {
        return OS_EINVALPARAMS;
    }
    *idOut = 0;

    if (!__IsValidBatteryInfo(info)) {
        WARNING("powerd: rejected invalid battery report");
        return OS_EINVALPARAMS;
    }

    usched_mtx_lock(&g_supplyLock);

    // Reuse an existing slot with the same source name so its ID stays stable.
    for (uint32_t i = 0; i < POWERD_MAX_BATTERIES; i++) {
        if (g_batteries[i].State == PowerSupplySlotActive) {
            if (!strcmp(g_batteries[i].Strings.Name, info->name)) {
                target = &g_batteries[i];
                break;
            }
        } else if (freeSlot == NULL) {
            freeSlot = &g_batteries[i];
        }
    }

    if (target == NULL) {
        if (freeSlot == NULL) {
            usched_mtx_unlock(&g_supplyLock);
            WARNING("powerd: battery table is full, rejected %s", info->name);
            return OS_EBUFFER;
        }
        target = freeSlot;
        target->State = PowerSupplySlotActive;
        assignedId = g_nextBatteryId++;
    } else {
        assignedId = target->Info.id;
    }

    target->Info = *info;
    target->Info.id = assignedId;
    __CopyOptionalText(target->Strings.Name, sizeof(target->Strings.Name), info->name);
    __CopyOptionalText(target->Strings.Model, sizeof(target->Strings.Model), info->model);
    __CopyOptionalText(target->Strings.Serial, sizeof(target->Strings.Serial), info->serial);
    __CopyOptionalText(target->Strings.BatteryType, sizeof(target->Strings.BatteryType), info->battery_type);
    __CopyOptionalText(target->Strings.OemInfo, sizeof(target->Strings.OemInfo), info->oem_info);
    __BindBatteryStrings(&target->Info, &target->Strings);

    *idOut = assignedId;
    __ExportBattery(target, storedOut, storage);

    usched_mtx_unlock(&g_supplyLock);

    if (storedOut->presence == SYS_BATTERY_PRESENCE_ABSENT) {
        DEBUG("powerd: battery %s (id %u): absent", storage->Name, assignedId);
    } else if (storedOut->percentage == POWERD_VALUE_UNKNOWN) {
        DEBUG("powerd: battery %s (id %u): present state=0x%x pct=unknown",
              storage->Name, assignedId, storedOut->state);
    } else {
        DEBUG("powerd: battery %s (id %u): present state=0x%x %u%%",
              storage->Name, assignedId, storedOut->state, storedOut->percentage);
    }
    return OS_EOK;
}

oserr_t
PowerSupplyReportAcAdapter(
    _In_  const struct sys_ac_adapter_info* info,
    _Out_ uint32_t*                         idOut,
    _Out_ struct sys_ac_adapter_info*       storedOut,
    _Out_ PowerAcAdapterStorage_t*          storage)
{
    struct __AcAdapterSlot* target = NULL;
    struct __AcAdapterSlot* freeSlot = NULL;
    uint32_t                assignedId;

    if (info == NULL || idOut == NULL || storedOut == NULL || storage == NULL) {
        return OS_EINVALPARAMS;
    }
    *idOut = 0;

    if (!__IsValidAcAdapterInfo(info)) {
        WARNING("powerd: rejected invalid AC adapter report");
        return OS_EINVALPARAMS;
    }

    usched_mtx_lock(&g_supplyLock);

    for (uint32_t i = 0; i < POWERD_MAX_AC_ADAPTERS; i++) {
        if (g_acAdapters[i].State == PowerSupplySlotActive) {
            if (!strcmp(g_acAdapters[i].Strings.Name, info->name)) {
                target = &g_acAdapters[i];
                break;
            }
        } else if (freeSlot == NULL) {
            freeSlot = &g_acAdapters[i];
        }
    }

    if (target == NULL) {
        if (freeSlot == NULL) {
            usched_mtx_unlock(&g_supplyLock);
            WARNING("powerd: AC adapter table is full, rejected %s", info->name);
            return OS_EBUFFER;
        }
        target = freeSlot;
        target->State = PowerSupplySlotActive;
        assignedId = g_nextAcAdapterId++;
    } else {
        assignedId = target->Info.id;
    }

    target->Info = *info;
    target->Info.id = assignedId;
    __CopyOptionalText(target->Strings.Name, sizeof(target->Strings.Name), info->name);
    target->Info.name = target->Strings.Name;

    *idOut = assignedId;
    __ExportAcAdapter(target, storedOut, storage);

    usched_mtx_unlock(&g_supplyLock);

    DEBUG("powerd: AC adapter %s (id %u): %s",
          storage->Name, assignedId, __AcStateName(storedOut->state));
    return OS_EOK;
}

oserr_t
PowerSupplyGetBattery(
    _In_  uint32_t                 after,
    _Out_ struct sys_battery_info* infoOut,
    _Out_ PowerBatteryStorage_t*   storage)
{
    const struct __BatterySlot* best = NULL;

    if (infoOut == NULL || storage == NULL) {
        return OS_EINVALPARAMS;
    }

    usched_mtx_lock(&g_supplyLock);
    for (uint32_t i = 0; i < POWERD_MAX_BATTERIES; i++) {
        if (g_batteries[i].State != PowerSupplySlotActive || g_batteries[i].Info.id <= after) {
            continue;
        }
        if (best == NULL || g_batteries[i].Info.id < best->Info.id) {
            best = &g_batteries[i];
        }
    }
    if (best != NULL) {
        __ExportBattery(best, infoOut, storage);
    }
    usched_mtx_unlock(&g_supplyLock);

    return best != NULL ? OS_EOK : OS_ENOENT;
}

oserr_t
PowerSupplyGetAcAdapter(
    _In_  uint32_t                    after,
    _Out_ struct sys_ac_adapter_info* infoOut,
    _Out_ PowerAcAdapterStorage_t*    storage)
{
    const struct __AcAdapterSlot* best = NULL;

    if (infoOut == NULL || storage == NULL) {
        return OS_EINVALPARAMS;
    }

    usched_mtx_lock(&g_supplyLock);
    for (uint32_t i = 0; i < POWERD_MAX_AC_ADAPTERS; i++) {
        if (g_acAdapters[i].State != PowerSupplySlotActive || g_acAdapters[i].Info.id <= after) {
            continue;
        }
        if (best == NULL || g_acAdapters[i].Info.id < best->Info.id) {
            best = &g_acAdapters[i];
        }
    }
    if (best != NULL) {
        __ExportAcAdapter(best, infoOut, storage);
    }
    usched_mtx_unlock(&g_supplyLock);

    return best != NULL ? OS_EOK : OS_ENOENT;
}
