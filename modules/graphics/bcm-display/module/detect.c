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
 * bcm-display detection: finds out at the start whether a monitor is there and
 * which modes it can show (docs/display-modes-hotplug-design.md, 4.2). Later it
 * looks again after each hot plug interrupt (docs/display-hotplug-design.md).
 * - It reads the hot plug state, then the EDID (edid_read.c), and parses it with
 *   the EDID library. BcmDisplayCheckTiming leaves out the modes the chip cannot
 *   show.
 * - Without a monitor, a readable EDID or a mode that is left, it takes the
 *   fallback list of the EDID library.
 * - The result is kept in BcmDisplayDevice.Detection with a list number of its
 *   own. The clients get its modes from service.c.
 *
 * Every failure is logged and ends in the fallback list. None is returned, so
 * none can keep the display from starting. The hot plug read takes at most one
 * clock request, which deviced ends after 1 s. The head of edid_read.c has the
 * times of the EDID read.
 *
 * A round after the start (BcmDisplayHotplugRound) reads the register and, when an
 * interrupt came or the state changed, the EDID. It compares both with the kept
 * result. Only a change is kept and told to the clients:
 * - Another state: the kept result gets the state. The list stays with its number,
 *   also when the monitor is gone.
 * - Another EDID: a new result with a new list number takes the place of the kept one.
 * - An EDID that cannot be used changes nothing at first. It is read once more after
 *   BCM_DISPLAY_SECOND_READ_NS. Only when that fails too, the fallback list is kept.
 *   The look at the start keeps the fallback list at once, as the display service waits
 *   for it. Its second read is a round after the service has started.
 * No round starts or stops the output.
 *
 * The detection job is the only one that changes Detection while it runs. So it reads
 * Detection without the module lock, and takes the lock for each change.
 */

#include <ddk/utils.h>
#include <os/time.h>
#include <os/usched/job.h>
#include <stdlib.h>
#include <string.h>

#include "device.h"

/**
 * One look at the monitor. It is too large for the stack of a job.
 * Result: What the look found. NULL once it is the kept result of the device.
 * Report: How the EDID was read, for the log.
 * Monitor: What the EDID library made of the EDID or of the fallback modes.
 */
struct __Look {
    struct BcmDisplayDetection* Result;
    struct BcmDisplayEdidReport Report;
    EdidMonitor_t               Monitor;
};

/** Why a look has the list it has. All but the first are reasons for the fallback list. */
enum __ListReason {
    __ListEdidUsed = 0,
    __ListNoMonitor,
    __ListStateUnknown,
    __ListEdidNotRead,
    __ListEdidNotParsed,
    __ListNoModeLeft
};

/**
 * What a round does after it read the register.
 * Nothing: Nothing is new, or a second read is planned and not due yet.
 * NewState: The state differs from the kept one, and there is no monitor to read.
 * FirstRead: The EDID is read. A failure is followed by a second read.
 * SecondRead: The second read after a failure. When it fails too, the fallback list
 *             is taken.
 */
enum __RoundWork {
    __RoundNothing = 0,
    __RoundNewState,
    __RoundFirstRead,
    __RoundSecondRead
};

static const char*
__StateText(
    _In_ enum BcmDisplayMonitorState state)
{
    switch (state) {
        case BcmDisplayMonitorAbsent: return "not connected";
        case BcmDisplayMonitorConnected: return "connected";
        case BcmDisplayMonitorUnknown: break;
    }
    return "not known";
}

static const char*
__ReasonText(
    _In_ enum __ListReason reason)
{
    switch (reason) {
        case __ListEdidUsed: return "the EDID is used";
        case __ListNoMonitor: return "no monitor is connected";
        case __ListStateUnknown: return "the hot plug state is not known";
        case __ListEdidNotRead: return "the monitor has no readable EDID";
        case __ListEdidNotParsed: return "the EDID could not be parsed";
        case __ListNoModeLeft: return "the chip can show no mode of the EDID";
    }
    return "unknown reason";
}

