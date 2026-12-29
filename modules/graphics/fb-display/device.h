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
 * Framebuffer display
 * - The display contract on the framebuffer that the firmware set up before the
 *   system started. There is no display hardware to drive: one mode, one picture
 *   that is always on, and no interrupt.
 * - The images of the clients are ordinary memory. The module copies an image to the
 *   framebuffer when a list shows it, and the rows of the console image that the
 *   console session names (update_rows in protocols/contracts/display.gr).
 * - framebuffer.c checks the mode and writes pixels, storage.c makes the images,
 *   service.c is the backend of display-common, session_handle.c connects the session
 *   handles, and main.c has the entry points and the worker.
 * - Every function runs with the module lock held, unless it says otherwise.
 */

#ifndef __FB_DISPLAY_DEVICE_H__
#define __FB_DISPLAY_DEVICE_H__

#include <ddk/display/protocol.h>
#include <ddk/display/service.h>
#include <os/types/handle.h>
#include <os/types/video.h>
#include <os/usched/mutex.h>
#include <ddk/session-handle/service.h>

// The rate of the one mode. No firmware tells the real rate, and nothing reports a
// vertical blank, so the worker shows lists at this rate by the clock.
#define FB_DISPLAY_REFRESH_HZ 60U

// The largest image, in bytes. A mode that needs more is refused.
#define FB_DISPLAY_MAX_IMAGE_BYTES (64ULL * 1024ULL * 1024ULL)

// The most memory that the rows of a framebuffer may take, with the bytes past their
// pixels: twice the largest image. Firmware makes its rows longer than the pixels to a
// round number, at most to the next power of two, which is less than twice as long. So a
// framebuffer that the module can show stays below this limit, and every position in it
// fits into 32 bits.
#define FB_DISPLAY_MAX_FRAMEBUFFER_BYTES (2ULL * FB_DISPLAY_MAX_IMAGE_BYTES)

// An image needs no alignment beyond that of its pixels, as only the CPU reads it.
#define FB_DISPLAY_STRIDE_ALIGNMENT DISPLAY_BYTES_PER_PIXEL

// The number of the one list of modes. It never changes, as the firmware's mode does
// not.
#define FB_DISPLAY_MODE_LIST 1U

/**
 * How a pixel of the framebuffer holds its colors.
 * FbDisplayPixelsXrgb: Red in bits 16 to 23, green in 8 to 15 and blue in 0 to 7, as in
 *                      the images.
 * FbDisplayPixelsXbgr: Red and blue have changed places.
 */
enum FbDisplayPixels {
    FbDisplayPixelsXrgb,
    FbDisplayPixelsXbgr
};

/**
 * The framebuffer of the firmware. Address is its mapping, which stays until the
 * process ends, as there is no call to remove it. Stride is the length of a row in
 * bytes, and can be larger than the pixels of a row. Bytes past the pixels are never
 * written.
 */
struct FbDisplayFramebuffer {
    uint8_t*             Address;
    uint32_t             Width;
    uint32_t             Height;
    size_t               Stride;
    enum FbDisplayPixels Pixels;
};

/**
 * What of an image is still there. DestroyImage goes on after the step that failed.
 */
enum FbDisplayImageState {
    FbDisplayImageLive,
    FbDisplayImageTokenRevoked
};

/** One image. Memory is mapped as a whole, and the token of the client is for all of it. */
struct FbDisplayImage {
    enum FbDisplayImageState State;
    OSHandle_t               Memory;
    uint64_t                 Size;
    GrantToken_t             Token;
};

/**
 * What the screen shows. Pixels is the first pixel of an image, or NULL for a black
 * screen, and Stride the length of its rows in bytes.
 */
struct FbDisplayPicture {
    const uint8_t* Pixels;
    uint32_t       Stride;
};

/**
 * The list that display-common gave.
 * None: There is none.
 * Given: The worker has not seen it.
 * Timed: The worker shows it at ShowAt.
 */
enum FbDisplayListState {
    FbDisplayListNone,
    FbDisplayListGiven,
    FbDisplayListTimed
};

/**
 * The one output.
 * ListState, Next, Sequence, ShowAt: The list that is not on the screen yet.
 * Shown: What is on the screen. Its image lives until a later list is reported.
 * ChangedFirst, ChangedCount: Rows of Shown that the console session named and the
 *                             worker has not copied, as one range that covers all of
 *                             them. ChangedCount is zero for none.
 */
struct FbDisplayOutput {
    enum FbDisplayListState ListState;
    struct FbDisplayPicture Next;
    uint64_t                Sequence;
    uint64_t                ShowAt;
    struct FbDisplayPicture Shown;
    uint32_t                ChangedFirst;
    uint32_t                ChangedCount;
};

/**
 * How far the display service has come up.
 */
enum FbDisplayServiceStep {
    FbDisplayServiceNone,
    FbDisplayServiceCreated,
    FbDisplayServiceAttached
};

/**
 * The device.
 * DeviceId: The ID that deviced gave the boot framebuffer.
 * StartedAt: The monotonic time (ns) of the start. The frames of the clock count from
 *            it, and it is the generation of the device.
 * Server, Authenticate, ModuleLock: What the contract is attached with.
 * WakeWorker: Makes the worker run a step. It takes no module lock and does not wait.
 */
