/**
 * MollenOS
 *
 * Copyright (C) Philip Meulengracht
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
 */

#ifndef __DEVICED_BCM_PCI_H__
#define __DEVICED_BCM_PCI_H__

#include <bus/pci/host.h>
#include <ddk/io.h>
#include <firmware/boards/bcm.h>
#include <threads.h>

// Forward declarations
struct PciHostOperations;
struct __Bcm2712ResetMapping;

/**
 * @brief Register locations and setup functions for one Broadcom chip type.
 *
 * Validate checks firmware settings before any controller writes. Prepare
 * resets the controller and sets up its electrical interface (PHY).
 * ProgramInbound sets the address ranges that devices can use to reach system
 * memory or registers. Start applies connection settings and allows the
 * connected device to start. Stop must also handle an incomplete Prepare and
 * preserve unfinished resources on error so it can be called again.
 * RegisterLength is in bytes; ConfigIndex and ConfigData are register offsets
 * used to select a PCI device and access its configuration.
 */
struct BcmPciVariant {
    enum FdtPciHostType Type;
    size_t              RegisterLength;
    size_t              ConfigIndex;
    size_t              ConfigData;
    
    oserr_t (*Validate)(
        _In_  const struct FdtPciHost* firmware,
        _Out_ unsigned int*           dmaOrder);
    oserr_t (*Prepare)(
        _In_ PciHost_t*               bus,
        _In_ const struct FdtPciHost* firmware);
    oserr_t (*ProgramInbound)(
        _In_ PciHost_t*               bus,
        _In_ const struct FdtPciHost* firmware,
        _In_ unsigned int            dmaOrder);
    oserr_t (*Start)(
        _In_ PciHost_t*               bus,
        _In_ const struct FdtPciHost* firmware);
    oserr_t (*Stop)(
        _In_ PciHost_t* bus);
};

/**
 * @brief How far one PCI host controller has come, in the order it moves
 * through the values. BcmPciInitialize takes it to BcmPciHostReady, and
 * BcmPciDestroy takes it from any value to BcmPciHostStopped.
 */
enum BcmPciHostState {
    // Setup is running, or it failed before the link came up.
    BcmPciHostStarting = 0,
    // The link is up and callers can access device configuration registers.
    // This alone does not make the host usable for DMA.
    BcmPciHostReady,
    // Teardown has started. The hardware may still be running.
    BcmPciHostStopping,
    // The variant has stopped the hardware.
    BcmPciHostStopped
};

/**
 * @brief Saved firmware settings and setup state for one PCI host controller.
 *
 * ConfigLock prevents two callers from selecting and accessing different PCI
 * devices at the same time. Firmware contains pointers into the original
 * device-tree data. The caller must keep that data unchanged and mapped, along
 * with the main controller registers, until BcmPciDestroy succeeds.
 * InboundConfigured records successful installation of device-to-system address
 * ranges. It is kept apart from State on purpose, because a host can answer
 * configuration access before it is usable for DMA. It does not certify safe
 * buffers, cache handling or driver readiness.
 */
struct BcmPciHost {
    struct FdtPciHost           Firmware;
    const struct BcmPciVariant* Variant;
    mtx_t                       ConfigLock;
    enum BcmPciHostState        State;
    int                         InboundConfigured;
    // Calibration cleanup must survive a failed release during initialization.
    DeviceIo_t                  RescalIo;
    int                         RescalAcquired;
    int                         RescalPendingClear;

    // Hosts using the same reset registers keep one mapping alive together.
    // BridgeResetId still selects only this host's signal within those registers.
    // BridgeResetStopPending is set by Prepare once this host may have changed
    // its reset signal, and cleared by Stop once it has held the device in reset
    // and released the bridge reset. The mapping itself stays until Stop has
    // released BridgeReset. The combinations are:
    // - BridgeReset NULL: no mapping, nothing to undo.
    // - BridgeReset set, BridgeResetStopPending set: Stop must do the reset
    //   writes, then release the mapping.
    // - BridgeReset set, BridgeResetStopPending clear: the writes are done, or
    //   acquiring the mapping failed with its cleanup unfinished. Stop only
    //   releases the mapping.
    struct __Bcm2712ResetMapping* BridgeReset;
    uint32_t                       BridgeResetId;
    int                            BridgeResetStopPending;
};

