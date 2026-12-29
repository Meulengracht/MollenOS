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
 * SDHCI engine, the controller state and its setup and teardown
 * (controller.c). The design of the engine is described here, and the other
 * headers of the engine point to this description.
 *
 * The engine is the same on every bus. What differs between hosts is split
 * in two tables:
 * - SDHCIVariant_t (variant.h), the controller variant: quirks of the SDHCI
 *   controller hardware itself. How registers are accessed, the delay after
 *   a write, how capability bits are decoded and corrected, what to restore
 *   after a reset, what to change when the bus settings change, whether the
 *   controller has a second register range of its own (a "cfg" block), and
 *   whether the controller's bus to memory carries 64-bit addresses.
 *   variants/standard.c, variants/bcm2711.c and variants/bcm2712.c are
 *   variants.
 * - SDHCIBoard_t (board.h), the board hooks: what whoever knows the bus and
 *   the board supplies. Which register windows and which interrupt source to
 *   use, the controller's input clock, the signaling voltage and its switch
 *   to 1.8 V, the card supply, and the board values (SDHCIBoardValues_t):
 *   wired data lines, removable or not, a card clock limit, how the card is
 *   detected, and which fast timings and voltage switch the board allows.
 *   pci.c holds the board hooks of a PCI host and platform.c those of a
 *   device tree host.
 * The engine applies the board values after the variant has corrected the
 * capabilities and the board hooks have chosen the signaling voltage. The
 * engine never accesses the mapped registers directly.
 * Every access goes through the variant's read and write hooks (access.h).
 * The one exception is the fast interrupt handler (interrupt.c). It does not
 * use the hooks. It reads the 32-bit signal enable and interrupt status
 * registers and writes the interrupt status register through the interrupt
 * function table, a form every variant supports (see SDHCI_INTERRUPT_STATUS
 * in registers.h).
 *
 * The parts of the engine, each with its own header:
 * - controller.c: the order of setup and teardown, and the host operations
 *   that the card layer calls (SDHostOperations_t in ddk/sd/host.h).
 * - access.c: register access through the variant hooks.
 * - capabilities.c: what the host can do and the limits for the card layer.
 * - bus.c: card clock, power, the signaling voltage and its switch to
 *   1.8 V, bus settings, the data line levels, the full reset and the line
 *   reset.
 * - dma.c: the DMA context and the two DMA allocations.
 * - interrupt.c: the interrupt, the fast handler and polled status.
 * - event.c: host events for the card layer, and card detect.
 * - worker.c: the controller's worker and scheduled work.
 * - request.c: one request at a time, and the recovery decisions after a
 *   failed command. diagnostics.c logs the failure, and tuning.c holds the
 *   register steps of a tuning request (CMD21 for MMC HS200, CMD19 for the
 *   SD UHS timings that tune).
 * - adma.c: the ADMA2 descriptor table.
 *
 * Who sets up and who tears down each part:
 * - The controller itself: SDHCIControllerPrepare and SDHCIControllerStart,
 *   then SDHCIControllerDestroy, all called by main.c.
 * - The interrupt: SDHCIControllerStart registers it (SDHCIInterruptSetup)
 *   before DeviceStart. SDHCIControllerDestroy releases it
 *   (SDHCIInterruptDestroy) after the full reset that stops the host and
 *   before the DMA memory is freed.
 * - The worker: main.c initializes it (SDHCIWorkerInitialize) before
 *   SDHCIControllerPrepare, starts it (SDHCIWorkerStart) after
 *   SDHCIControllerStart and stops it (SDHCIWorkerStop) before
 *   SDHCIControllerDestroy.
 * - Card detect: SDHCIInterruptSetup turns it on (SDHCICardDetectSetup) after
 *   the status bits are enabled and before interrupt delivery is. The worker
 *   turns it off when its loop ends (SDHCIEventStop). The two calls cannot
 *   sit at one level without changing the order of the register writes: the
 *   setup must come before DeviceInterruptEnable and DeviceStart, and the
 *   stop must come after the last worker step.
 *
 * Threading: the functions declared in controller.h, access.h, bus.h,
 * capabilities.h and dma.h, and the variant and board hooks they call, run
 * on one thread at a time for each controller. That thread is the
 * controller's worker, with one exception. Setup and teardown run on the
 * module job that registers or tears the device down (main.c __StartDevice
 * and __RunTeardown), and they run only while no worker loop runs for the
 * controller:
 * - SDHCIControllerPrepare and SDHCIControllerStart run before
 *   SDHCIWorkerStart.
 * - SDHCIControllerDestroy runs after SDHCIWorkerStop has finished.
 * The hooks those calls use run on that job too. This is safe because no
 * worker step can run at the same time. None of the functions may be called
 * from the fast interrupt handler. Functions that any job may call are
 * listed as such in worker.h and interrupt.h.
 */

