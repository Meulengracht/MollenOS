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
 * Common hardware interface implemented by both BCM2711 (Pi 4) and BCM2712
 * (Pi 5 / CM5) display backends.
 */

#ifndef __BCM_DISPLAY_HARDWARE_H__
#define __BCM_DISPLAY_HARDWARE_H__

#include <bcm_display/mode.h>
#include <bcm_display/registers.h>

// Display list word slots inside scaler memory. Slot 0 and slot 1 start past
// the bootloader list area (word 32) and alternate so an active list is
// never overwritten while the scaler reads it.
#define BCM_DISPLAY_DLIST_SLOT_0 64U
#define BCM_DISPLAY_DLIST_SLOT_1 128U
#define BCM_DISPLAY_DLIST_WORDS  9U

// Maximum linear stride alignment exposed to display-common (bytes).
#define BCM_DISPLAY_STRIDE_ALIGNMENT 64U

// Maximum single image byte size (32 MiB). A 3840x2160 image has 33177600 bytes.
#define BCM_DISPLAY_MAX_IMAGE_BYTES (32ULL * 1024ULL * 1024ULL)

// Word offset where the display list RAM starts in both HVS5 and HVS6.
#define BCM_DISPLAY_SCALER_DLIST_OFFSET 0x4000U

// Fixed-width word marking the end of a display list on both HVS5 and HVS6.
#define BCM_DISPLAY_CTL0_END 0x80000000U

/** @brief Identifies the SoC family driven by a backend instance. */
enum BcmDisplaySoC {
    BcmDisplaySoCBcm2711 = 1,
    BcmDisplaySoCBcm2712
};

/** @brief Identifies the detected HVS generation and chip stepping. */
enum BcmDisplayScalerStepping {
    BcmDisplaySteppingHvs5 = 1,
    BcmDisplaySteppingHvs6C0,
    BcmDisplaySteppingHvs6D0
};

/**
 * @brief Current state of output 0 in the hardware backend.
 * Off: The scaler channel, the pixel valve and the HDMI PHY are stopped. A
 *      failed EnableOutput stops everything again and ends here.
 * On: The output shows the list of the last EnableOutput or Present.
 * StopFailed: A step of the last stop failed, in DisableOutput or after a
 *             failed EnableOutput. The other steps ran, so parts of the output
 *             may still run. DisableOutput tries every step again, and
 *             EnableOutput may start the output over it.
 */
enum BcmDisplayOutputPower {
    BcmDisplayOutputOff = 0,
    BcmDisplayOutputOn,
    BcmDisplayOutputStopFailed
};

/**
 * @brief Whether ReadHotplug has the HSM clock it needs.
 * NotAsked: The firmware was not asked for the clock yet, or the request
 *           failed. The next ReadHotplug asks.
 * Asked: The firmware set the clock. Nothing in the module lowers it again, so
 *        ReadHotplug only reads the register.
 */
enum BcmDisplayHsmRequest {
    BcmDisplayHsmNotAsked = 0,
    BcmDisplayHsmAsked
};

// Size of each text part of struct BcmDisplayHwState, with the final zero.
// A log line holds at most 255 characters, and the module puts a prefix of
// up to 70 characters in front of each part.
#define BCM_DISPLAY_STATE_TEXT_BYTES 176U

/**
 * @brief Registers DumpState reads to explain why the scaler has not taken a
 * display list. The numbers are raw register words of output 0, which both
 * SoCs have.
 * ScalerChannelControl: Control word of the active scaler channel.
 * ScalerChannelStatus: Status word of the active scaler channel.
 * ScalerListHead: List word last given to the channel.
 * ScalerActiveList: List word the channel reads now (as ReadActiveList).
 * PvControl, PvVControl: Pixel valve control and vertical control.
 * PvIntStatus: Pixel valve interrupt status.
 * HdmiScheduler: HDMI scheduler control (holds the HDMI active bit).
 * HdmiFifo: HDMI FIFO control (holds the recenter done bit).
 *
 * The text parts hold registers that differ between the SoCs. The backend
 * writes each as named fields, for example "PV stat 0x00000000", and leaves
 * out every register its SoC does not have, so the log never shows a value
 * that was not read. The module prints them as they are.
 * Moving: Registers that change while frames run (scaler line and frame
 *         counters, pixel valve status). The module reads them twice to see
 *         if the hardware moves.
 * Feed: Scaler and pixel valve registers that tell which scaler channel
 *       feeds the pixel valve and which pixel valve interrupts are on.
 * Encoder: HDMI encoder, PHY and hot plug state.
 */