// Whether the monitor gave no EDID that can be used, so it is read a second time. An
// EDID without a mode for the chip was read well.
static bool
__EdidFailed(
    _In_ enum __ListReason reason)
{
    return reason == __ListEdidNotRead || reason == __ListEdidNotParsed;
}

static const char*
__SignalText(
    _In_ enum EdidSignal signal)
{
    return signal == EdidSignalHdmi ? "HDMI" : "DVI";
}

// Reads the hot plug state. It stays unknown when the read fails.
// The call goes to the hardware layer without the module lock, and the clock
// request in it waits for deviced, so other jobs run meanwhile. None of them
// calls the hardware layer while the stage is BcmDisplayDeviceDetecting. The
// comment of BcmDisplayDetect in device.h goes through them. Every later read is
// made by BcmDisplayHotplugRound, which holds the lock.
static void
__ReadHotplug(
    _In_    struct BcmDisplayDevice*    device,
    _InOut_ struct BcmDisplayDetection* detection)
{
    oserr_t status;

    status = device->Hw->Ops->ReadHotplug(device->Hw, &detection->Hotplug);
    if (status != OS_EOK) {
        WARNING("bcm-display: reading the hot plug state of HDMI0 failed (%u), the EDID is not read", status);
        return;
    }
    NOTICE("bcm-display: HDMI0 monitor %s (hot plug register 0x%08x)",
           __StateText(detection->Hotplug.State), detection->Hotplug.RawValue);
}

static void
__LogMonitor(
    _In_ const EdidMonitor_t* monitor)
{
    NOTICE("bcm-display: monitor \"%s\", %s%s, highest clock %u kHz (0: not given), %u modes",
           monitor->Name, __SignalText(monitor->Signal),
           monitor->HdmiVideoPart ? ", takes the vendor packet" : "", monitor->MaxTmdsClockKhz, monitor->ModeCount);
    NOTICE("bcm-display: EDID parts left out: %u blocks, %u timings, %u video codes, %u monitor modes, "
           "%u modes past the limit. Damaged blocks used: %u",
           monitor->SkippedBlocks, monitor->SkippedTimings, monitor->SkippedVideoCodes,
           monitor->SkippedMonitorModes, monitor->DroppedModes, monitor->DamagedBlocks);
}

// Puts the modes the chip can show into the list, in the order of the EDID
// library, and logs what happens to each mode.
static void
__KeepModes(
    _In_    const struct BcmDisplayDevice* device,
    _In_    const EdidMonitor_t*           monitor,
    _InOut_ struct BcmDisplayDetection*    detection)
{
    detection->ModeCount = 0;
    detection->Signal = monitor->Signal == EdidSignalHdmi ? BcmDisplaySignalHdmi : BcmDisplaySignalDvi;
    detection->VendorPacket = monitor->HdmiVideoPart;
    for (uint32_t i = 0; i < monitor->ModeCount; i++) {
        const EdidMode_t*             mode = &monitor->Modes[i];
        struct BcmDisplayOfferedMode* offered = &detection->Modes[detection->ModeCount];
        enum BcmDisplayLimit          limit;
        oserr_t                       status;

        limit = BcmDisplayCheckTiming(device->SoC, &mode->Timing, monitor->MaxTmdsClockKhz);
        NOTICE("bcm-display: mode %u: %ux%u @ %u mHz, %u kHz, %s%s: %s%s", i,
               mode->Timing.HActive, mode->Timing.VActive, mode->Timing.RefreshMillihertz,
               mode->Timing.PixelClockKhz, EdidModeSourceText(mode->Source), mode->Preferred ? ", preferred" : "",
               limit == BcmDisplayLimitNone ? "kept" : "left out, ",
               limit == BcmDisplayLimitNone ? "" : BcmDisplayLimitText(limit));
        if (limit != BcmDisplayLimitNone) {
            continue;
        }

        status = BcmDisplayTimingFromEdid(&mode->Timing, &offered->Timing);
        if (status != OS_EOK) {
            ERROR("bcm-display: converting mode %u failed (%u), it is left out", i, status);
            continue;
        }
        offered->Preferred = mode->Preferred;
        detection->ModeCount++;
    }
}