#ifndef __SDHCI_CONTROLLER_H__
#define __SDHCI_CONTROLLER_H__

#include <ddk/devices/device.h>
#include <ddk/io.h>
#include <os/osdefs.h>
#include <ddk/sd/host.h>
#include "board.h"
#include "bus.h"
#include "dma.h"
#include "event.h"
#include "interrupt.h"
#include "request.h"
#include "types.h"
#include "variant.h"
#include "worker.h"

// Bits for SDHCIController_t.Stages. All bits but CONFIGURED stand for
// something that teardown must undo. Setup sets such a bit as soon as there
// is something to undo, and teardown clears it once it has undone it. So a
// teardown that fails half way can be called again, and it continues where
// it stopped. CONFIGURED says that the host takes work: prepare sets it as
// its last step, and teardown clears it as its first.
// DevicePrepare succeeded. Teardown calls DeviceStop.
#define SDHCI_STAGE_PREPARED         0x01U
// The register window is acquired. Teardown releases it.
#define SDHCI_STAGE_REGISTERS        0x02U
// SDHCIControllerPrepare finished: the host is reset, DMA memory is allocated
// and Host is filled in. The host takes work.
#define SDHCI_STAGE_CONFIGURED       0x04U
// DeviceStart succeeded, so the host may access memory as a bus master.
// Teardown clears it once a full reset has stopped the DMA engine. DMA memory
// may be released only while this bit is clear.
#define SDHCI_STAGE_STARTED          0x08U
// SDHCIInterruptSetup started. Teardown calls DeviceInterruptDestroy, which
// is safe for an object whose allocation failed half way.
#define SDHCI_STAGE_INTERRUPT        0x20U
// The board's SetCardPower hook was called, so the platform card supply
// may be on. bus.c sets it before the call, because a call that fails may
// still have switched the supply. Teardown switches it off before
// DeviceStop. A host whose supply was never switched sends no platform
// request at teardown.
#define SDHCI_STAGE_CARD_SUPPLY      0x40U
// The variant's config register window is acquired. Teardown releases it.
#define SDHCI_STAGE_CONFIG_REGISTERS 0x80U

/**
 * Whether the controller takes work. event.c is the only place that changes
 * it (SDHCIEventMarkFailed and SDHCIEventMarkWorking) or reads it
 * (SDHCIEventHostFailed).
 */
enum SDHCIHealth {
    // The host takes requests and bus changes. A zeroed controller starts
    // here, and every successful full reset returns here.
    SDHCIHealthWorking,
    // A full reset or its restore failed, the interrupt fence at the end of a
    // request failed, or the line reset could not prove that the DMA engine
    // stopped. The host may still access memory, so it takes no work and
    // keeps its DMA memory until a full reset succeeds.
    SDHCIHealthFailed
};

/**
 * @brief State of one SDHCI controller and its slot.
 *
 * The caller zeroes the structure and sets BoardContext before
 * SDHCIControllerPrepare. Host is filled in by a successful prepare and
 * points back at the controller through Host.Context.
 *
 * Bus belongs to bus.c, Dma to dma.c, Interrupt, Worker and Request to
 * interrupt.c, worker.c and request.c, Events and CardDetect to event.c.
 * Teardown releases the interrupt object after the full reset that quiesces
 * the host and before the DMA memory.
 */
struct SDHCIController {
    Device_t*                 Device;
    const SDHCIVariant_t*     Variant;
    // Private state of the variant, allocated by the engine. Not used by the
    // engine itself.
    void*                     VariantContext;
    const SDHCIBoard_t*       Board;
    // Private state of the board hooks, set by the caller. Not used by the
    // engine.
    void*                     BoardContext;
    // Register window of the host, chosen by SDHCIBoard_t.SelectRegisters.
    DeviceIo_t                Registers;
    // Config register window of the variant, chosen by
    // SDHCIBoard_t.SelectConfigRegisters. Only set up for a variant with
    // SDHCI_VARIANT_CONFIG_REGISTERS, and only the variant accesses it.
    DeviceIo_t                ConfigRegisters;
    SDHCIRawCapabilities_t    RawCapabilities;
    SDHCICapabilities_t       Capabilities;
    // Board values from SDHCIBoard_t.DescribeBoard.
    SDHCIBoardValues_t        BoardValues;
    // The host as the card layer sees it. Limits holds the effective limits.
    SDHost_t                  Host;
    SDHCIDma_t                Dma;
    SDHCIBus_t                Bus;
    SDHCIInterrupt_t          Interrupt;
    SDHCIWorker_t             Worker;
    SDHCIRequestState_t       Request;
    SDHCIEvents_t             Events;
    SDHCICardDetect_t         CardDetect;
    // SDHCI_STAGE_* bits.
    uint32_t                  Stages;
    // Changed and read only through event.c, see enum SDHCIHealth.
    enum SDHCIHealth          Health;
};