__EXTERN const struct BcmPciVariant g_bcm2711PciVariant;
__EXTERN const struct BcmPciVariant g_bcm2712PciVariant;

/**
 * @brief Find the register layout and setup functions for a supported chip.
 *
 * @param type Host controller type read from firmware.
 * @return BCM2711 or BCM2712 settings, or NULL for an unsupported type.
 */
__EXTERN const struct BcmPciVariant*
BcmPciGetVariant(
    _In_ enum FdtPciHostType type);

/**
 * @brief Construct and initialize a Broadcom host without registering or scanning it.
 *
 * @param firmware Validated host description. Keep its tree alive until the host
 *                 is attached with PciHostAttach or destroyed with PciHostDestroy.
 * @param hostOut Receives the unregistered host on success. On failure, receives
 *                NULL unless cleanup also failed. A non-NULL failed host must
 *                only be passed to PciHostDestroy until cleanup succeeds.
 * @return OS_EOK on success, OS_ENOTCONNECTED when the link did not come up
 *         (no device in the slot), or a range, allocation, mapping or setup error.
 *         Any non-NULL output transfers ownership to the caller, including failure.
 */
__EXTERN oserr_t
BcmPciHostCreate(
    _In_  const struct FdtPciHost* firmware,
    _Out_ PciHost_t**             hostOut);

/**
 * @brief Set up a controller and make configuration access available once connected.
 *
 * @param bus Host with its main registers already mapped and acquired. Operations
 *            and OpContext must be NULL. Device drivers remain blocked after setup.
 * @param controller Receives the host state. Keep it available until BcmPciDestroy
 *                   succeeds.
 * @param firmware Settings and resources to use. Its referenced device-tree data
 *                 must remain mapped and unchanged while the host is in use.
 * @return OS_EOK when the connection is active, OS_ENOTCONNECTED when the link
 *         did not come up, or an error for invalid inputs, unsupported settings,
 *         failed allocation or hardware setup.
 *         Hardware setup failures call the chip's Stop function before returning.
 *         Failed cleanup keeps OpContext installed. Keep controller and firmware
 *         alive and retry BcmPciDestroy before reinitializing or releasing registers.
 */
__EXTERN oserr_t
BcmPciInitialize(
    _InOut_ PciHost_t*               bus,
    _Out_   struct BcmPciHost*       controller,
    _In_    const struct FdtPciHost* firmware);

/**
 * @brief Stop the controller and remove its configuration-access callbacks.
 *
 * @param bus Host to stop. All callers must finish using it before this call.
 * @param controller State previously attached to bus by BcmPciInitialize.
 *                   The caller releases the main register mapping after success.
 *                   NULL arguments or a controller not attached to bus are ignored.
 * @return OS_EOK after cleanup, or an error preserving unfinished state for retry.
 */
__EXTERN oserr_t
BcmPciDestroy(
    _InOut_ PciHost_t*         bus,
    _InOut_ struct BcmPciHost* controller);

/**
 * @brief Find the PCI address a device can use to access a buffer in system memory.
 *
 * Direct memory access (DMA) lets devices read or write memory themselves.
 * The entire buffer must fit one firmware address range identified as RAM.
 * Inbound setup must have completed; configuration access alone is insufficient.
 *
 * @param controller Initialized host with an active connection.
 * @param physical CPU physical address of the buffer's first byte.
 * @param length Buffer size in bytes, greater than zero.
 * @param address Receives the PCI bus address on success.
 * @return OS_EOK on success, OS_EINVALPARAMS for invalid inputs or an unready
 *         controller, or OS_ENOENT if no declared RAM range contains the buffer.
 */