struct BcmDisplayHwState {
    uint32_t ScalerChannelControl;
    uint32_t ScalerChannelStatus;
    uint32_t ScalerListHead;
    uint32_t ScalerActiveList;
    uint32_t PvControl;
    uint32_t PvVControl;
    uint32_t PvIntStatus;
    uint32_t HdmiScheduler;
    uint32_t HdmiFifo;
    char     Moving[BCM_DISPLAY_STATE_TEXT_BYTES];
    char     Feed[BCM_DISPLAY_STATE_TEXT_BYTES];
    char     Encoder[BCM_DISPLAY_STATE_TEXT_BYTES];
};

/**
 * @brief Whether a monitor is on the HDMI cable.
 * Unknown: The state could not be read.
 * Absent: The hot plug line is low.
 * Connected: The hot plug line is high.
 */
enum BcmDisplayMonitorState {
    BcmDisplayMonitorUnknown = 0,
    BcmDisplayMonitorAbsent,
    BcmDisplayMonitorConnected
};

/**
 * @brief One reading of the hot plug register.
 * RawValue: The whole register word, for the log.
 */
struct BcmDisplayHotplug {
    enum BcmDisplayMonitorState State;
    uint32_t                    RawValue;
};

/** @brief Register windows passed to either backend at initialization. */
struct BcmDisplayHwConfig {
    struct BcmDisplayRegSpace    Scaler;
    struct BcmDisplayRegSpace    PixelValve;
    struct BcmDisplayHdmiWindows Hdmi;
    struct BcmDisplayPlatformOps Platform;
};

struct BcmDisplayHw;

/** @brief Hardware operations shared by the module and host tests. */
struct BcmDisplayHwOps {
    /**
     * @brief Probes the scaler identity/version register. Must run before any
     * write so an absent or unrecognized block fails safely.
     */
    oserr_t (*ProbeScaler)(
        struct BcmDisplayHw*            hw,
        enum BcmDisplayScalerStepping*  steppingOut);

    /**
     * @brief Turns off any display pipeline left active by the boot firmware.
     * Safe to call when the pixel valve is already stopped.
     */
    oserr_t (*DisableBootPipeline)(
        struct BcmDisplayHw* hw);

    /**
     * @brief Initializes global scaler controls, output mux defaults, panic
     * thresholds, CSC tables (HVS6) and composite output buffer (COB).
     */
    oserr_t (*InitScaler)(
        struct BcmDisplayHw* hw);

    /**
     * @brief Enables output 0 in the given mode showing plane, which must
     * have the size of the mode. The caller has checked the mode against the
     * limits of the chip (BcmDisplayCheckTiming in limits.h). Writes the slot
     * of the plane list to slotOut and turns on the vertical front porch
     * interrupt. On failure it stops the scaler channel, the pixel valve and
     * the HDMI PHY again, so nothing reads the image any more. OutputState is
     * Off afterwards, or StopFailed when that stop failed too.
     * An output that is on must be stopped with DisableOutput first, also for
     * another mode. When that stop failed, the start can still be tried.
     */
    oserr_t (*EnableOutput)(
        struct BcmDisplayHw*               hw,
        const struct BcmDisplayOutputMode* mode,
        const struct BcmDisplayPlane*      plane,
        uint32_t*                          slotOut);

    /**
     * @brief Writes a new unscaled plane list into the alternate slot and
     * points the active scaler channel at it. Output must already be on.
     */
    oserr_t (*Present)(
        struct BcmDisplayHw*          hw,
        const struct BcmDisplayPlane* plane,
        uint32_t*                     slotOut);

    /**
     * @brief Masks the frame interrupt, disables the pixel valve, HDMI video
     * and PHY, and stops the scaler channel. Every step runs, also after one
     * that failed. Each step logs its own failure.
     * @return OS_EOK with OutputState Off, or the error of the first step that
     *         failed with OutputState StopFailed.
     */
    oserr_t (*DisableOutput)(
        struct BcmDisplayHw* hw);

    /**
     * @brief Reads the display list word offset currently scanned out by the
     * active scaler channel.
     */
    oserr_t (*ReadActiveList)(
        struct BcmDisplayHw* hw,
        uint32_t*            listStartOut);

