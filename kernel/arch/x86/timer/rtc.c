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
 *
 * X86 CMOS & RTC (Clock) Driver
 * http://wiki.osdev.org/RTC
 */

#define __TRACE

#define __need_minmax
#include <arch/irqstate.h>
#include <debug.h>
#include <os/types/deviceio.h>
#include <hpet.h>
#include <interrupts/interrupts.h>
#include <machine.h>
#include <stdlib.h>

#include "cmos.h"

extern Cmos_t g_cmos;

static oserr_t RTCEnable(void*, bool enable);
static oserr_t __RTCConfigure(void *context, UInteger64_t* frequency);
static void    RTCGetFrequencyRange(void*, UInteger64_t* low, UInteger64_t* high);
static void    RTCGetFrequency(void*, UInteger64_t*);
static void    RTCGetCount(void*, UInteger64_t*);

static SystemTimerOperations_t g_rtcOperations = {
        .Enable = RTCEnable,
        .Configure = __RTCConfigure,
        .Recalibrate = NULL,
        .GetFrequencyRange = RTCGetFrequencyRange,
        .GetFrequency = RTCGetFrequency,
        .Read = RTCGetCount,
};

irqstatus_t
RtcInterrupt(
        _In_ InterruptFunctionTable_t*  NotUsed,
        _In_ void*                      Context)
{
    uint8_t irqstat;
    uint8_t irqstatus;

    _CRT_UNUSED(NotUsed);
    _CRT_UNUSED(Context);

    // use the result of the status register to determine mode
    irqstatus = CmosRead(CMOS_REGISTER_STATUS_C);

    // If it was a sync event, then we clear it again, as we treat this
    // as a one-shot event
    if ((irqstatus & CMOSC_IRQ_UPDATE) &&
        (CmosRead(CMOS_REGISTER_STATUS_B) & CMOSB_IRQ_UPDATE)) {
        SystemTimerHandleSync();
        irqstat = CmosRead(CMOS_REGISTER_STATUS_B);
        irqstat &= ~(CMOSB_IRQ_UPDATE);
        CmosWrite(CMOS_REGISTER_STATUS_B, irqstat);
        (void)CmosRead(CMOS_REGISTER_STATUS_C);
    }

    // Periodic events we use for time-keeping
    if (irqstatus & CMOSC_IRQ_PERIODIC) {
        g_cmos.Ticks++;
    }
    return IRQSTATUS_HANDLED;
}

static oserr_t
__DisableRtc(
        _In_ Cmos_t* cmos)
{
    uint8_t    statusB;
    irqstate_t irqstate;
    oserr_t    oserr;
    TRACE("__DisableRtc()");

    irqstate = ArchIrqStateDisable();
    statusB = CmosRead(CMOS_REGISTER_STATUS_B);
    statusB &= ~(CMOSB_IRQ_PERIODIC | CMOSB_IRQ_ALARM | CMOSB_IRQ_UPDATE | CMOSB_IRQ_SQWAVFRQ);
    CmosWrite(CMOS_REGISTER_STATUS_B, statusB);
    (void)CmosRead(CMOS_REGISTER_STATUS_B);
    ArchIrqStateRestore(irqstate);

    if (HPETIsEmulatingLegacyController()) {
        oserr = HPETComparatorStop(1);
        if (oserr != OS_EOK) {
            ERROR("__DisableRtc: failed to stop HPET comparator 1: %u", oserr);
            return oserr;
        }
    }
    cmos->RtcEnabled = false;
    return OS_EOK;
}

static oserr_t
__EnableRTC(
        _In_ Cmos_t* cmos)
{
    uint8_t    statusB;
    irqstate_t irqstate;
    oserr_t    oserr;
    TRACE("__EnableRTC()");

    irqstate = ArchIrqStateDisable();
    statusB = CmosRead(CMOS_REGISTER_STATUS_B);
    statusB |= CMOSB_IRQ_PERIODIC | CMOSB_IRQ_SQWAVFRQ;

    // make sure the StatusC register is acked before we start it
    (void)CmosRead(CMOS_REGISTER_STATUS_C);
    CmosWrite(CMOS_REGISTER_STATUS_B, statusB);
    (void)CmosRead(CMOS_REGISTER_STATUS_B);
    ArchIrqStateRestore(irqstate);

    if (HPETIsEmulatingLegacyController()) {
        oserr = HPETComparatorStart(1, cmos->Frequency, 1, cmos->InterruptLine);
        if (oserr != OS_EOK) {
            ERROR("__EnableRTC: failed to start HPET comparator 1: %u", oserr);
            return oserr;
        }
    }
    cmos->RtcEnabled = true;
    return OS_EOK;
}

static void
__ConfigureRTC(
        _In_ UInteger64_t* frequency,
        _In_ UInteger64_t* result)
{
    // initialize to highest rate value (lowest frequency)
    uint32_t current = 2;
    uint16_t rate    = 15;
    TRACE("__ConfigureRTC()");

    // Find nearest frequency that matches what we want
    while (rate > 3) {
        uint32_t distanceToCurrent = abs((int)(frequency->s.LowPart) - (int)current);
        uint32_t distanceToNext    = abs((int)(frequency->s.LowPart) - (int)(current << 1));
        if (distanceToCurrent < distanceToNext) {
            break;
        }
        current <<= 1;
        rate--;
    }

    // store resulting frequency
    result->QuadPart = current;

    // write the calculated rate
    CmosWrite(CMOS_REGISTER_STATUS_A, CMOSA_DIVIDER_32KHZ | rate);
}