__EXTERN oserr_t
BcmPciDmaAddress(
    _In_  const struct BcmPciHost* controller,
    _In_  uint64_t                 physical,
    _In_  uint64_t                 length,
    _Out_ uint64_t*                address);

/**
 * @brief Sleep while hardware completes an operation.
 *
 * @param milliseconds Nonnegative sleep duration. This does not check hardware status.
 *                     Sleep errors are logged and do not fail the caller.
 */
__EXTERN void
BcmPciDelay(
    _In_ long milliseconds);

/**
 * @brief Write one controller register and log a failed write.
 * Callers do not need to log the failure again. They add a log line only
 * when they know more than the register, the value and the status.
 *
 * @param bus Host whose registers are mapped.
 * @param reg Byte offset of the register.
 * @param value Value to write.
 * @param width Access width in bytes: 1, 2 or 4.
 * @return OS_EOK, or the error from DeviceIoWrite.
 */
__EXTERN oserr_t
BcmPciWrite(
    _In_ PciHost_t* bus,
    _In_ size_t     reg,
    _In_ size_t     value,
    _In_ size_t     width);

/**
 * @brief Read a 32-bit controller register, clear selected bits, and set new bits.
 *
 * @param bus Host whose registers are mapped.
 * @param reg Byte offset of the register.
 * @param mask Bits to clear from the old value before applying value.
 * @param value Bits to set; these may also include bits outside mask.
 * @return Result of writing (old value & ~mask) | value to the register.
 */
__EXTERN oserr_t
BcmPciUpdate(
    _In_ PciHost_t* bus,
    _In_ size_t     reg,
    _In_ uint32_t   mask,
    _In_ uint32_t   value);

/**
 * @brief Check that the controller is the CPU end of an active PCI Express connection.
 *
 * @param bus Host whose status register should be read.
 * @return 1 if the controller is a root port (the CPU end) and both the electrical
 *         connection and data transfer are ready, otherwise 0.
 */
__EXTERN int
BcmPciLinkUp(
    _In_ PciHost_t* bus);

/**
 * @brief Make a physical register range accessible to this service.
 *
 * @param io Initially zeroed slot. Receives the registration even if mapping fails.
 * @param acquired Initially zero. Set when mapping succeeds. Keep both slots
 *                 until DmIoRelease completes, including on failure.
 * @param base CPU physical address of the first register byte.
 * @param length Size in bytes; the entire range must fit this build's address size.
 * @return OS_EOK on success, OS_ENOTSUPPORTED for an empty or out-of-range
 *         region, or an error from creating or acquiring the mapping. The caller
 *         owns any registration left in io after failure.
 */
__EXTERN oserr_t
BcmPciMapRegisters(
    _Out_ DeviceIo_t* io,
    _Out_ int*        acquired,
    _In_  uint64_t    base,
    _In_  uint64_t    length);

/**
 * @brief Run resistor calibration and check for completion with a limited wait.
 *
 * RESCAL is the hardware block that calibrates the electrical interface's
 * resistors. Check it up to ten times, with a 1 ms pause between checks.
 *
 * @param controller Keeps unfinished calibration cleanup until BcmPciDestroy succeeds.
 *                   Calibration slots must be empty before starting.
 * @param dependencies Firmware description of the calibration registers. If
 *                     ResetLength is zero, return success without doing anything.
 * @param reuseCompleted Nonzero to keep an already completed result. Pi 5 ports
 *                       share calibration, so restarting it can affect another port.
 * @return OS_EOK if calibration completes, is reused, or is absent; otherwise
 *         a mapping, register-write, timeout or cleanup error. Keep any unfinished
 *         mapping or clear operation in controller for teardown.
 */
__EXTERN oserr_t
BcmPciRescal(
    _In_ struct BcmPciHost*               controller,
    _In_ const struct FdtPciDependencies* dependencies,
    _In_ int                             reuseCompleted);

#endif
