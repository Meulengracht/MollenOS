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
 * Display images
 * - Creating, sharing and releasing images, the checks of their
 *   descriptions, and the count of lists that show an image. Storage is
 *   freed only when that count is zero, the client no longer holds the image
 *   and its shared token is revoked.
 */

#include <os/syslog.h>
#include <string.h>
#include "private.h"

void
DisplayImageReference(
    _In_  struct DisplaySessionSlot*     session,
    _In_  const struct DisplayImageSlot* image,
    _Out_ struct DisplayObjectRef*       referenceOut)
{
    referenceOut->Slot = (uint32_t)(image - session->Images) + 1;
    referenceOut->Generation = image->Generation;
    referenceOut->Type = DisplayObjectImage;
}

oserr_t
DisplayFindImage(
    _In_  struct DisplayService*         service,
    _In_  struct DisplaySessionSlot*     session,
    _In_  const struct DisplayObjectRef* reference,
    _Out_ struct DisplayImageSlot**      imageOut)
{
    struct DisplayImageSlot* image;

    if (reference->Type != DisplayObjectImage || !reference->Slot ||
        reference->Slot > service->Info.MaxImagesPerSession) {
        return OS_ENOENT;
    }
    image = &session->Images[reference->Slot - 1];
    if (image->State != DisplayImageHeld || image->Generation != reference->Generation) {
        return OS_ENOENT;
    }
    *imageOut = image;
    return OS_EOK;
}

oserr_t
DisplayCheckDescription(
    _In_  const struct DisplayService*          service,
    _In_  const struct DisplayImageDescription* description,
    _Out_ uint64_t*                             bytesOut)
{
    uint64_t pixelBytes;

    // The enum value is checked before it is turned into a bit, so an
    // unknown value can never shift past the width of the mask.
    if (description->Format != DisplayFormatXrgb8888 && description->Format != DisplayFormatArgb8888) {
        return OS_ENOTSUPPORTED;
    }
    if (!(service->Info.Formats & DISPLAY_FORMAT_BIT(description->Format))) {
        return OS_ENOTSUPPORTED;
    }

    // No Broadcom scaler reads the tiled layouts of the V3D.
    if (description->Layout != DisplayLayoutLinear) {
        return OS_ENOTSUPPORTED;
    }
    if (!description->Width || !description->Height) {
        return OS_EINVALPARAMS;
    }
    if ((uint64_t)description->Stride < (uint64_t)description->Width * DISPLAY_BYTES_PER_PIXEL) {
        return OS_EINVALPARAMS;
    }
    if (description->Stride % service->Info.StrideAlignment != 0) {
        return OS_EINVALPARAMS;
    }

    // Two 32-bit values cannot overflow 64 bits when multiplied. The offset
    // is compared by subtraction, which cannot wrap either.
    pixelBytes = (uint64_t)description->Stride * description->Height;
    if (description->Offset > service->Info.MaxImageBytes ||
        pixelBytes > service->Info.MaxImageBytes - description->Offset) {
        return OS_EINVALPARAMS;
    }
    *bytesOut = description->Offset + pixelBytes;
    return OS_EOK;
}

