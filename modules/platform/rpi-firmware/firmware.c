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
 * Setup and release of one firmware mailbox device: DevicePrepare and
 * DeviceStart, register window, DMA context and message page, and the board
 * information the firmware reports. These steps call deviced, so they run
 * only from registration and teardown, never from a GPIO or clock request.
 */

#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <stdio.h>
#include <string.h>

#include "firmware.h"
#include "property.h"

// The firmware must reach the message page with a 32-bit address, so the DMA
// context limits device addresses to 4 GiB.
#define __DMA_ADDRESS_LIMIT  0xFFFFFFFFULL

// Message buffers must be 16-byte aligned (the low 4 bits of a mailbox word
// are the channel).
#define __MESSAGE_ALIGNMENT  16U

void
RpiFirmwareInitialize(
    _In_ RpiFirmware_t* firmware,
    _In_ uuid_t         deviceId)
{
    memset(firmware, 0, sizeof(RpiFirmware_t));
    firmware->DeviceId = deviceId;
    usched_mtx_init(&firmware->CallLock, USCHED_MUTEX_PLAIN);
}

static oserr_t
__AcquireRegisters(
    _In_ RpiFirmware_t* firmware)
{
    struct DeviceResources resources;
    DeviceIo_t*            window;
    oserr_t                oserr;

    oserr = DeviceGetResources(firmware->DeviceId, &resources);
    if (oserr != OS_EOK) {
        ERROR("RPI-FW %u: reading the device resources failed: %u", firmware->DeviceId, oserr);
        return oserr;
    }

    // The mailbox node has one register window. All five registers lie in
    // its first RPI_MAILBOX_WINDOW_SIZE bytes.
    window = &resources.Registers[0];
    if (resources.Count < 1 || window->Type != DeviceIoMemoryBased ||
        window->Access.Memory.Length < RPI_MAILBOX_WINDOW_SIZE) {
        ERROR("RPI-FW %u: the device needs a memory register window of at least %u bytes "
            "(%u windows, type %u, length %zu)", firmware->DeviceId, RPI_MAILBOX_WINDOW_SIZE,
            resources.Count, resources.Count > 0 ? window->Type : 0,
            resources.Count > 0 ? window->Access.Memory.Length : 0);
        return OS_ENOTSUPPORTED;
    }

    firmware->Registers = *window;
    oserr = DeviceIoAcquire(&firmware->Registers);
    if (oserr != OS_EOK) {
        ERROR("RPI-FW %u: acquiring the register window failed: %u", firmware->DeviceId, oserr);
        return oserr;
    }
    firmware->Stage = RpiFirmwareStageRegisters;
    return OS_EOK;
}

static oserr_t
__AllocateMessagePage(
    _In_ RpiFirmware_t* firmware)
{
    struct DMARequirements   requirements = {
        .Length = RPI_FIRMWARE_PAGE_SIZE,
        .Alignment = __MESSAGE_ALIGNMENT,
        .Boundary = 0,
        .Contiguous = true
    };
    const struct DMASegment* segments;
    uint32_t                 segmentCount;
    oserr_t                  oserr;

    // A failed open may still hand back a context that only exists for
    // cleanup. It is kept, and RpiFirmwareRelease closes it.
    oserr = DMAOpen(firmware->DeviceId, __DMA_ADDRESS_LIMIT, &firmware->Dma);
    if (oserr != OS_EOK) {
        ERROR("RPI-FW %u: opening the DMA context failed: %u", firmware->DeviceId, oserr);
        return oserr;
    }

    oserr = DMAAllocate(firmware->Dma, &requirements, &firmware->Buffer);
    if (oserr != OS_EOK) {
        ERROR("RPI-FW %u: allocating the message page failed: %u", firmware->DeviceId, oserr);
        return oserr;
    }

    // The firmware gets the device address of the page, never a CPU address.
    segments = DMABufferSegments(firmware->Buffer, &segmentCount);
    if (segmentCount != 1 || segments[0].Length < RPI_FIRMWARE_PAGE_SIZE) {
        ERROR("RPI-FW %u: the message page is not one segment (%u segments)", firmware->DeviceId, segmentCount);
        return OS_ENOTSUPPORTED;
    }

    oserr = RpiMailboxInitialize(
        &firmware->Mailbox,
        &firmware->Registers,
        DMABufferData(firmware->Buffer),
        RPI_FIRMWARE_PAGE_SIZE,
        segments[0].Address
    );
    if (oserr != OS_EOK) {
        return oserr;
    }
    firmware->Stage = RpiFirmwareStageMailbox;
    return OS_EOK;
}