// Makes room for one look. Without memory it returns NULL, and the caller logs what
// that means.
static struct __Look*
__LookCreate(void)
{
    struct __Look* look;

    look = calloc(1, sizeof(*look));
    if (look == NULL) {
        return NULL;
    }
    look->Result = calloc(1, sizeof(*look->Result));
    if (look->Result == NULL) {
        free(look);
        return NULL;
    }
    return look;
}

// Frees a look, or nothing for NULL. A result that is kept is no part of it any more.
static void
__LookDestroy(
    _In_Opt_ struct __Look* look)
{
    if (look != NULL) {
        free(look->Result);
        free(look);
    }
}

// Logs the EDID that was read and makes the list from it. An EDID that cannot be parsed
// counts as none, as a failed read does.
static enum __ListReason
__UseEdid(
    _In_ const struct BcmDisplayDevice* device,
    _In_ struct __Look*                 look)
{
    struct BcmDisplayDetection* result = look->Result;
    oserr_t                     status;

    BcmDisplayEdidLog(&look->Report, result->Blocks);
    status = EdidParse(result->Blocks, result->BlockCount, &look->Monitor);
    if (status != OS_EOK) {
        WARNING("bcm-display: parsing the EDID failed: %u", status);
        result->BlockCount = 0;
        return __ListEdidNotParsed;
    }
    __LogMonitor(&look->Monitor);

    __KeepModes(device, &look->Monitor, result);
    if (result->ModeCount == 0) {
        return __ListNoModeLeft;
    }
    result->List = BcmDisplayModeListEdid;
    return __ListEdidUsed;
}

static void
__UseFallback(
    _In_ const struct BcmDisplayDevice* device,
    _In_ struct __Look*                 look)
{
    struct BcmDisplayDetection* result = look->Result;
    oserr_t                     status;

    result->List = BcmDisplayModeListFallback;
    status = EdidGetFallback(&look->Monitor);
    if (status != OS_EOK) {
        ERROR("bcm-display: getting the fallback modes failed (%u), the mode list is empty", status);
        result->ModeCount = 0;
        return;
    }
    __KeepModes(device, &look->Monitor, result);
}

// Takes the fallback list when the EDID gave none, and logs which list is kept.
static void
__FinishList(
    _In_ const struct BcmDisplayDevice* device,
    _In_ struct __Look*                 look,
    _In_ enum __ListReason              reason)
{
    if (reason == __ListEdidUsed) {
        NOTICE("bcm-display: keeping the mode list of the EDID, %u of %u modes",
               look->Result->ModeCount, look->Monitor.ModeCount);
        return;
    }
    __UseFallback(device, look);
    NOTICE("bcm-display: keeping the fallback mode list, %u modes: %s",
           look->Result->ModeCount, __ReasonText(reason));
}

// Makes the result of a look the kept one and returns the old one, which the caller
// frees. The list gets the next number, so a client that still has the old number is
// refused. The first result follows the fixed mode, which has a number too. Called
// with the module lock held.
static struct BcmDisplayDetection*
__Exchange(
    _In_ struct BcmDisplayDevice* device,
    _In_ struct __Look*           look)
{
    struct BcmDisplayDetection* old = device->Detection;

    look->Result->ListNumber = (old != NULL ? old->ListNumber : BCM_DISPLAY_FIXED_LIST_NUMBER) + 1U;
    device->Detection = look->Result;
    look->Result = NULL;
    return old;
}

// Has the detection job read the EDID once more. The time counts from the end of the
// failed read, which can take longer than the wait.
static void
__PlanSecondRead(
    _In_ struct BcmDisplayHotplugWatch* watch)
{
    OSTimestamp_t time;
    uint64_t      failedAt = watch->LastRoundAt;
    oserr_t       status;

    status = OSGetTime(OSTimeSource_MONOTONIC, &time);
    if (status == OS_EOK) {
        failedAt = (uint64_t)time.Seconds * NSEC_PER_SEC + (uint64_t)time.Nanoseconds;
    } else {
        WARNING("bcm-display: reading the clock failed (%u), the wait for the second EDID read counts from the "
                "start of the round", status);
    }
    watch->SecondReadAt = failedAt + BCM_DISPLAY_SECOND_READ_NS;
    watch->SecondRead = BcmDisplaySecondReadWaiting;
    NOTICE("bcm-display: no usable EDID, it is read once more in %llu ms",
           (unsigned long long)(BCM_DISPLAY_SECOND_READ_NS / NSEC_PER_MSEC));
}