oserr_t
DisplayCheckImageForMode(
    _In_ const struct DisplayService*   service,
    _In_ const struct DisplayImageSlot* image,
    _In_ const struct DisplayMode*      mode)
{
    uint64_t bytes;
    oserr_t  status;

    // The image passed this check when it was made. It runs again here, so a
    // check of the description can never be missed on the way to the screen.
    status = DisplayCheckDescription(service, &image->Description, &bytes);
    if (status != OS_EOK) {
        return status;
    }
    if (bytes > image->Storage.Size) {
        return OS_EINVALPARAMS;
    }

    // The scaler does not scale in version 1, so the image fills the mode.
    if (image->Description.Width != mode->Width || image->Description.Height != mode->Height) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

static bool
__SameDescription(
    _In_ const struct DisplayImageDescription* left,
    _In_ const struct DisplayImageDescription* right)
{
    return left->Format == right->Format && left->Layout == right->Layout &&
        left->Width == right->Width && left->Height == right->Height &&
        left->Stride == right->Stride && left->Offset == right->Offset;
}

/**
 * @brief Answers a create whose creation ID is not above the last one of the
 * session. Such an ID can only repeat an earlier create.
 * @return OS_EOK with the image of a held repeat, OS_EPROTOCOL for a repeat
 *         with another description, or OS_ENOENT for a released image or an
 *         ID that made no image.
 */
static oserr_t
__RepeatCreate(
    _In_  struct DisplayService*                service,
    _In_  struct DisplaySessionSlot*            session,
    _In_  uint64_t                              creationId,
    _In_  const struct DisplayImageDescription* description,
    _Out_ struct DisplayObjectRef*              imageOut,
    _Out_ struct DisplayImageStorage*           storageOut)
{
    struct DisplayImageSlot* image;
    uint32_t                 i;

    for (i = 0; i < service->Info.MaxImagesPerSession; i++) {
        image = &session->Images[i];
        if (image->State == DisplayImageFree || image->CreationId != creationId) {
            continue;
        }
        if (!__SameDescription(&image->Description, description)) {
            return OS_EPROTOCOL;
        }
        if (image->State != DisplayImageHeld) {
            return OS_ENOENT;
        }
        DisplayImageReference(session, image, imageOut);
        *storageOut = image->Storage;
        return OS_EOK;
    }
    return OS_ENOENT;
}

/**
 * @brief The number of images a session can have. The console session gets
 * DISPLAY_CONSOLE_IMAGES, or less when the device has less for every session.
 */
static uint32_t
__ImageLimit(
    _In_ const struct DisplayService*     service,
    _In_ const struct DisplaySessionSlot* session)
{
    if (session->Access == DisplaySessionConsole && service->Info.MaxImagesPerSession > DISPLAY_CONSOLE_IMAGES) {
        return DISPLAY_CONSOLE_IMAGES;
    }
    return service->Info.MaxImagesPerSession;
}

static struct DisplayImageSlot*
__FindFreeImage(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session)
{
    uint32_t limit = __ImageLimit(service, session);
    uint32_t i;

    for (i = 0; i < limit; i++) {
        if (session->Images[i].State == DisplayImageFree) {
            return &session->Images[i];
        }
    }
    return NULL;
}

/**
 * @brief Asks the backend to revoke the shared token of an image, if it has
 * one. On failure the token stays recorded, and DisplayCollectImages tries
 * again.
 * @return OS_EOK when there was no token or the revoke succeeded, otherwise
 *         the backend error (logged).
 */
static oserr_t
__UnshareImage(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session,
    _In_ struct DisplayImageSlot*   image)
{
    oserr_t status;

    if (image->Share != DisplayImageShared) {
        return OS_EOK;
    }
    status = service->Backend.Ops->UnshareImage(service->Backend.Device, &image->Storage, &image->SharedToken);
    if (status != OS_EOK) {
        ERROR("display: revoking the shared token of image %u of session %u failed: %u",
              (uint32_t)(image - session->Images) + 1, (uint32_t)(session - service->Sessions) + 1, status);
        return status;
    }

    // The service has no use for the token any more, and its secret should
    // not stay in memory.
    image->Share = DisplayImageNotShared;
    memset(&image->SharedToken, 0, sizeof(image->SharedToken));
    return OS_EOK;
}

/**
 * @brief Asks the backend to free the storage of a released image that
 * scanout does not read. The shared token is revoked first, because freed
 * storage must not stay reachable through a token. On failure the image
 * stays released, and DisplayCollectImages tries again.
 * @return OS_EOK or the backend error (logged).
 */
static oserr_t
__DestroyStorage(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session,
    _In_ struct DisplayImageSlot*   image)
{
    oserr_t status;

    status = __UnshareImage(service, session, image);
    if (status != OS_EOK) {
        return status;
    }
    status = service->Backend.Ops->DestroyImage(service->Backend.Device, &image->Storage);
    if (status != OS_EOK) {
        ERROR("display: freeing the storage of image %u of session %u failed: %u",
              (uint32_t)(image - session->Images) + 1,
              (uint32_t)(session - service->Sessions) + 1, status);
        return status;
    }

    // The render source ends with the storage, because a held present of a
    // released image reads it until the present is given or dropped. The
    // generation stays, so the old reference never names a new image.
    DisplayRenderSourceEnd(service, image);
    image->State = DisplayImageFree;
    image->Storage.Storage = NULL;
    session->ImageCount--;
    return OS_EOK;
}

/**
 * @brief Makes a draining session free once its last image is gone.
 */
static void
__FinishDraining(
    _In_ struct DisplaySessionSlot* session)
{
    if (session->State == DisplaySessionStateDraining && session->ImageCount == 0) {
        session->State = DisplaySessionStateFree;
    }
}

oserr_t
DisplayImageCreate(
    _In_  struct DisplayService*                service,
    _In_  const struct DisplayCaller*           caller,
    _In_  const struct DisplaySessionRef*       sessionRef,
    _In_  uint64_t                              creationId,
    _In_  const struct DisplayImageDescription* description,
    _Out_ struct DisplayObjectRef*              imageOut,
    _Out_ struct DisplayImageStorage*           storageOut)
{
    struct DisplaySessionSlot* session;
    struct DisplayImageSlot*   image;
    struct DisplayImageStorage storage;
    uint64_t                   bytes;
    oserr_t                    status;

    status = DisplayFindImageSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (!creationId) {
        return OS_EINVALPARAMS;
    }

    // Every image with storage was made with an ID at or below the last one.
    // A larger ID is a new create, a smaller one a repeat. A repeat is answered
    // before any other check, so it succeeds also when the table is full.
    if (creationId <= session->LastCreationId) {
        return __RepeatCreate(service, session, creationId, description, imageOut, storageOut);
    }

    status = DisplayCheckDescription(service, description, &bytes);
    if (status != OS_EOK) {
        return status;
    }
    image = __FindFreeImage(service, session);
    if (image == NULL) {
        return OS_EBUSY;
    }
    if (!service->NextObjectGeneration) {
        return OS_EOVERFLOW;
    }

    status = service->Backend.Ops->CreateImage(
        service->Backend.Device,
        description,
        bytes,
        caller->Principal,
        &storage
    );
    if (status != OS_EOK) {
        ERROR("display: the backend could not make an image of %llu bytes: %u",
              (unsigned long long)bytes, status);
        return status;
    }

    image->Storage = storage;
    image->Description = *description;
    image->CreationId = creationId;
    image->ScanoutUses = 0;
    image->Share = DisplayImageNotShared;
    image->Render = (struct DisplayRenderSource) { .State = DisplayRenderSourceNone };
    image->Generation = service->NextObjectGeneration++;
    session->ImageCount++;

    // Storage smaller than asked for would let the scaler read past it. The
    // image is released at once, and its storage freed now or by collect.
    // The creation ID is not kept, as a failed create uses up no ID.
    if (storage.Size < bytes) {
        ERROR("display: the backend made %llu bytes for an image of %llu bytes",
              (unsigned long long)storage.Size, (unsigned long long)bytes);
        image->State = DisplayImageReleased;
        image->CreationId = 0;
        status = __DestroyStorage(service, session, image);
        if (status != OS_EOK) {
            WARNING("display: the storage that was too small is freed later");
        }
        return OS_EUNKNOWN;
    }

    image->State = DisplayImageHeld;
    session->LastCreationId = creationId;
    DisplayImageReference(session, image, imageOut);
    *storageOut = storage;
    return OS_EOK;
}

void
DisplayReleaseImageSlot(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session,
    _In_ struct DisplayImageSlot*   image)
{
    oserr_t status;

    image->State = DisplayImageReleased;

    // The storage can be freed below, so no console state may name the image.
    DisplayConsoleForgetImage(service, image);

    // The shared token goes at once, also while scanout still reads the
    // image, so the graphics service cannot attach a released image. A
    // failure is logged by __UnshareImage with the image and the session.
    // Collect then revokes the token and frees the storage, which must not
    // go while the token works.
    status = __UnshareImage(service, session, image);
    if (status != OS_EOK) {
        return;
    }
    if (image->ScanoutUses != 0) {
        return;
    }

    // The failure is logged by __DestroyStorage, and collect tries again.
    status = __DestroyStorage(service, session, image);
    if (status != OS_EOK) {
        WARNING("display: the storage of a released image is freed later");
    }
}

oserr_t
DisplayImageRelease(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* sessionRef,
    _In_ const struct DisplayObjectRef*  imageRef)
{
    struct DisplaySessionSlot* session;
    struct DisplayImageSlot*   image;
    oserr_t                    status;

    status = DisplayFindImageSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = DisplayFindImage(service, session, imageRef, &image);
    if (status != OS_EOK) {
        return status;
    }
    DisplayReleaseImageSlot(service, session, image);
    return OS_EOK;
}

oserr_t
DisplayImageShare(
    _In_  struct DisplayService*          service,
    _In_  const struct DisplayCaller*     caller,
    _In_  const struct DisplaySessionRef* sessionRef,
    _In_  const struct DisplayObjectRef*  imageRef,
    _Out_ GrantToken_t*                   tokenOut)
{
    struct DisplaySessionSlot* session;
    struct DisplayImageSlot*   image;
    GrantToken_t               token;
    oserr_t                    status;

    status = DisplayFindControlSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = DisplayFindImage(service, session, imageRef, &image);
    if (status != OS_EOK) {
        return status;
    }

    // One shared token per image. A repeat gets the same token, so a lost
    // answer is recovered without a second token the service would have to
    // revoke as well.
    if (image->Share == DisplayImageShared) {
        *tokenOut = image->SharedToken;
        return OS_EOK;
    }
    status = service->Backend.Ops->ShareImage(service->Backend.Device, &image->Storage, &token);
    if (status != OS_EOK) {
        ERROR("display: the backend could not share image %u: %u", imageRef->Slot, status);
        return status;
    }
    image->SharedToken = token;
    image->Share = DisplayImageShared;
    *tokenOut = token;
    return OS_EOK;
}

void
DisplayImageUseBegin(
    _In_ struct DisplayImageSlot* image)
{
    image->ScanoutUses++;
}

void
DisplayImageUseEnd(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session,
    _In_ struct DisplayImageSlot*   image)
{
    struct DisplayObjectRef reference;

    image->ScanoutUses--;
    if (image->ScanoutUses != 0) {
        return;
    }

    // A held image goes back to its client. Only an open session can get the
    // event: a closing session has a client that asked to end it.
    if (image->State == DisplayImageHeld) {
        if (session->State == DisplaySessionStateOpen) {
            DisplayImageReference(session, image, &reference);
            service->Events.Released(session->Caller.Endpoint, &reference);
        }
        return;
    }

    // The client let go of the image while it was on the screen. Its storage
    // is freed now, or by collect when the backend fails.
    if (__DestroyStorage(service, session, image) == OS_EOK) {
        __FinishDraining(session);
    }
}

oserr_t
DisplayCollectImages(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session)
{
    struct DisplayImageSlot* image;
    oserr_t                  firstError = OS_EOK;
    oserr_t                  status;
    uint32_t                 i;

    for (i = 0; i < service->Info.MaxImagesPerSession; i++) {
        image = &session->Images[i];
        if (image->State != DisplayImageReleased) {
            continue;
        }

        // A released image loses its shared token also while scanout still
        // reads it. __DestroyStorage below revokes it too, so this only
        // matters for an image that is still on the screen.
        if (image->ScanoutUses != 0) {
            status = __UnshareImage(service, session, image);
            if (status != OS_EOK && firstError == OS_EOK) {
                firstError = status;
            }
            continue;
        }
        status = __DestroyStorage(service, session, image);
        if (status != OS_EOK && firstError == OS_EOK) {
            firstError = status;
        }
    }
    __FinishDraining(session);
    return firstError;
}
