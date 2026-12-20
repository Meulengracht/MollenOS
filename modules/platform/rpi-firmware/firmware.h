/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * State of one firmware mailbox device, its setup and its release
 * (firmware.c), and the GPIO, clock and display services on top of it
 * (gpio.c, clock.c and display.c).
 */

#ifndef __RPI_FIRMWARE_FIRMWARE_H__
#define __RPI_FIRMWARE_FIRMWARE_H__

#include <ddk/dma.h>
#include <ddk/io.h>
#include <os/osdefs.h>
#include <os/usched/mutex.h>

#include "log.h"
#include "mailbox.h"

// The GPIO expander has 8 lines. Device tree line n is firmware GPIO 128 + n.
#define RPI_GPIO_LINE_COUNT    8U
#define RPI_GPIO_FIRMWARE_BASE 128U

// Firmware clock ids the driver accepts, RPI_FIRMWARE_EMMC_CLK_ID (1) to
// RPI_FIRMWARE_DISP_CLK_ID (16) in Linux's raspberrypi-firmware.h. 12 is EMMC2.
#define RPI_CLOCK_FIRST_ID     1U
#define RPI_CLOCK_LAST_ID      16U

// Size of the message page. One page holds RPI_MAILBOX_MAX_SLOTS slots.
#define RPI_FIRMWARE_PAGE_SIZE 4096U

/**
 * @brief How far RpiFirmwareSetup came for a device. The stages are ordered,
 * and each one includes the stages before it. RpiFirmwareRelease steps back
 * down through them, so it can be called again after a step failed.
 */
enum RpiFirmwareStage {
    // Nothing is set up, or everything was released.
    RpiFirmwareStageNone,
    // DevicePrepare succeeded and DeviceStop has not.
    RpiFirmwareStagePrepared,
    // The register window is acquired and mapped.
    RpiFirmwareStageRegisters,
    // The message page is allocated and RpiMailboxInitialize succeeded, so
    // Mailbox is valid.
    RpiFirmwareStageMailbox,
    // DeviceStart succeeded.
    RpiFirmwareStageStarted
};

/**
 * @brief One mailbox device and what setup has done for it.
 *
 * Stage says which setup steps succeeded, so RpiFirmwareRelease undoes each
 * exactly once, and can be called again after a failure. Dma and Buffer are
 * tracked by their own pointers, because a failed DMAOpen may still leave a
 * context to close. Mailbox, LogLimit, Notes and every property call are used
 * under CallLock only. ReleaseLimit is used by RpiFirmwareRelease only.
 */
typedef struct RpiFirmware {
    uuid_t                DeviceId;
    enum RpiFirmwareStage Stage;
    DeviceIo_t            Registers;
    // DMA context. May be a cleanup-only context after a failed DMAOpen.
    struct DMAContext*    Dma;
    // The message page, shared with the firmware for its whole life.
    struct DMABuffer*     Buffer;
    // Valid from RpiFirmwareStageMailbox on.
    RpiMailbox_t          Mailbox;
    // Serializes property calls: one message at a time. A display stop holds
    // it for up to RPI_MAILBOX_DISPLAY_STOP_DEADLINE_US (3 seconds).
    struct usched_mtx     CallLock;
    // Repeat check for the failure lines of GPIO, clock and setup calls.
    RpiLogLimit_t         LogLimit;
    // Notes already written once, such as a short answer length.
    RpiLogNotes_t         Notes;
    // Repeat check for the failure lines of RpiFirmwareRelease, which the
    // cleanup job retries once a second.
    RpiLogLimit_t         ReleaseLimit;
} RpiFirmware_t;

/**
 * @brief Initialize the state of a device before setup. Nothing is set up.
 * @param firmware State to initialize.
 * @param deviceId Device deviced registered with the driver.
 */
__EXTERN void
RpiFirmwareInitialize(
    _In_ RpiFirmware_t* firmware,
    _In_ uuid_t         deviceId);