void
BcmDisplayDetect(
    _In_ struct BcmDisplayDevice* device,
    _In_ const void*              cancellationToken)
{
    struct __Look*              look;
    struct BcmDisplayDetection* result;
    struct BcmDisplayDetection* old;
    enum __ListReason           reason = __ListNoMonitor;
    oserr_t                     status;

    look = __LookCreate();
    if (look == NULL) {
        ERROR("bcm-display: no memory for the monitor detection, no mode list is kept");
        return;
    }
    result = look->Result;

    __ReadHotplug(device, result);
    device->Hotplug.Round = 1U;
    device->Hotplug.Last = result->Hotplug;
    if (result->Hotplug.State == BcmDisplayMonitorConnected) {
        // The read logs its own failures.
        status = BcmDisplayEdidRead(device, cancellationToken, result->Blocks, &result->BlockCount, &look->Report);
        reason = status == OS_EOK ? __UseEdid(device, look) : __ListEdidNotRead;
    } else if (result->Hotplug.State == BcmDisplayMonitorUnknown) {
        reason = __ListStateUnknown;
    }

    if (usched_is_cancelled(cancellationToken)) {
        NOTICE("bcm-display: the module unloads, the result of the monitor detection is dropped");
        __LookDestroy(look);
        return;
    }
    if (__EdidFailed(reason)) {
        __PlanSecondRead(&device->Hotplug);
    }
    __FinishList(device, look, reason);

    usched_mtx_lock(device->ModuleLock);
    old = __Exchange(device, look);
    usched_mtx_unlock(device->ModuleLock);
    free(old);
    __LookDestroy(look);
}

/////////////////////////////////////////////////////////////////////////////
// The rounds after the start.

// Whether a look read the EDID that is kept. Without an EDID the count is 0. Two
// results without one are the same, as both have the fallback list.
static bool
__SameEdid(
    _In_Opt_ const struct BcmDisplayDetection* kept,
    _In_     const struct BcmDisplayDetection* result)
{
    return kept != NULL && kept->BlockCount == result->BlockCount &&
           memcmp(kept->Blocks, result->Blocks, (size_t)result->BlockCount * EDID_BLOCK_BYTES) == 0;
}

// Tells the clients the state of the kept result. Called with the module lock held, so
// a client that asks after the event finds the result the event is about.
static oserr_t
__TellClients(
    _In_ const struct BcmDisplayDevice* device)
{
    return DisplayServiceOutputChanged(device->Display, 0U, BcmDisplayServiceMonitorState(device->Detection));
}

// Gives the kept result another state. The list and its number stay. Nothing happens
// when the state is the kept one.
static void
__KeepState(
    _In_ struct BcmDisplayDevice*        device,
    _In_ const struct BcmDisplayHotplug* hotplug)
{
    struct BcmDisplayDetection* kept = device->Detection;
    oserr_t                     status;

    if (kept->Hotplug.State == hotplug->State) {
        return;
    }
    usched_mtx_lock(device->ModuleLock);
    kept->Hotplug = *hotplug;
    status = __TellClients(device);
    usched_mtx_unlock(device->ModuleLock);
    if (status != OS_EOK) {
        ERROR("bcm-display: telling the clients of the new monitor state failed: %u", status);
    }
    NOTICE("bcm-display: mode list %u stays, the clients are told: monitor %s",
           kept->ListNumber, __StateText(hotplug->State));
}

