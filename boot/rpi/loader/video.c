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
 * Boot framebuffer:
 * Asks the VideoCore firmware for a framebuffer on the HDMI output, 32 or 16
 * bits per pixel, and describes it in VBoot.Video. The syslog service draws the kernel log on it.
 * This is the only screen output Vali has on a Raspberry Pi until a display
 * driver exists.
 *
 * The request goes through the firmware mailbox (brcm,bcm2835-mbox) on the
 * property channel. modules/platform/rpi-firmware/mailbox.h and property.h
 * describe the registers and the message layout. Here the MMU and the data
 * cache are off, so every access goes straight to memory, and the firmware
 * sees what the loader wrote without any cache maintenance.
 *
 * The framebuffer is optional. If the firmware has no display or refuses the
 * request, VBoot.Video stays zero and the boot goes on without it.
 */

#include "loader.h"

// Mailbox registers, offsets from the mailbox base. MAIL0 carries answers
// from the firmware, MAIL1 carries requests to it.
#define __MAILBOX_MAIL0_READ    0x00U
#define __MAILBOX_MAIL0_STATUS  0x18U
#define __MAILBOX_MAIL1_WRITE   0x20U
#define __MAILBOX_MAIL1_STATUS  0x38U
#define __MAILBOX_STATUS_FULL   0x80000000U
#define __MAILBOX_STATUS_EMPTY  0x40000000U

// The property channel is in the low 4 bits of a mailbox word. The upper 28
// bits hold the message address, so a message must be 16-byte aligned.
#define __MAILBOX_CHANNEL_PROPERTY 8U

// CPU address of the mailbox registers. The board trees place the mailbox
// node at 0x7e00b880 (Pi 4) and 0x7c013880 (Pi 5) on the soc bus, and the
// soc ranges move those to the addresses below.
#define __MAILBOX_BASE_PI4 0xFE00B880ULL
#define __MAILBOX_BASE_PI5 0x107C013880ULL

// The VideoCore reaches only the first 1 GiB of RAM. It reads address bits
// 31:30 as a cache alias, so a firmware address becomes a CPU address by
// clearing those bits. On the Pi 4 the soc dma-ranges map bus address
// 0xC0000000 to RAM at 0, and the loader sends that alias. The Pi 5 soc bus
// has no dma-ranges, and the firmware takes plain CPU addresses below 1 GiB
// (librt/libfdt/bcm2712.h has the details).
#define __FIRMWARE_ADDRESS_MASK  0x3FFFFFFFULL
#define __FIRMWARE_ALIAS_PI4     0xC0000000U
#define __FIRMWARE_ADDRESS_LIMIT 0x40000000ULL

// The longest the loader waits for the mailbox in each direction.
#define __MAILBOX_TIMEOUT_MS 1000U

// Property message codes. A request has buffer code 0. The firmware answers
// with 0x80000000 when it handled the message.
#define __PROPERTY_CODE_REQUEST 0x00000000U
#define __PROPERTY_CODE_SUCCESS 0x80000000U
#define __PROPERTY_END_TAG      0x00000000U

// Framebuffer tags, from the Raspberry Pi firmware property interface.
#define __TAG_ALLOCATE_BUFFER     0x00040001U // {alignment} -> {base, size}
#define __TAG_GET_PHYSICAL_SIZE   0x00040003U // {} -> {width, height}
#define __TAG_GET_PITCH           0x00040008U // {} -> {bytes per line}
#define __TAG_SET_PHYSICAL_SIZE   0x00048003U // {width, height}
#define __TAG_SET_VIRTUAL_SIZE    0x00048004U // {width, height}
#define __TAG_SET_DEPTH           0x00048005U // {bits per pixel}
#define __TAG_SET_PIXEL_ORDER     0x00048006U // {0 = BGR, 1 = RGB}
#define __TAG_SET_VIRTUAL_OFFSET  0x00048009U // {x, y}