/**
 * @brief Set up the device and log the board information.
 *
 * Order: DevicePrepare, the register window (memory, at least
 * RPI_MAILBOX_WINDOW_SIZE bytes), DMA context, message page, mailbox
 * transport, DeviceStart, then the firmware revision, board model, board
 * revision and ARM memory. The page is allocated before DeviceStart, which
 * lets the firmware reach memory.
 *
 * @param firmware State from RpiFirmwareInitialize.
 * @return OS_EOK, or the error of the step that failed. What succeeded stays
 *         set up, and RpiFirmwareRelease undoes it.
 */
__EXTERN oserr_t
RpiFirmwareSetup(
    _In_ RpiFirmware_t* firmware);

/**
 * @brief Undo setup: free the message page, close the DMA context, release
 * the register window, then DeviceStop. Each step runs once. After a failure
 * the steps that succeeded are not repeated, so the call can be retried.
 *
 * The page is kept while a message slot waits for a late answer, because the
 * firmware may still write into it. The read mailbox is drained first, and
 * OS_EBUSY is returned while a slot still waits.
 *
 * The caller must make sure no GPIO, clock or display request uses the device.
 *
 * @param firmware Device state.
 * @return OS_EOK when everything is released, or the error of the first step
 *         that failed.
 */
__EXTERN oserr_t
RpiFirmwareRelease(
    _In_ RpiFirmware_t* firmware);

/**
 * GPIO, clock and display services. Each takes CallLock for the whole
 * request, writes one rate-limited error line when it fails, and never calls
 * deviced.
 *
 * Errors common to all of them:
 *   OS_EINVALPARAMS: a line, clock, level or direction out of range. Nothing
 *   is sent to the firmware.
 *   Any error of RpiPropertyCall: OS_ETIMEOUT, OS_EPROTOCOL, OS_EBUSY or
 *   OS_EDEVFAULT, see property.h and mailbox.h. A firmware call never gives
 *   OS_ENOTSUPPORTED.
 */

/**
 * @brief Make a line an input or an output, as Linux's expander driver does:
 * read the line's configuration to keep its polarity, then write the
 * direction, termination off and, for an output, the level.
 * @param firmware Device state.
 * @param line Line 0 to RPI_GPIO_LINE_COUNT - 1.
 * @param output true for an output.
 * @param value Level of an output, 0 or 1. Ignored for an input.
 * @return OS_EOK, the common errors, or OS_EDEVFAULT when the gpio field of an
 *         answer is not 0. That field alone decides, as in Linux, and the
 *         answer length does not.
 */
__EXTERN oserr_t
RpiGpioSetDirection(
    _In_ RpiFirmware_t* firmware,
    _In_ uint32_t       line,
    _In_ bool           output,
    _In_ uint32_t       value);

/**
 * @brief Drive a line low (0) or high (1).
 * @return OS_EOK, the common errors, or OS_EDEVFAULT for a nonzero gpio field.
 */
__EXTERN oserr_t
RpiGpioSetValue(
    _In_ RpiFirmware_t* firmware,
    _In_ uint32_t       line,
    _In_ uint32_t       value);

/**
 * @brief Read the level of a line.
 * @param valueOut Receives 0 or 1 on OS_EOK.
 * @return OS_EOK, the common errors, or OS_EDEVFAULT for a nonzero gpio field.
 */
__EXTERN oserr_t
RpiGpioGetValue(
    _In_  RpiFirmware_t* firmware,
    _In_  uint32_t       line,
    _Out_ uint32_t*      valueOut);

/**
 * @brief Read whether a firmware clock runs.
 * @param clock Firmware clock id, RPI_CLOCK_FIRST_ID to RPI_CLOCK_LAST_ID.
 * @param enabledOut Receives the state on OS_EOK.
 * @return OS_EOK, the common errors, OS_ENOENT when the firmware has no such
 *         clock, or OS_EPROTOCOL when the answer names another clock.
 */
