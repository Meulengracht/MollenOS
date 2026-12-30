# virtio-gpu

`virtio-gpu` drives modern VirtIO-GPU PCI devices (`0x1af4:0x1050`) through
`ddk-display` (`protocols/contracts/display.gr`). It handles 2D scanout,
mode-setting, EDID parsing, hotplug events, dirty console row updates, and the
hardware cursor plane on QEMU AMD64 and AArch64.

When `deviced` matches a bus video device, `BootFramebufferEnumerate` skips
the legacy boot framebuffer. That keeps `fb-display` from racing with
`virtio-gpu` for the display protocol.

## Files

| File | Responsibility |
| --- | --- |
| `protocol.h` | VirtIO 1.2 section 5.7 feature bits, config registers, command/response structs and formats. |
| `device.h` | Device state, lifecycle enums, limits and internal function declarations. |
| `command.c` | Configuration register access and interrupt-driven `controlq`/`cursorq` commands. |
| `modes.c` | `GET_DISPLAY_INFO`, `GET_EDID` parsing via `ddk-edid`, mode deduplication and hotplug updates. |
| `storage.c` | SHM-backed 2D image allocation, persistent DMA mapping, host resource attach/detach and grant tokens. |
| `service.c` | `ddk-display` backend callbacks and the worker step for list completion, dirty rows and hotplug. |
| `interrupt.c` | PCI MSI-X, MSI and INTx setup for the single VirtIO-GPU interrupt route. |
| `session_handle.c` | Adapter linking `ddk-session-handle` to `display-common`. |
| `device.c` | Modern VirtIO PCI transport setup, feature negotiation, queue creation and teardown. |
| `main.c` | Module entry points, `syslogd` inhibit/uninhibit, worker job and lock-free `OnEvent`. |
| `virtio-gpu.yaml` | Driver manifest matching `0x1af4:0x1050` with `deviceio-access`, `interrupt-control` and `console-inhibit`. |

## Modes and hotplug

`device.c` negotiates `VIRTIO_F_VERSION_1`, `VIRTIO_GPU_F_EDID`,
`VIRTIO_F_RING_EVENT_IDX` and `VIRTIO_F_RING_RESET`. When `VIRTIO_GPU_F_VIRGL`
is offered, the module logs its presence and capset count and stays in 2D mode.
See [docs/virtio-gpu-virgl-evaluation.md](../../../docs/virtio-gpu-virgl-evaluation.md)
for the 3D evaluation.

`modes.c` queries `GET_DISPLAY_INFO` and, when `VIRTIO_GPU_F_EDID` is active,
`GET_EDID`. Mode 0 is the scanout rectangle reported by the host at 60 Hz,
followed by unique valid EDID modes (or `EdidGetFallback` modes when no EDID is
available). When a configuration interrupt reports `VIRTIO_GPU_EVENT_DISPLAY`,
the worker writes `EventsClear` before refreshing the outputs so changes raised
during the query are not lost. Any output whose state or mode list changed gets
a new `ListNumber` and notifies clients with `output_changed`.

## Images and cursor plane

Each image is allocated via `DMACreateStorage` and mapped persistently with
`DMAMapSHMPersistent`. Host 2D resources use `resourceWidth = stride / 4` so
padded strides and nonzero offsets map cleanly via `TRANSFER_TO_HOST_2D`.

`SetCursor` and `MoveCursor` enable `DISPLAY_FEATURE_CURSOR`. Showing a cursor
transfers the 64x64 `ARGB8888` image on `controlq` and sends `UPDATE_CURSOR` on
`cursorq`. Moving sends `MOVE_CURSOR` on `cursorq`. Hiding sends
`UPDATE_CURSOR` with resource ID 0.

## Tests

Host regression and mutation tests live in `testing/graphics/virtio-gpu/`:

```sh
python3 testing/graphics/virtio-gpu/virtio_gpu_test.py --mutation-check
```