/**
 * @brief Set up the controller up to the point where the device may start.
 *
 * Runs steps 1 to 3 of the numbered "SD card initialization" sequence in
 * docs/sdhci-driver-design.md, apart from the interrupt: variant state,
 * DevicePrepare, register mapping (and the config register window for a
 * variant that needs one), version and capability checks with the input
 * clock, the signaling voltage and then the board values, full reset, DMA
 * context, ADMA table and control buffer. Then call SDHCIControllerStart,
 * which registers the interrupt and starts the device.
 *
 * @param controller Zeroed controller, with BoardContext set when the board
 *                   hooks need one. A controller that was destroyed must be
 *                   zeroed again, see SDHCIControllerDestroy.
 * @param device Device to drive. Must stay valid until teardown is done.
 * @param variant Controller variant of this host. Must stay valid as well.
 * @param board Board hooks of this host. Must stay valid as well.
 * @return OS_EOK when the host is configured.
 *         OS_EBUSY when the controller is not zeroed.
 *         OS_EINVALPARAMS for a NULL argument or a missing hook.
 *         OS_EOOM when the variant state cannot be allocated.
 *         OS_ENOTSUPPORTED for a host the driver cannot run, such as one
 *         without ADMA2.
 *         OS_ETIMEOUT when the reset did not finish. The controller is then
 *         marked failed.
 *         Otherwise the error of the failing step. Every failure is logged.
 *         After any failure, call SDHCIControllerDestroy to release what was
 *         set up.
 */
__EXTERN oserr_t
SDHCIControllerPrepare(
    _In_ SDHCIController_t*    controller,
    _In_ Device_t*             device,
    _In_ const SDHCIVariant_t* variant,
    _In_ const SDHCIBoard_t*   board);

/**
 * @brief Register the interrupt, then let the device access memory.
 *
 * Order: SDHCIInterruptSetup (interrupt.h), which also turns card detect on,
 * then DeviceStart, which enables bus mastering on PCI. The interrupt is
 * registered while the host still cannot access memory, as the "SD card
 * initialization" sequence of docs/sdhci-driver-design.md asks. Call it only
 * after a successful SDHCIControllerPrepare, and with the worker initialized
 * (SDHCIWorkerInitialize), because card detect can schedule work here.
 *
 * @param controller Prepared controller.
 * @param eventDescriptor Event descriptor the fast handler signals. The caller
 *                        creates it and adds it to the module's I/O set. It
 *                        must stay open until SDHCIControllerDestroy
 *                        succeeds.
 * @return OS_EOK, OS_EINVALPARAMS when the controller is not prepared or is
 *         already started, OS_EDEVFAULT when it has failed, the error of
 *         SDHCIInterruptSetup, or the error from DeviceSetStage. Every
 *         failure but OS_EINVALPARAMS is logged. After a failure, call
 *         SDHCIControllerDestroy.
 */
__EXTERN oserr_t
SDHCIControllerStart(
    _In_ SDHCIController_t* controller,
    _In_ int                eventDescriptor);

/**
 * @brief Release everything setup created, in reverse order.
 *
 * Order: reset the host if it was started (this stops its DMA engine),
 * switch the platform card supply off if card setup switched it (a failure is
 * logged and not retried, because DeviceStop releases the supply too),
 * destroy the interrupt object, free the control buffer and the descriptor
 * table, close the DMA context, release the config register window and then
 * the register window, DeviceStop, then free the variant state.
 * Stop the worker loop (SDHCIWorkerStop) before calling it. A failing step
 * stops the teardown and returns its error. Calling again continues with the
 * steps that are left and does not repeat finished ones.
 *
 * A destroyed controller cannot be prepared again as it is. Device and most
 * other members keep their values, so SDHCIControllerPrepare refuses it with
 * OS_EBUSY. Zero the structure before it is prepared again.
 *
 * @param controller Controller in any state left by prepare or start.
 * @return OS_EOK when nothing is left. OS_ETIMEOUT when the host could not be
 *         reset, in which case all DMA memory is kept. Otherwise the error of
 *         the failing release.
 */
__EXTERN oserr_t
SDHCIControllerDestroy(
    _In_ SDHCIController_t* controller);

#endif //!__SDHCI_CONTROLLER_H__