__EXTERN oserr_t
RpiClockGetEnabled(
    _In_  RpiFirmware_t* firmware,
    _In_  uint32_t       clock,
    _Out_ bool*          enabledOut);

/**
 * @brief Start or stop a firmware clock. Returns once the firmware answered.
 * An answer that shows the old state is noted once and is not an error. Linux
 * reads no state back here, and its clock driver says the firmware does not
 * really stop a clock that is switched off.
 * @return OS_EOK, the common errors, OS_ENOENT when the firmware has no such
 *         clock, or OS_EPROTOCOL when the answer names another clock.
 */
__EXTERN oserr_t
RpiClockSetEnabled(
    _In_ RpiFirmware_t* firmware,
    _In_ uint32_t       clock,
    _In_ bool           enabled);

/**
 * @brief Read the rate of a firmware clock in Hz. A rate of 0 can mean a
 * stopped clock or a clock the firmware does not have. The two cannot be told
 * apart from this tag, and the clock contract allows 0, so it is passed on
 * with OS_EOK.
 * @param rateOut Receives the rate on OS_EOK.
 * @return OS_EOK, the common errors, or OS_EPROTOCOL when the answer names
 *         another clock.
 */
__EXTERN oserr_t
RpiClockGetRate(
    _In_  RpiFirmware_t* firmware,
    _In_  uint32_t       clock,
    _Out_ uint64_t*      rateOut);

/**
 * @brief Make a firmware clock run at minimum Hz or faster. The rate is read
 * first. A clock that already runs at minimum or faster is left as it is, and
 * nothing is written. A slower clock is set to minimum, and the rate in the
 * firmware's answer must then be minimum or more. The call never makes a
 * clock slower, and the driver keeps no record of it: a raised clock stays
 * fast until the next boot or until the firmware changes it.
 * At most two firmware calls are made, the rate read and the rate set.
 * @param clock Firmware clock id, RPI_CLOCK_FIRST_ID to RPI_CLOCK_LAST_ID.
 * @param minimum Lowest acceptable rate in Hz, 1 to UINT32_MAX. The firmware
 *                takes a rate as one 32-bit word.
 * @param rateOut Receives the rate the clock has afterwards on OS_EOK.
 * @return OS_EOK, the common errors (OS_EINVALPARAMS also for a minimum of 0
 *         or above UINT32_MAX), OS_EPROTOCOL when an answer names another
 *         clock, or OS_EDEVFAULT when the answered rate after a set is below
 *         minimum. A clock the firmware does not have gives OS_EDEVFAULT
 *         too, since the rate tags answer 0 for it and cannot say more.
 */
__EXTERN oserr_t
RpiClockSetMinRate(
    _In_  RpiFirmware_t* firmware,
    _In_  uint32_t       clock,
    _In_  uint64_t       minimum,
    _Out_ uint64_t*      rateOut);

/**
 * @brief Tell the firmware to stop driving the display: one call with tag
 * RPI_TAG_NOTIFY_DISPLAY_DONE and no value words, with its own deadline of 3
 * seconds (RPI_MAILBOX_DISPLAY_STOP_DEADLINE_US, see mailbox.h for why).
 * CallLock is held for the whole wait, so every other request to the device
 * waits behind it. An answered stop writes one NOTICE line with the time the
 * firmware took. The driver keeps no record of it, so the request is safe to
 * repeat. What the firmware does on the tag is not documented.
 * @return OS_EOK when the firmware answered the tag, or the common errors. A
 *         firmware that refuses the tag gives OS_EDEVFAULT (it could not
 *         parse the request) or OS_EPROTOCOL (bit 31 of the tag code clear),
 *         and its log line says "refused".
 */
__EXTERN oserr_t
RpiFirmwareStopDisplay(
    _In_ RpiFirmware_t* firmware);

#endif //!__RPI_FIRMWARE_FIRMWARE_H__