// Whether an information request is needed for setup to go on.
enum __QueryNeed {
    // The request proves that the transport works. Any failure stops setup.
    __QueryRequired,
    // The value is only logged. When the firmware answers but refuses the
    // tag, setup goes on without it.
    __QueryOptional
};

// Tells whether the firmware read the message and answered it, but did not
// answer this tag. Firmware for BCM2712 (Raspberry Pi 5, Compute Module 5)
// has dropped several tags, such as get board model and get board revision,
// and answers them with buffer code 0x80000001 ("could not parse the
// request"). Older firmware leaves an unknown tag without bit 31 in its tag
// code. Transport failures (deadlines, a wrong answer word, no free slot)
// are not refusals.
static bool
__FirmwareRefusedTag(
    _In_ const RpiFailure_t* failure)
{
    return failure->Reason == RpiFailureParseError || failure->Reason == RpiFailureNotAnswered;
}

// Runs one information request. CallLock must be held. Returns OS_ENOENT,
// after one NOTICE line, when an optional request was refused by the
// firmware. Every other failure is logged as an error and returned. These
// requests only run in setup, so each one gets the setup deadline.
static oserr_t
__QueryWords(
    _In_  RpiFirmware_t*   firmware,
    _In_  uint32_t         tag,
    _In_  uint32_t         words,
    _In_  enum __QueryNeed need,
    _In_  const char*      action,
    _Out_ uint32_t*        valuesOut)
{
    RpiPropertyRequest_t request = { 0 };
    RpiFailure_t         failure = { RpiFailureNone, 0 };
    oserr_t              oserr;

    request.Tag = tag;
    request.ValueWords = words;
    request.AnswerWords = words;
    
    oserr = RpiPropertyCall(
        &firmware->Mailbox,
        &firmware->Notes,
        &request,
        RPI_MAILBOX_SETUP_DEADLINE_US,
        &failure
    );
    if (oserr != OS_EOK) {
        if (need == __QueryOptional && __FirmwareRefusedTag(&failure)) {
            NOTICE("RPI-FW %u: the firmware does not answer %s (tag 0x%08x, %s 0x%x), going on without it",
                firmware->DeviceId, action, tag, RpiFailureText(failure.Reason), failure.Detail);
            return OS_ENOENT;
        }
        RpiLogFailure(&firmware->LogLimit, firmware->DeviceId, tag, action, 0, oserr, &failure);
        return oserr;
    }

    for (uint32_t i = 0; i < words; i++) {
        valuesOut[i] = request.Value[i];
    }
    return OS_EOK;
}

// Formats one optional value for the board line, or "not given" when the
// firmware refused its tag.
static void
__FormatValue(
    _Out_ char*    text,
    _In_  size_t   size,
    _In_  oserr_t  status,
    _In_  uint32_t value)
{
    if (status == OS_EOK) {
        snprintf(text, size, "0x%08x", value);
    } else {
        snprintf(text, size, "not given");
    }
}