// Pixel order answers for 32-bit pixels. BGR puts blue in the lowest byte,
// the same layout as the UEFI framebuffers Vali already draws on. A 16-bit
// framebuffer is always RGB565 (red in bits 15:11, green in 10:5, blue in
// 4:0), whatever the pixel order says.
#define __PIXEL_ORDER_BGR 0U
#define __PIXEL_ORDER_RGB 1U

// Pixel depths the syslog service can draw in. The loader asks for 32 bits
// first. The Pi 5 firmware keeps its framebuffer at 16 bits unless config.txt
// sets framebuffer_depth=32, and then answers the request with 16. The
// firmware may also refuse the 32-bit request outright, so the loader asks
// again for 16 bits.
#define __FRAMEBUFFER_DEPTH_32 32U
#define __FRAMEBUFFER_DEPTH_16 16U

// The mode the loader asks for. A display that reports no size gets 1280x720.
// Larger displays are capped at 1920x1080, and the firmware scales the
// picture to fill the screen. Text stays readable and the buffer stays small.
#define __FRAMEBUFFER_DEFAULT_WIDTH  1280U
#define __FRAMEBUFFER_DEFAULT_HEIGHT 720U
#define __FRAMEBUFFER_MAX_WIDTH      1920U
#define __FRAMEBUFFER_MAX_HEIGHT     1080U
#define __FRAMEBUFFER_ALIGNMENT      4096U

// Words in one message buffer. The allocation message is the longest one,
// 35 words (see __AllocateFramebuffer).
#define __MESSAGE_WORDS 40U

#if defined(RPI_LOADER_HOST_TEST)
// The host tests supply the register accesses and the counter, and play the
// firmware's part of the mailbox.
extern uint32_t RpiMmioRead32(uint64_t address);
extern void     RpiMmioWrite32(uint64_t address, uint32_t value);
extern uint64_t RpiCounterValue(void);
extern uint64_t RpiCounterFrequency(void);
#define __MemoryBarrier()
#else
static inline uint32_t
RpiMmioRead32(
    _In_ uint64_t address)
{
    return *(volatile uint32_t*)(uintptr_t)address;
}

static inline void
RpiMmioWrite32(
    _In_ uint64_t address,
    _In_ uint32_t value)
{
    *(volatile uint32_t*)(uintptr_t)address = value;
}

static inline uint64_t
RpiCounterValue(void)
{
    uint64_t value;
    __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(value) :: "memory");
    return value;
}

static inline uint64_t
RpiCounterFrequency(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(value));
    return value;
}

// Makes the message writes complete before the mailbox write that hands the
// message to the firmware, and keeps later reads after the answer arrived.
#define __MemoryBarrier() __asm__ volatile("dsb sy" ::: "memory")
#endif

// The message buffer. It lives in the loader's reserved BSS, which is below
// 1 GiB, so the firmware can reach it.
static uint32_t g_videoMessage[__MESSAGE_WORDS] __attribute__((aligned(16)));

/**
 * @brief Where the mailbox is and how the firmware sees loader memory.
 */
struct __Mailbox {
    uint64_t Base;
    uint32_t Alias;
};

/**
 * @brief Builds one property message in g_videoMessage.
 */
struct __Message {
    uint32_t Count;
};

static void
__MessageBegin(
    _Out_ struct __Message* message)
{
    for (uint32_t i = 0; i < __MESSAGE_WORDS; i++) {
        g_videoMessage[i] = 0;
    }

    // Word 0 is the size, filled in by __MessageEnd. Word 1 is the code.
    g_videoMessage[1] = __PROPERTY_CODE_REQUEST;
    message->Count = 2;
}

/**
 * @brief Adds one tag to the message.
 *
 * @param message Message being built.
 * @param tag Tag id, one of __TAG_*.
 * @param valueWords Words in the value buffer. The answer is written there.
 * @param values Request values, or NULL for a tag without any. When given,
 *               it holds valueWords words.
 * @return Index of the first value word, where the answer starts.
 */