    /**
     * @brief Reads the scaler channel, pixel valve and HDMI registers listed
     * in struct BcmDisplayHwState and writes its text parts. Only reads, and
     * never changes the state of the hardware or the backend.
     */
    oserr_t (*DumpState)(
        struct BcmDisplayHw*      hw,
        struct BcmDisplayHwState* stateOut);

    /**
     * @brief Reads the hot plug register of HDMI0. Writes no register. The HDMI
     * window must be mapped and the clocks of the HDMI0 node must be on
     * (DevicePrepare).
     * The first call asks the firmware for the lowest HSM clock rate. The
     * firmware leaves that clock at 0 Hz when the board started without a
     * monitor, and a register access then stops the CPU, also when the clock is
     * switched on. When the request fails, the register is not read and the next
     * call asks again. After a request that succeeded every call only reads the
     * register (HsmRequest).
     *
     * @return OS_EOK, the error of the clock request, OS_ENOTSUPPORTED when the
     *         platform has no clock request, or OS_EDEVFAULT when the register
     *         lies outside the mapped window. Every failure is logged, and
     *         hotplugOut is unchanged then.
     */
    oserr_t (*ReadHotplug)(
        struct BcmDisplayHw*      hw,
        struct BcmDisplayHotplug* hotplugOut);

    /** @brief Acknowledges any pending pixel valve frame interrupt. */
    void (*AckFrameInterrupt)(
        struct BcmDisplayHw* hw);

    /** @brief Frees backend memory allocated by Create. */
    void (*Destroy)(
        struct BcmDisplayHw* hw);
};

/**
 * @brief One hardware backend.
 * RefreshMillihertz is the refresh rate of the mode EnableOutput was last
 * called with, or 0 before the first call. The stop of the pixel valve waits
 * for frames of that rate.
 * HsmRequest tells whether ReadHotplug has asked for its clock.
 */
struct BcmDisplayHw {
    const struct BcmDisplayHwOps* Ops;
    enum BcmDisplaySoC            SoC;
    enum BcmDisplayScalerStepping Stepping;
    enum BcmDisplayOutputPower    OutputState;
    struct BcmDisplayHwConfig     Config;
    enum BcmDisplayHsmRequest     HsmRequest;
    uint32_t                      ActiveChannel;
    uint32_t                      RefreshMillihertz;
    uint32_t                      ListWords;
    uint32_t                      NextSlotIndex;
    void*                         Private;
};

/** @brief Allocates and initializes a BCM2711 (Pi 4) hardware backend. */
__EXTERN oserr_t
BcmDisplayBcm2711Create(
    _In_  const struct BcmDisplayHwConfig* config,
    _Out_ struct BcmDisplayHw**            hwOut);

/** @brief Allocates and initializes a BCM2712 (Pi 5 / CM5) hardware backend. */
__EXTERN oserr_t
BcmDisplayBcm2712Create(
    _In_  const struct BcmDisplayHwConfig* config,
    _Out_ struct BcmDisplayHw**            hwOut);

/** @brief Formats and writes a single diagnostic line if Log is set. */
__EXTERN void
BcmDisplayLog(
    _In_ const struct BcmDisplayPlatformOps* platform,
    _In_ const char*                         format,
    ...) __attribute__((format(printf, 2, 3)));

/**
 * @brief Adds formatted text to the end of a text part of struct
 * BcmDisplayHwState. text must hold a zero-terminated string and size is the
 * size of the whole buffer. Text that does not fit is cut off, and the
 * buffer always stays zero-terminated.
 */
__EXTERN void
BcmDisplayStateAppend(
    _In_ char*       text,
    _In_ size_t      size,
    _In_ const char* format,
    ...) __attribute__((format(printf, 3, 4)));

/**
 * @brief Logs one line that names the SoC, the block and the step that failed,
 * for example "bcm2711: HDMI0 PHY setup failed (9)", and returns status.
 * The register helpers of registers.h fail only when an offset lies outside
 * its mapped window. Callers pass OS_EDEVFAULT for that case.
 */
__EXTERN oserr_t
BcmDisplayStepFailed(
    _In_ const struct BcmDisplayHw* hw,
    _In_ const char*                block,
    _In_ const char*                step,
    _In_ oserr_t                    status);

#endif //!__BCM_DISPLAY_HARDWARE_H__