static oserr_t
__InstallInterrupt(
    _In_ Cmos_t* cmos)
{
    InterruptDescriptor_t deviceInterrupt = { { 0 } };

    // initialize the device interrupt
    deviceInterrupt.Line                  = CMOS_RTC_IRQ;
    deviceInterrupt.Pin                   = INTERRUPT_NONE;
    deviceInterrupt.Vectors[0]            = INTERRUPT_NONE;
    deviceInterrupt.ResourceTable.Handler = RtcInterrupt;
    deviceInterrupt.Context               = cmos;

    cmos->Irq = InterruptRegister(
            &deviceInterrupt,
            INTERRUPT_EXCLUSIVE | INTERRUPT_KERNEL
    );
    if (cmos->Irq == UUID_INVALID) {
        ERROR("RtcInitialize failed to register interrupt for rtc");
        return OS_EUNKNOWN;
    }

    // Store the updated interrupt line for the RTC
    cmos->InterruptLine = deviceInterrupt.Line;
    return OS_EOK;
}

oserr_t
RtcInitialize(
    _In_ Cmos_t* cmos)
{
    oserr_t oserr;
    TRACE("RtcInitialize()");

    // If the HPET is present, ignore the RTC
    if (HPETIsPresent()) {
        g_cmos.RtcAvailable = false;
        return OS_EOK;
    }

    // disable the RTC for starters
    oserr = __DisableRtc(cmos);
    if (oserr != OS_EOK) {
        ERROR("RtcInitialize: failed to disable the RTC: %u", oserr);
        return oserr;
    }

    // install the interrupt
    oserr = __InstallInterrupt(cmos);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Start the reference for calibration. Clock selection keeps it running
    // unless a calibrated counter replaces it.
    RtcSetCalibrationMode(1);

    // Register the timer with the system for use.
    oserr = SystemTimerRegister(
            "x86-rtc",
            &g_rtcOperations,
            SystemTimeAttributes_IRQ,
            &g_cmos
    );
    if (oserr != OS_EOK) {
        WARNING("PitInitialize failed to register the platform timer");
    }
    return OS_EOK;
}

void
RtcSetCalibrationMode(
        _In_ int enable)
{
    oserr_t oserr;

    TRACE("RtcSetCalibrationMode(enable=%i)", enable);
    if (!g_cmos.RtcAvailable) {
        return;
    }

    if (enable) {
        oserr = __RTCConfigure(&g_cmos, &(UInteger64_t) {.QuadPart = 1000});
        if (oserr != OS_EOK) {
            // The RTC has no frequency now, so it can't be started.
            ERROR("RtcSetCalibrationMode: failed to configure the RTC: %u", oserr);
            return;
        }
    }

    oserr = RTCEnable(&g_cmos, enable);
    if (oserr != OS_EOK) {
        ERROR("RtcSetCalibrationMode(enable=%i): failed to change the RTC: %u", enable, oserr);
    }

    // Reset the tick when enabling/disabling the calibration mode
    g_cmos.Ticks = 0;
}

static oserr_t
RTCEnable(
        _In_ void* context,
        _In_ bool  enable)
{
    Cmos_t* cmos = context;

    if (enable) {
        if (cmos->RtcEnabled) {
            return OS_EOK;
        }
        return __EnableRTC(cmos);
    }

    if (!cmos->RtcEnabled) {
        return OS_EOK;
    }
    return __DisableRtc(cmos);
}

static oserr_t
__RTCConfigure(
        _In_ void*         context,
        _In_ UInteger64_t* frequency)
{
    Cmos_t* cmos = context;
    oserr_t oserr;
    TRACE("__RTCConfigure(frequency=0x%u)", frequency->u.LowPart);

    // sanitize the frequency request, we don't want to do any invalid
    // divisions
    if (frequency->u.LowPart > RTC_FREQUENCY_HIGHEST ||
        frequency->u.LowPart < RTC_FREQUENCY_LOWEST) {
        return OS_EINVALPARAMS;
    }

    if (HPETIsEmulatingLegacyController()) {
        TRACE("__RTCConfigure: starting in emulated mode");

        // Counter 0 is the IRQ 0 emulator
        oserr = HPETComparatorStart(1, frequency->u.LowPart, 1, cmos->InterruptLine);
        if (oserr != OS_EOK) {
            ERROR("__RTCConfigure: failed to start HPET comparator 1: %u", oserr);
            return oserr;
        }
    } else {
        __ConfigureRTC(frequency, frequency);
    }
    cmos->Frequency = frequency->u.LowPart;
    return OS_EOK;
}

static void
RTCGetFrequencyRange(
        _In_ void*         context,
        _In_ UInteger64_t* low,
        _In_ UInteger64_t* high)
{
    _CRT_UNUSED(context);
    low->QuadPart  = RTC_FREQUENCY_LOWEST;
    high->QuadPart = RTC_FREQUENCY_HIGHEST;
}

static void
RTCGetFrequency(
        _In_ void*         context,
        _In_ UInteger64_t* frequency)
{
    Cmos_t* cmos = context;
    frequency->QuadPart = cmos->Frequency;
}

static void
RTCGetCount(
        _In_ void*         context,
        _In_ UInteger64_t* tick)
{
    Cmos_t* cmos = context;
    tick->QuadPart = cmos->Ticks;
}