static uint32_t
__MessageAddTag(
    _InOut_ struct __Message* message,
    _In_    uint32_t          tag,
    _In_    uint32_t          valueWords,
    _In_    const uint32_t*   values)
{
    uint32_t first;

    g_videoMessage[message->Count++] = tag;
    g_videoMessage[message->Count++] = valueWords * (uint32_t)sizeof(uint32_t);
    g_videoMessage[message->Count++] = __PROPERTY_CODE_REQUEST;

    first = message->Count;
    for (uint32_t i = 0; i < valueWords; i++) {
        g_videoMessage[message->Count++] = values != NULL ? values[i] : 0;
    }
    return first;
}

static void
__MessageEnd(
    _InOut_ struct __Message* message)
{
    g_videoMessage[message->Count++] = __PROPERTY_END_TAG;
    g_videoMessage[0] = message->Count * (uint32_t)sizeof(uint32_t);
}

/**
 * @brief Waits until the mailbox status register at offset clears mask.
 *
 * @return OS_EOK when the bit cleared, or OS_ETIMEOUT after
 *         __MAILBOX_TIMEOUT_MS.
 */
static oserr_t
__MailboxWait(
    _In_ const struct __Mailbox* mailbox,
    _In_ uint32_t                offset,
    _In_ uint32_t                mask)
{
    uint64_t frequency = RpiCounterFrequency();
    uint64_t start = RpiCounterValue();
    uint64_t limit = (frequency / 1000U) * __MAILBOX_TIMEOUT_MS;

    while (RpiMmioRead32(mailbox->Base + offset) & mask) {
        if (RpiCounterValue() - start > limit) {
            return OS_ETIMEOUT;
        }
    }
    return OS_EOK;
}

/**
 * @brief Sends g_videoMessage to the firmware and waits for its answer.
 *
 * Answers that do not belong to this message are skipped. The firmware may
 * still hold one from before Vali started.
 *
 * @return OS_EOK when the firmware handled the message, OS_ETIMEOUT when the
 *         mailbox did not move, or OS_EUNKNOWN when the firmware refused it.
 */