// Makes the result of a look the kept one and tells the clients.
static void
__KeepResult(
    _In_ struct BcmDisplayDevice* device,
    _In_ struct __Look*           look)
{
    struct BcmDisplayDetection* old;
    oserr_t                     status;

    usched_mtx_lock(device->ModuleLock);
    old = __Exchange(device, look);
    status = __TellClients(device);
    usched_mtx_unlock(device->ModuleLock);
    if (status != OS_EOK) {
        ERROR("bcm-display: telling the clients of the new mode list failed: %u", status);
    }
    NOTICE("bcm-display: mode list %u takes the place of list %u, the clients are told: monitor %s",
           device->Detection->ListNumber, old != NULL ? old->ListNumber : BCM_DISPLAY_FIXED_LIST_NUMBER,
           __StateText(device->Detection->Hotplug.State));
    free(old);
}

/**
 * @brief Reads the EDID of the connected monitor and keeps what changed.
 * @param work __RoundFirstRead or __RoundSecondRead.
 * @return false when the first read gave no usable EDID. Nothing has changed then, and
 *         the EDID must be read once more.
 */
static bool
__RunLook(
    _In_ struct BcmDisplayDevice* device,
    _In_ const void*              cancellationToken,
    _In_ struct __Look*           look,
    _In_ enum __RoundWork         work)
{
    struct BcmDisplayDetection* result = look->Result;
    enum __ListReason           reason;
    oserr_t                     status;

    // The read logs its own failures.
    status = BcmDisplayEdidRead(device, cancellationToken, result->Blocks, &result->BlockCount, &look->Report);
    if (usched_is_cancelled(cancellationToken)) {
        NOTICE("bcm-display: the module unloads, the EDID of this round is dropped");
        return true;
    }

    // The mode list follows from the EDID, so the same EDID needs no new list.
    if (status == OS_EOK && __SameEdid(device->Detection, result)) {
        __KeepState(device, &result->Hotplug);
        return true;
    }

    reason = status == OS_EOK ? __UseEdid(device, look) : __ListEdidNotRead;
    if (__EdidFailed(reason) && work == __RoundFirstRead) {
        return false;
    }

    // Without an EDID now and before, the fallback list is the kept one already.
    if (__EdidFailed(reason) && __SameEdid(device->Detection, result)) {
        __KeepState(device, &result->Hotplug);
        return true;
    }
    __FinishList(device, look, reason);
    __KeepResult(device, look);
    return true;
}

static void
__LookAtMonitor(
    _In_ struct BcmDisplayDevice*        device,
    _In_ const void*                     cancellationToken,
    _In_ const struct BcmDisplayHotplug* hotplug,
    _In_ enum __RoundWork                work)
{
    struct __Look* look;
    bool           done = false;

    // A round that reads has its own second read, whatever the round before planned.
    device->Hotplug.SecondRead = BcmDisplaySecondReadNone;
    look = __LookCreate();
    if (look != NULL) {
        look->Result->Hotplug = *hotplug;
        done = __RunLook(device, cancellationToken, look, work);
        __LookDestroy(look);
    } else {
        ERROR("bcm-display: no memory to read the EDID, the kept mode list stays");
    }
    if (!done && work == __RoundFirstRead) {
        __PlanSecondRead(&device->Hotplug);
    }
}

// Decides what a round does, from the state it read and the interrupts since the last
// round.
static enum __RoundWork
__ChooseWork(
    _In_ const struct BcmDisplayDevice* device,
    _In_ enum BcmDisplayMonitorState    state,
    _In_ uint32_t                       deliveries,
    _In_ uint64_t                       now)
{
    const struct BcmDisplayHotplugWatch* watch = &device->Hotplug;
    const struct BcmDisplayDetection*    kept = device->Detection;

    // Without a kept result there is no state to change. The clients have the fixed
    // mode and the state "not known" until a monitor is read.
    if (state != BcmDisplayMonitorConnected) {
        return kept != NULL && kept->Hotplug.State != state ? __RoundNewState : __RoundNothing;
    }
    if (deliveries != 0) {
        return __RoundFirstRead;
    }

    // A wake without an interrupt can come before the second read is due.
    if (watch->SecondRead == BcmDisplaySecondReadWaiting) {
        return now >= watch->SecondReadAt ? __RoundSecondRead : __RoundNothing;
    }
    return kept == NULL || kept->Hotplug.State != state ? __RoundFirstRead : __RoundNothing;
}