static oserr_t
__LogBoard(
    _In_ RpiFirmware_t* firmware)
{
    uint32_t revision;
    uint32_t model = 0;
    uint32_t boardRevision = 0;
    uint32_t memory[2] = { 0, 0 };
    oserr_t  oserr;
    oserr_t  modelStatus;
    oserr_t  boardRevisionStatus;
    oserr_t  memoryStatus;
    char     modelText[16];
    char     boardRevisionText[16];

    // The firmware revision is the first call, so it also proves that the
    // transport works. A firmware that cannot answer it cannot serve GPIO or
    // clock requests either, so any failure stops setup.
    oserr = __QueryWords(firmware, RPI_TAG_GET_FIRMWARE_REVISION, 1, __QueryRequired,
        "reading the firmware revision", &revision);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The rest is only for the log, and BCM2712 firmware refuses the board
    // tags (Raspberry Pi moved that information to the device tree). A
    // refused tag is skipped. A transport failure still stops setup.
    modelStatus = __QueryWords(firmware, RPI_TAG_GET_BOARD_MODEL, 1, __QueryOptional,
        "reading the board model", &model);
    if (modelStatus != OS_EOK && modelStatus != OS_ENOENT) {
        return modelStatus;
    }

    boardRevisionStatus = __QueryWords(firmware, RPI_TAG_GET_BOARD_REVISION, 1, __QueryOptional,
        "reading the board revision", &boardRevision);
    if (boardRevisionStatus != OS_EOK && boardRevisionStatus != OS_ENOENT) {
        return boardRevisionStatus;
    }

    memoryStatus = __QueryWords(firmware, RPI_TAG_GET_ARM_MEMORY, 2, __QueryOptional,
        "reading the ARM memory", memory);
    if (memoryStatus != OS_EOK && memoryStatus != OS_ENOENT) {
        return memoryStatus;
    }

    // The firmware revision is the build time in seconds since 1970. The
    // board revision tells which Pi 4 this is (for example 0xc03111 or
    // 0xd03114), which bring-up needs. The system log cuts lines at about
    // 128 characters, so this takes two lines.
    __FormatValue(modelText, sizeof(modelText), modelStatus, model);
    __FormatValue(boardRevisionText, sizeof(boardRevisionText), boardRevisionStatus, boardRevision);
    NOTICE("RPI-FW %u: firmware revision 0x%08x (%u), board model %s, board revision %s",
        firmware->DeviceId, revision, revision, modelText, boardRevisionText);
    if (memoryStatus == OS_EOK) {
        NOTICE("RPI-FW %u: ARM memory at 0x%08x, %u MiB, message page at device address 0x%08x",
            firmware->DeviceId, memory[0], memory[1] / (1024U * 1024U), firmware->Mailbox.BufferAddress);
    } else {
        NOTICE("RPI-FW %u: ARM memory not given, message page at device address 0x%08x",
            firmware->DeviceId, firmware->Mailbox.BufferAddress);
    }
    return OS_EOK;
}

oserr_t
RpiFirmwareSetup(
    _In_ RpiFirmware_t* firmware)
{
    oserr_t oserr;

    oserr = DeviceSetStage(firmware->DeviceId, DevicePrepare);
    if (oserr != OS_EOK) {
        ERROR("RPI-FW %u: preparing the device failed: %u", firmware->DeviceId, oserr);
        return oserr;
    }
    firmware->Stage = RpiFirmwareStagePrepared;

    oserr = __AcquireRegisters(firmware);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The page exists before DeviceStart, which lets the firmware reach
    // memory through the device's DMA description.
    oserr = __AllocateMessagePage(firmware);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = DeviceSetStage(firmware->DeviceId, DeviceStart);
    if (oserr != OS_EOK) {
        ERROR("RPI-FW %u: starting the device failed: %u", firmware->DeviceId, oserr);
        return oserr;
    }
    firmware->Stage = RpiFirmwareStageStarted;

    usched_mtx_lock(&firmware->CallLock);
    oserr = __LogBoard(firmware);
    usched_mtx_unlock(&firmware->CallLock);
    return oserr;
}

