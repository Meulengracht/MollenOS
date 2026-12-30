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
 * VirtIO-GPU protocol definitions
 * - Wire layouts, feature bits, configuration registers, command opcodes,
 *   response codes and pixel formats from VirtIO 1.2 section 5.7.
 */

#ifndef __VIRTIO_GPU_PROTOCOL_H__
#define __VIRTIO_GPU_PROTOCOL_H__

#include <os/osdefs.h>
#include <stdint.h>

// Device feature bits (VirtIO 1.2 section 5.7.3).
#define VIRTIO_GPU_F_VIRGL         (1ULL << 0)
#define VIRTIO_GPU_F_EDID          (1ULL << 1)
#define VIRTIO_GPU_F_RESOURCE_UUID (1ULL << 2)
#define VIRTIO_GPU_F_RESOURCE_BLOB (1ULL << 3)
#define VIRTIO_GPU_F_CONTEXT_INIT  (1ULL << 4)

// Configuration event bits (VirtIO 1.2 section 5.7.4).
#define VIRTIO_GPU_EVENT_DISPLAY   (1U << 0)

// Maximum number of scanouts described by GET_DISPLAY_INFO.
#define VIRTIO_GPU_MAX_SCANOUTS    16U

// Control header flags.
#define VIRTIO_GPU_FLAG_FENCE      (1U << 0)
#define VIRTIO_GPU_FLAG_INFO_RING_IDX (1U << 1)

// VirtIO-GPU command and response types (VirtIO 1.2 section 5.7.6.7).
enum VirtioGpuCtrlType {
    // 2D commands
    VIRTIO_GPU_CMD_GET_DISPLAY_INFO = 0x0100,
    VIRTIO_GPU_CMD_RESOURCE_CREATE_2D,
    VIRTIO_GPU_CMD_RESOURCE_UNREF,
    VIRTIO_GPU_CMD_SET_SCANOUT,
    VIRTIO_GPU_CMD_RESOURCE_FLUSH,
    VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D,
    VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING,
    VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING,
    VIRTIO_GPU_CMD_GET_CAPSET_INFO,
    VIRTIO_GPU_CMD_GET_CAPSET,
    VIRTIO_GPU_CMD_GET_EDID,
    VIRTIO_GPU_CMD_RESOURCE_ASSIGN_UUID,
    VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB,
    VIRTIO_GPU_CMD_SET_SCANOUT_BLOB,

    // Cursor commands
    VIRTIO_GPU_CMD_UPDATE_CURSOR = 0x0300,
    VIRTIO_GPU_CMD_MOVE_CURSOR,

    // Success responses
    VIRTIO_GPU_RESP_OK_NODATA = 0x1100,
    VIRTIO_GPU_RESP_OK_DISPLAY_INFO,
    VIRTIO_GPU_RESP_OK_CAPSET_INFO,
    VIRTIO_GPU_RESP_OK_CAPSET,
    VIRTIO_GPU_RESP_OK_EDID,
    VIRTIO_GPU_RESP_OK_RESOURCE_UUID,
    VIRTIO_GPU_RESP_OK_MAP_INFO,

    // Error responses
    VIRTIO_GPU_RESP_ERR_UNSPEC = 0x1200,
    VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY,
    VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID,
    VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
    VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID,
    VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER
};

// 2D pixel formats matching little-endian XRGB8888 / ARGB8888 byte order.
enum VirtioGpuFormats {
    VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM = 1,
    VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM = 2,
    VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM = 3,
    VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM = 4,
    VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM = 67,
    VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM = 68,
    VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM = 121,
    VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM = 134
};

// Device-specific configuration space (VIRTIO_PCI_CAP_DEVICE_CFG).
PACKED_TYPESTRUCT(VirtioGpuConfig, {
    uint32_t EventsRead;
    uint32_t EventsClear;
    uint32_t NumScanouts;
    uint32_t NumCapsets;
});

// Common header at the start of every control and cursor command/response.
PACKED_TYPESTRUCT(VirtioGpuCtrlHeader, {
    uint32_t Type;
    uint32_t Flags;
    uint64_t FenceId;
    uint32_t ContextId;
    uint8_t  RingIdx;
    uint8_t  Padding[3];
});

PACKED_TYPESTRUCT(VirtioGpuRect, {
    uint32_t X;
    uint32_t Y;
    uint32_t Width;
    uint32_t Height;
});

PACKED_TYPESTRUCT(VirtioGpuDisplayOne, {
    VirtioGpuRect_t Rect;
    uint32_t        Enabled;
    uint32_t        Flags;
});

PACKED_TYPESTRUCT(VirtioGpuRespDisplayInfo, {
    VirtioGpuCtrlHeader_t Header;
    VirtioGpuDisplayOne_t Pmodes[VIRTIO_GPU_MAX_SCANOUTS];
});

PACKED_TYPESTRUCT(VirtioGpuGetEdid, {
    VirtioGpuCtrlHeader_t Header;
    uint32_t              Scanout;
    uint32_t              Padding;
});

PACKED_TYPESTRUCT(VirtioGpuRespEdid, {
    VirtioGpuCtrlHeader_t Header;
    uint32_t              Size;
    uint32_t              Padding;
    uint8_t               Edid[1024];
});

PACKED_TYPESTRUCT(VirtioGpuResourceCreate2d, {
    VirtioGpuCtrlHeader_t Header;
    uint32_t              ResourceId;
    uint32_t              Format;
    uint32_t              Width;
    uint32_t              Height;
});

PACKED_TYPESTRUCT(VirtioGpuResourceUnref, {
    VirtioGpuCtrlHeader_t Header;
    uint32_t              ResourceId;
    uint32_t              Padding;
});

PACKED_TYPESTRUCT(VirtioGpuSetScanout, {
    VirtioGpuCtrlHeader_t Header;
    VirtioGpuRect_t       Rect;
    uint32_t              ScanoutId;
    uint32_t              ResourceId;
});

PACKED_TYPESTRUCT(VirtioGpuResourceFlush, {
    VirtioGpuCtrlHeader_t Header;
    VirtioGpuRect_t       Rect;
    uint32_t              ResourceId;
    uint32_t              Padding;
});

PACKED_TYPESTRUCT(VirtioGpuTransferToHost2d, {
    VirtioGpuCtrlHeader_t Header;
    VirtioGpuRect_t       Rect;
    uint64_t              Offset;
    uint32_t              ResourceId;
    uint32_t              Padding;
});

PACKED_TYPESTRUCT(VirtioGpuResourceAttachBacking, {
    VirtioGpuCtrlHeader_t Header;
    uint32_t              ResourceId;
    uint32_t              EntryCount;
});

PACKED_TYPESTRUCT(VirtioGpuMemEntry, {
    uint64_t Address;
    uint32_t Length;
    uint32_t Padding;
});

PACKED_TYPESTRUCT(VirtioGpuResourceDetachBacking, {
    VirtioGpuCtrlHeader_t Header;
    uint32_t              ResourceId;
    uint32_t              Padding;
});

PACKED_TYPESTRUCT(VirtioGpuCursorPos, {
    uint32_t ScanoutId;
    uint32_t X;
    uint32_t Y;
    uint32_t Padding;
});

PACKED_TYPESTRUCT(VirtioGpuUpdateCursor, {
    VirtioGpuCtrlHeader_t Header;
    VirtioGpuCursorPos_t  Position;
    uint32_t              ResourceId;
    uint32_t              HotX;
    uint32_t              HotY;
    uint32_t              Padding;
});

#endif //!__VIRTIO_GPU_PROTOCOL_H__