static oserr_t
__MailboxCall(
    _In_ const struct __Mailbox* mailbox)
{
    uint32_t request;
    uint32_t answer;
    oserr_t  status;

    request = (uint32_t)(uintptr_t)g_videoMessage | mailbox->Alias | __MAILBOX_CHANNEL_PROPERTY;

    status = __MailboxWait(mailbox, __MAILBOX_MAIL1_STATUS, __MAILBOX_STATUS_FULL);
    if (status != OS_EOK) {
        return status;
    }

    __MemoryBarrier();
    RpiMmioWrite32(mailbox->Base + __MAILBOX_MAIL1_WRITE, request);

    for (;;) {
        status = __MailboxWait(mailbox, __MAILBOX_MAIL0_STATUS, __MAILBOX_STATUS_EMPTY);
        if (status != OS_EOK) {
            return status;
        }

        answer = RpiMmioRead32(mailbox->Base + __MAILBOX_MAIL0_READ);
        if (answer == request) {
            break;
        }
    }

    __MemoryBarrier();
    if (g_videoMessage[1] != __PROPERTY_CODE_SUCCESS) {
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

/**
 * @brief Picks the mailbox of the board, and checks that the firmware can
 * reach the message buffer.
 *
 * @return OS_EOK, or OS_ENOTSUPPORTED for an unknown board or a message
 *         buffer at or above 1 GiB.
 */
static oserr_t
__MailboxOpen(
    _In_  const struct RpiBootContext* context,
    _Out_ struct __Mailbox*            mailbox)
{
    uint64_t messageAddress = (uintptr_t)g_videoMessage;

    if (messageAddress + sizeof(g_videoMessage) > __FIRMWARE_ADDRESS_LIMIT) {
        return OS_ENOTSUPPORTED;
    }

    if (context->Board == 4) {
        mailbox->Base = __MAILBOX_BASE_PI4;
        mailbox->Alias = __FIRMWARE_ALIAS_PI4;
    } else if (context->Board == 5) {
        mailbox->Base = __MAILBOX_BASE_PI5;
        mailbox->Alias = 0;
    } else {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

/**
 * @brief Asks the firmware for the size of the connected display, and picks
 * the framebuffer size from it.
 */
static void
__ChooseSize(
    _In_  const struct __Mailbox* mailbox,
    _Out_ uint32_t*               widthOut,
    _Out_ uint32_t*               heightOut)
{
    struct __Message message;
    uint32_t         answer;
    uint32_t         width = 0;
    uint32_t         height = 0;

    __MessageBegin(&message);
    answer = __MessageAddTag(&message, __TAG_GET_PHYSICAL_SIZE, 2, NULL);
    __MessageEnd(&message);

    // A failed question is not fatal. The allocation below can still work
    // with the default size, and it reports its own failure.
    if (__MailboxCall(mailbox) == OS_EOK) {
        width = g_videoMessage[answer];
        height = g_videoMessage[answer + 1];
    }

    if (width == 0 || height == 0) {
        width = __FRAMEBUFFER_DEFAULT_WIDTH;
        height = __FRAMEBUFFER_DEFAULT_HEIGHT;
    }
    if (width > __FRAMEBUFFER_MAX_WIDTH) {
        width = __FRAMEBUFFER_MAX_WIDTH;
    }
    if (height > __FRAMEBUFFER_MAX_HEIGHT) {
        height = __FRAMEBUFFER_MAX_HEIGHT;
    }
    *widthOut = width;
    *heightOut = height;
}

/**
 * @brief What the firmware answered for a framebuffer request.
 */
struct __Framebuffer {
    uint64_t Base;
    uint64_t Size;
    uint32_t Width;
    uint32_t Height;
    uint32_t Depth;
    uint32_t PixelOrder;
    uint32_t Pitch;
};

/**
 * @brief Asks the firmware to set up a framebuffer of the given size and
 * depth (bits per pixel).
 *
 * All tags go in one message, the way the firmware expects a mode change.
 * The firmware may answer with another depth. The answer is checked by
 * __CheckFramebuffer.
 */
static oserr_t
__AllocateFramebuffer(
    _In_  const struct __Mailbox* mailbox,
    _In_  uint32_t                width,
    _In_  uint32_t                height,
    _In_  uint32_t                bitsPerPixel,
    _Out_ struct __Framebuffer*   framebuffer)
{
    const uint32_t   size[2] = { width, height };
    const uint32_t   offset[2] = { 0, 0 };
    const uint32_t   depth[1] = { bitsPerPixel };
    const uint32_t   order[1] = { __PIXEL_ORDER_BGR };
    const uint32_t   alignment[2] = { __FRAMEBUFFER_ALIGNMENT, 0 };
    struct __Message message;
    uint32_t         physicalAnswer;
    uint32_t         depthAnswer;
    uint32_t         orderAnswer;
    uint32_t         bufferAnswer;
    uint32_t         pitchAnswer;
    oserr_t          status;

    __MessageBegin(&message);
    physicalAnswer = __MessageAddTag(&message, __TAG_SET_PHYSICAL_SIZE, 2, size);
    (void)__MessageAddTag(&message, __TAG_SET_VIRTUAL_SIZE, 2, size);
    (void)__MessageAddTag(&message, __TAG_SET_VIRTUAL_OFFSET, 2, offset);
    depthAnswer = __MessageAddTag(&message, __TAG_SET_DEPTH, 1, depth);
    orderAnswer = __MessageAddTag(&message, __TAG_SET_PIXEL_ORDER, 1, order);
    bufferAnswer = __MessageAddTag(&message, __TAG_ALLOCATE_BUFFER, 2, alignment);
    pitchAnswer = __MessageAddTag(&message, __TAG_GET_PITCH, 1, NULL);
    __MessageEnd(&message);

    status = __MailboxCall(mailbox);
    if (status != OS_EOK) {
        return status;
    }

    framebuffer->Width = g_videoMessage[physicalAnswer];
    framebuffer->Height = g_videoMessage[physicalAnswer + 1];
    framebuffer->Depth = g_videoMessage[depthAnswer];
    framebuffer->PixelOrder = g_videoMessage[orderAnswer];
    framebuffer->Base = g_videoMessage[bufferAnswer] & __FIRMWARE_ADDRESS_MASK;
    framebuffer->Size = g_videoMessage[bufferAnswer + 1];
    framebuffer->Pitch = g_videoMessage[pitchAnswer];
    return OS_EOK;
}

/**
 * @brief Checks that the firmware's answer describes a framebuffer the
 * syslog service can draw on.
 *
 * @return OS_EOK, or OS_ENOTSUPPORTED when a field is missing or the buffer
 *         is too small for the mode.
 */
static oserr_t
__CheckFramebuffer(
    _In_ const struct __Framebuffer* framebuffer)
{
    uint32_t bytesPerPixel;

    // The firmware answers a mode it can't set with a different one, or with
    // zeros. 16 bits per pixel are drawn as RGB565, and 32 bits per pixel in
    // one of the two known orders.
    if (framebuffer->Depth == __FRAMEBUFFER_DEPTH_16) {
        bytesPerPixel = 2;
    } else if (framebuffer->Depth == __FRAMEBUFFER_DEPTH_32 &&
               (framebuffer->PixelOrder == __PIXEL_ORDER_BGR || framebuffer->PixelOrder == __PIXEL_ORDER_RGB)) {
        bytesPerPixel = 4;
    } else {
        return OS_ENOTSUPPORTED;
    }

    if (framebuffer->Width == 0 || framebuffer->Height == 0 || framebuffer->Base == 0 ||
        framebuffer->Pitch < (uint64_t)framebuffer->Width * bytesPerPixel) {
        return OS_ENOTSUPPORTED;
    }

    // The kernel maps Pitch * Height bytes, so the buffer must hold them, and
    // all of it must be in the memory the firmware can reach.
    if (framebuffer->Size < (uint64_t)framebuffer->Pitch * framebuffer->Height ||
        framebuffer->Base + framebuffer->Size > __FIRMWARE_ADDRESS_LIMIT) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static int
__RangesOverlap(
    _In_ uint64_t base,
    _In_ uint64_t length,
    _In_ uint64_t otherBase,
    _In_ uint64_t otherLength)
{
    return length != 0 && otherLength != 0 &&
        base < otherBase + otherLength && otherBase < base + length;
}

// Reads the totalsize field of the firmware DTB header (big-endian, at byte 4).
// RpiPlatformPrepare has already checked the header.
static uint64_t
__FirmwareDtbLength(
    _In_ const struct RpiBootContext* context)
{
    const unsigned char* header = (const unsigned char*)context->DtbPhysical;

    return ((uint64_t)header[4] << 24) | ((uint64_t)header[5] << 16) |
           ((uint64_t)header[6] << 8) | header[7];
}

/**
 * @brief Checks that the framebuffer does not cover storage the loader still
 * needs: the loader image with its stack, the firmware DTB, the DTB copy and
 * the external payload. The kernel is placed later, from free RAM, so it
 * can't overlap.
 */
static int
__FramebufferIsClear(
    _In_ const struct RpiBootContext* context,
    _In_ uint64_t                     base,
    _In_ uint64_t                     length)
{
    extern unsigned char __rpi_loader_start[];
    uint64_t imageEnd = (uintptr_t)__rpi_loader_start + context->Kernel.ImageLength;

    if (__RangesOverlap(base, length, 0, imageEnd) ||
        __RangesOverlap(base, length, context->DtbPhysical, __FirmwareDtbLength(context)) ||
        __RangesOverlap(base, length, context->BootInformation.DeviceTree.PhysicalBase,
            context->BootInformation.DeviceTree.Length) ||
        __RangesOverlap(base, length, context->ExternalPayloadBase, context->ExternalPayloadLength)) {
        return 0;
    }
    return 1;
}

static void
__DescribeFramebuffer(
    _In_  const struct __Framebuffer* framebuffer,
    _Out_ struct VBootVideo*          video)
{
    *video = (struct VBootVideo){ 0 };
    video->FrameBuffer = framebuffer->Base;
    video->Width = framebuffer->Width;
    video->Height = framebuffer->Height;
    video->Pitch = framebuffer->Pitch;
    video->BitsPerPixel = framebuffer->Depth;

    // Masks are the largest value of each color field, positions its lowest
    // bit. RGB565 has no unused bits.
    if (framebuffer->Depth == __FRAMEBUFFER_DEPTH_16) {
        video->RedPosition = 11;
        video->RedMask = 0x1F;
        video->GreenPosition = 5;
        video->GreenMask = 0x3F;
        video->BluePosition = 0;
        video->BlueMask = 0x1F;
        return;
    }

    // The top byte of a 32-bit pixel is not shown.
    video->RedMask = video->GreenMask = video->BlueMask = video->ReservedMask = 0xFF;
    video->GreenPosition = 8;
    video->ReservedPosition = 24;
    if (framebuffer->PixelOrder == __PIXEL_ORDER_BGR) {
        video->RedPosition = 16;
        video->BluePosition = 0;
    } else {
        video->RedPosition = 0;
        video->BluePosition = 16;
    }
}

enum RpiBootStatus
RpiVideoPrepare(
    _In_ struct RpiBootContext* context)
{
    struct __Mailbox     mailbox;
    struct __Framebuffer framebuffer = { 0 };
    uint64_t             reservedBase;
    uint64_t             reservedEnd;
    uint32_t             width;
    uint32_t             height;
    oserr_t              status;

    if (context == NULL) {
        return RpiBootInvalidPlatform;
    }
    context->Video = (struct VBootVideo){ 0 };

    // Everything up to the reservation below only asks the firmware. When it
    // fails there is no framebuffer, and the boot goes on without one.
    if (__MailboxOpen(context, &mailbox) != OS_EOK) {
        return RpiBootOk;
    }

    // A 32-bit request answered with a 16-bit framebuffer passes the check,
    // so the second request is only sent when the first one failed.
    __ChooseSize(&mailbox, &width, &height);
    if (__AllocateFramebuffer(&mailbox, width, height, __FRAMEBUFFER_DEPTH_32, &framebuffer) != OS_EOK ||
        __CheckFramebuffer(&framebuffer) != OS_EOK) {
        framebuffer = (struct __Framebuffer){ 0 };
        if (__AllocateFramebuffer(&mailbox, width, height, __FRAMEBUFFER_DEPTH_16, &framebuffer) != OS_EOK ||
            __CheckFramebuffer(&framebuffer) != OS_EOK) {
            return RpiBootOk;
        }
    }

    // Reserve whole pages, so the free RAM next to the framebuffer stays page
    // aligned. NO_MAP keeps the buffer out of the kernel's cached direct map.
    // The syslog service maps it uncached.
    reservedBase = framebuffer.Base & ~RPI_PAGE_MASK;
    reservedEnd = (framebuffer.Base + framebuffer.Size + RPI_PAGE_MASK) & ~RPI_PAGE_MASK;
    if (!__FramebufferIsClear(context, reservedBase, reservedEnd - reservedBase)) {
        return RpiBootOk;
    }

    // A failed reservation empties the memory map, so the boot can't go on.
    status = DeviceTreeReserveMemoryWithAttributes(
        context,
        reservedBase,
        reservedEnd - reservedBase,
        VBOOT_MEMORY_NO_MAP
    );
    context->BootInformation.Memory.NumberOfEntries = context->MemoryMapCount;
    if (status != OS_EOK) {
        return RpiBootNoMemory;
    }

    __DescribeFramebuffer(&framebuffer, &context->Video);
    return RpiBootOk;
}