// Says why a round without an interrupt has a line. A change that no interrupt told of
// is what a lost interrupt looks like.
static const char*
__CauseText(
    _In_ enum __RoundWork            work,
    _In_ enum BcmDisplayMonitorState state,
    _In_ enum BcmDisplayMonitorState last,
    _In_ uint32_t                    deliveries)
{
    if (deliveries != 0) {
        return "";
    }
    if (work == __RoundSecondRead) {
        return ", the EDID is read once more";
    }
    if (state == last) {
        return ", the clients do not have this state yet";
    }
    if (last == BcmDisplayMonitorUnknown) {
        return ", the last round could not read it";
    }
    return ", the state changed without an interrupt";
}

void
BcmDisplayHotplugRound(
    _In_ struct BcmDisplayDevice* device,
    _In_ const void*              cancellationToken,
    _In_ uint64_t                 now)
{
    struct BcmDisplayHotplugWatch* watch = &device->Hotplug;
    struct BcmDisplayHotplug       last = watch->Last;
    struct BcmDisplayHotplug       hotplug = { .State = BcmDisplayMonitorUnknown };
    unsigned long long             elapsedMs = (now - watch->LastRoundAt) / NSEC_PER_MSEC;
    enum __RoundWork               work;
    uint32_t                       connected;
    uint32_t                       removed;
    oserr_t                        status;

    watch->Round++;
    watch->LastRoundAt = now;
    connected = BcmDisplayHotplugDeliveries(device, BcmDisplayHotplugLineConnected);
    removed = BcmDisplayHotplugDeliveries(device, BcmDisplayHotplugLineRemoved);

    // The worker and the display requests use the hardware layer under this lock.
    usched_mtx_lock(device->ModuleLock);
    status = device->Hw->Ops->ReadHotplug(device->Hw, &hotplug);
    usched_mtx_unlock(device->ModuleLock);
    watch->Last = hotplug;

    work = __ChooseWork(device, hotplug.State, connected + removed, now);
    if (work == __RoundNothing && connected == 0 && removed == 0 && hotplug.State == last.State) {
        return;
    }
    if (status != OS_EOK) {
        WARNING("bcm-display: hot plug round %u: %u hpd-connected and %u hpd-removed interrupts, reading the state "
                "failed (%u), the monitor was %s, %llu ms after the last round",
                watch->Round, connected, removed, status, __StateText(last.State), elapsedMs);
    } else {
        NOTICE("bcm-display: hot plug round %u: %u hpd-connected and %u hpd-removed interrupts, monitor %s, was %s "
               "(hot plug register 0x%08x), %llu ms after the last round%s",
               watch->Round, connected, removed, __StateText(hotplug.State), __StateText(last.State),
               hotplug.RawValue, elapsedMs, __CauseText(work, hotplug.State, last.State, connected + removed));
    }

    // Without a monitor there is nothing to read a second time.
    if (hotplug.State != BcmDisplayMonitorConnected) {
        watch->SecondRead = BcmDisplaySecondReadNone;
    }
    switch (work) {
        case __RoundNothing:
            break;
        case __RoundNewState:
            __KeepState(device, &hotplug);
            break;
        case __RoundFirstRead:
        case __RoundSecondRead:
            __LookAtMonitor(device, cancellationToken, &hotplug, work);
            break;
    }
}

bool
BcmDisplayHotplugNeedsPoll(
    _In_ const struct BcmDisplayDevice* device)
{
    switch (device->Hotplug.Lines) {
        case BcmDisplayHotplugLinesMissing: return true;
        case BcmDisplayHotplugLinesTaken: return false;
    }
    return true;
}

void
BcmDisplayDetectionFree(
    _In_ struct BcmDisplayDevice* device)
{
    free(device->Detection);
    device->Detection = NULL;
}