// Release steps, to tell their failure lines apart.
enum __ReleaseStep {
    __ReleaseStepAnswerOwed = 1,
    __ReleaseStepFree,
    __ReleaseStepClose,
    __ReleaseStepRegisters,
    __ReleaseStepStop
};

// Writes the line for a failed release step. The cleanup job tries again
// once a second, so the same failure is written again only after
// RPI_LOG_REPEAT_INTERVAL_US.
static void
__LogReleaseFailure(
    _In_ RpiFirmware_t*     firmware,
    _In_ enum __ReleaseStep step,
    _In_ const char*        text,
    _In_ oserr_t            oserr)
{
    uint32_t heldBack;

    if (RpiLogShouldWrite(&firmware->ReleaseLimit, 0, step, (uint32_t)oserr, &heldBack)) {
        ERROR("RPI-FW %u: %s: %u, %u repeats not logged", firmware->DeviceId, text, oserr, heldBack);
    }
}

static oserr_t
__FreeMessagePage(
    _In_ RpiFirmware_t* firmware)
{
    bool    answerOwed;
    oserr_t oserr;

    if (firmware->Buffer == NULL) {
        return OS_EOK;
    }

    // A call that timed out leaves its slot to the firmware until the answer
    // comes. Look for answers that came since, and keep the page while any
    // slot still waits.
    if (firmware->Stage >= RpiFirmwareStageMailbox) {
        usched_mtx_lock(&firmware->CallLock);
        RpiMailboxDrain(&firmware->Mailbox);
        answerOwed = RpiMailboxHasWaitingSlots(&firmware->Mailbox);
        usched_mtx_unlock(&firmware->CallLock);
        if (answerOwed) {
            __LogReleaseFailure(firmware, __ReleaseStepAnswerOwed,
                "the firmware still owes an answer, keeping the message page", OS_EBUSY);
            return OS_EBUSY;
        }
    }

    oserr = DMAFree(&firmware->Buffer);
    if (oserr != OS_EOK) {
        __LogReleaseFailure(firmware, __ReleaseStepFree, "freeing the message page failed", oserr);
        return oserr;
    }

    // Without the page there is no mailbox transport and no started device
    // left to undo. The register window and DevicePrepare still are.
    if (firmware->Stage > RpiFirmwareStageRegisters) {
        firmware->Stage = RpiFirmwareStageRegisters;
    }
    return OS_EOK;
}

oserr_t
RpiFirmwareRelease(
    _In_ RpiFirmware_t* firmware)
{
    oserr_t oserr;

    // Each step lowers Stage or clears its own pointer when it succeeds, so a
    // retry starts at the step that failed.
    oserr = __FreeMessagePage(firmware);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (firmware->Dma != NULL) {
        oserr = DMAClose(&firmware->Dma);
        if (oserr != OS_EOK) {
            __LogReleaseFailure(firmware, __ReleaseStepClose, "closing the DMA context failed", oserr);
            return oserr;
        }
    }

    if (firmware->Stage >= RpiFirmwareStageRegisters) {
        oserr = DeviceIoRelease(&firmware->Registers);
        if (oserr != OS_EOK) {
            __LogReleaseFailure(firmware, __ReleaseStepRegisters, "releasing the register window failed", oserr);
            return oserr;
        }
        firmware->Stage = RpiFirmwareStagePrepared;
    }

    // DeviceStop also undoes a DevicePrepare that was never followed by a
    // successful DeviceStart.
    if (firmware->Stage >= RpiFirmwareStagePrepared) {
        oserr = DeviceSetStage(firmware->DeviceId, DeviceStop);
        if (oserr != OS_EOK) {
            __LogReleaseFailure(firmware, __ReleaseStepStop, "stopping the device failed", oserr);
            return oserr;
        }
        firmware->Stage = RpiFirmwareStageNone;
    }
    return OS_EOK;
}