struct FbDisplayDevice {
    uuid_t                      DeviceId;
    uint64_t                    StartedAt;
    struct FbDisplayFramebuffer Framebuffer;
    struct FbDisplayOutput      Output;
    enum FbDisplayServiceStep   ServiceStep;
    struct DisplayService*      Display;
    struct SessionHandleService SessionHandles;
    gracht_server_t*            Server;
    DisplayAuthenticateFn       Authenticate;
    struct usched_mtx*          ModuleLock;
    void                        (*WakeWorker)(void);
};

/**
 * @brief Checks that the module can write to a mode: a framebuffer with 32 bits for
 * each pixel, 8 bits for each color, in one of the two orders of enum FbDisplayPixels.
 *
 * The mask of a color is 0xFF from UEFI and ramfb. The BIOS loader stores the number of
 * bits there, which is 8. No color field of another size has the mask 8, as a mask
 * begins at bit 0.
 *
 * @param framebufferOut Receives the size and the order. Address is NULL.
 * @return OS_EOK, or OS_ENOTSUPPORTED (logged) with the output unchanged.
 */
__EXTERN oserr_t
FbDisplayFramebufferCheck(
    _In_  const OSBootVideoDescriptor_t* video,
    _Out_ struct FbDisplayFramebuffer*   framebufferOut);

/**
 * @brief Writes rows of a picture to the same rows of the framebuffer. A black picture
 * writes black. The rows must lie inside the framebuffer.
 */
__EXTERN void
FbDisplayFramebufferWrite(
    _In_ const struct FbDisplayFramebuffer* framebuffer,
    _In_ const struct FbDisplayPicture*     picture,
    _In_ uint32_t                           firstRow,
    _In_ uint32_t                           rowCount);

/**
 * @brief Makes an image of zeroed memory and a token that only the security group
 * receiver can attach. See CreateImage in display/backend.h.
 *
 * @param size The bytes that are needed. The image gets whole pages.
 * @return OS_EOK, OS_EPERMISSIONS for a receiver that is no group, or the error of a
 *         call (logged). Nothing is left after a failure.
 */
__EXTERN oserr_t
FbDisplayStorageCreate(
    _In_  uint64_t                    size,
    _In_  uint64_t                    receiver,
    _Out_ struct DisplayImageStorage* storageOut);

/**
 * @brief Revokes the token of an image and frees its memory. Attachments of clients
 * keep the pages until they are released.
 * @return OS_EOK, or the error of the step that failed (logged). The image stays then,
 *         and another call goes on with that step.
 */
__EXTERN oserr_t
FbDisplayStorageDestroy(
    _In_ struct FbDisplayImage* image);

/**
 * @brief Makes a second token of an image, for reading and writing, that any process
 * can attach. See ShareImage in display/backend.h.
 */
__EXTERN oserr_t
FbDisplayStorageShare(
    _In_  const struct FbDisplayImage* image,
    _Out_ GrantToken_t*                tokenOut);

/** @brief Revokes a token of FbDisplayStorageShare. */
__EXTERN oserr_t
FbDisplayStorageUnshare(
    _In_ const GrantToken_t* token);

/**
 * @brief Reads the monotonic clock in nanoseconds. Needs no lock.
 * @return OS_EOK or the error of the clock, which the caller logs.
 */
__EXTERN oserr_t
FbDisplayReadClock(
    _Out_ uint64_t* nowOut);

/**
 * @brief Creates the display service and attaches the contract. The caller has set
 * DeviceId, StartedAt, Framebuffer, Server, Authenticate, ModuleLock and WakeWorker.
 * @return OS_EOK or the first error (logged). After an error FbDisplayServiceStop
 *         undoes what was done.
 */
__EXTERN oserr_t
FbDisplayServiceStart(
    _In_ struct FbDisplayDevice* device);

/**
 * @brief Detaches the contract and destroys the service. Does nothing when there is
 * none.
 * @return OS_EOK, OS_EBUSY while a list waits for the worker's step, after which the
 *         caller tries again, or another error (logged).
 */
__EXTERN oserr_t
FbDisplayServiceStop(
    _In_ struct FbDisplayDevice* device);

/**
 * @brief The work of the worker. Shows the list when its time has come and reports it,
 * copies the rows that the console session named, and lets display-common go on with
 * what waited for the list.
 *
 * @param now The monotonic time in nanoseconds, read with the module lock held.
 */
__EXTERN void
FbDisplayServiceStep(
    _In_ struct FbDisplayDevice* device,
    _In_ uint64_t                now);

/**
 * @brief Tells the worker how long to wait after a step.
 * @param untilOut Receives the time of the next step when a list waits.
 * @return true while a list waits. Otherwise only WakeWorker gives the worker work.
 */
__EXTERN bool
FbDisplayServiceHasDeadline(
    _In_  const struct FbDisplayDevice* device,
    _Out_ uint64_t*                     untilOut);

/**
 * @brief Starts the handle service of the sessions. See SessionHandleServiceStart.
 * @param jobOut Receives the cleanup job, which the unload joins.
 */
__EXTERN oserr_t
FbDisplaySessionHandlesStart(
    _In_  struct FbDisplayDevice* device,
    _Out_ uuid_t*                 jobOut);

/** @brief The session handle calls for DisplayServiceCreate. */
__EXTERN struct DisplaySessionHandleOps
FbDisplaySessionHandleCalls(
    _In_ struct FbDisplayDevice* device);

#endif //!__FB_DISPLAY_DEVICE_H__
