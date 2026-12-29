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
 * SDHCI engine, the controller variant table (SDHCIVariant_t): the quirks of
 * the SDHCI controller hardware itself, and the capability values that the
 * variant decodes for the engine. variants/standard.c, variants/bcm2711.c and
 * variants/bcm2712.c are variants. The other hook table, for what the bus and
 * the board supply, is in board.h. controller.h describes how the two tables
 * work together and the threading rule for their hooks.
 */

#ifndef __SDHCI_VARIANT_H__
#define __SDHCI_VARIANT_H__

#include <os/osdefs.h>
#include <ddk/sd/host.h>
#include "types.h"

// Bits for SDHCIVariant_t.Flags.
// The controller's bus to memory has been verified to carry 64-bit ADMA2
// addresses. This flag is the only thing that decides between the two table
// formats on a host that reports 64-bit support (SDHCI_DMA_ENGINE_ADMA2_64).
// Without it the engine uses the 32-bit format. A variant reports the DMA
// engine as the host register says, and does not lower it.
#define SDHCI_VARIANT_ADMA2_64         0x1U
// The controller has a second register range of its own, outside the
// standard map, such as the "cfg" block of a BRCMSTB host. The engine asks
// the board hooks for it (SDHCIBoard_t.SelectConfigRegisters in board.h),
// maps it into SDHCIController_t.ConfigRegisters and releases it at teardown.
// Setup fails when the board hooks cannot name one.
#define SDHCI_VARIANT_CONFIG_REGISTERS 0x2U
// The controller can sample with the device's strobe, and its ConfigureBus
// hook turns that on for SDBusTimingMmcHs400Es and off for every other
// timing. The standard capability registers have no bit for MMC HS400, so
// only the variant can say this. Without the flag the engine never lists
// HS400 with enhanced strobe (see SDHCICapabilitiesDeriveLimits).
#define SDHCI_VARIANT_ENHANCED_STROBE  0x4U

// Smallest register window the engine accepts. The standard register map
// ends with the 16-bit host version register (SDHCI_HOST_VERSION).
#define SDHCI_REGISTER_WINDOW_SIZE     0x100U

/**
 * @brief The register values that describe what a host supports, as read.
 *
 * Read once during SDHCIControllerPrepare and kept for diagnostics. The
 * engine never uses these values directly, only the result of
 * SDHCIVariant_t.InterpretCapabilities.
 */
typedef struct SDHCIRawCapabilities {
    // Host controller version register (SDHCI_HOST_VERSION).
    uint16_t Version;
    // Capabilities, low word (SDHCI_CAPABILITIES).
    uint32_t Capabilities;
    // Capabilities, high word (SDHCI_CAPABILITIES1). Zero before version 3,
    // where the register does not exist and is not read.
    uint32_t Capabilities1;
} SDHCIRawCapabilities_t;

/**
 * The DMA engine of a host, as the capability register reports it.
 */
enum SDHCIDmaEngineType {
    // No ADMA2 engine. The engine refuses such a host.
    SDHCI_DMA_ENGINE_UNKNOWN,
    // The host has an ADMA2 engine.
    SDHCI_DMA_ENGINE_ADMA2,
    // The host supports the 12-byte, 64-bit ADMA2 table format of the
    // version 3 programming model. Whether the engine uses it also depends
    // on SDHCI_VARIANT_ADMA2_64.
    SDHCI_DMA_ENGINE_ADMA2_64
};

/**
 * @brief What the host can do, after the variant has read and corrected the
 * capability registers and the engine has applied the board values.
 *
 * The variant fills this in with InterpretCapabilities. The engine then
 * applies the input clock, the board values and the signaling voltage from
 * the board hooks, rejects hosts it cannot run and derives SDHostLimits_t
 * from it, together with what the engine itself implements
 * (capabilities.h).
 */
typedef struct SDHCICapabilities {
    // Specification version, SDHCI_SPEC_* (host version bits 7:0).
    uint8_t  SpecVersion;
    // Base clock in Hz. Zero when the host does not report it. The engine then
    // uses the input clock from the board hooks (SDHCIBoard_t.GetInputClock).
    uint32_t BaseClockHz;
    // Upper and lower limits for the card clock in Hz set by the board or the
    // variant, for example a firmware max-frequency or the BCM2711 200 kHz
    // minimum. UINT32_MAX and zero mean no limit.
    uint32_t MaximumClockHz;
    uint32_t MinimumClockHz;
    // Largest block size in bytes: 512, 1024 or 2048.
    uint32_t MaximumBlockSize;
    // SD_HOST_BUS_WIDTH_* bits the slot is wired for.
    uint32_t BusWidths;
    // SDHCI_CAPS_VOLTAGE_* bits for the card supply voltages the host can
    // select in the power control register. They say nothing about the
    // voltage the lines signal at (Signal).
    uint32_t Voltages;
    // SD_HOST_FLAG_* bits for SDHostLimits_t.Flags.
    uint32_t HostFlags;
    // SD_HOST_TIMING_* bits for SDHostLimits_t.Timings: the bus timings the
    // host supports. The engine adds SD_HOST_TIMING_DEFAULT. It removes
    // SD_HOST_TIMING_MMC_HS200 when the board does not allow it or the slot
    // does not signal at 1.8 V. SD_HOST_TIMING_SD_SDR50, _SD_SDR104 and
    // _SD_DDR50 are the host's UHS-I bus speed modes. The engine keeps them,
    // and adds SDR12 and SDR25, only on a slot that lists both signaling
    // voltages. SD_HOST_TIMING_MMC_HS400_ES is never set here. The engine
    // decides it on its own when it derives the limits (see
    // SDHCICapabilitiesDeriveLimits).
    uint32_t Timings;
    // The host must tune its sampling point at SD SDR50 too (Use Tuning for
    // SDR50 in the capability register). The engine then lists SDR50 in
    // SDHostLimits_t.TuningTimings.
    bool     Sdr50NeedsTuning;
    // The host asks to be tuned again with its re-tuning event
    // (SDHCI_INT_RETUNING): a host of version 3.00 or later in re-tuning
    // mode 2 or 3. The engine then watches that event after each tuning
    // that succeeded (interrupt.h). A host in mode 1 asks with its timer
    // instead, which the engine does not implement.
    bool     RetuneInterrupt;
    // Voltage the slot's lines signal at from card power on. Not set by the
    // variant. The engine asks the board hooks for it
    // (SDHCICapabilitiesSelectSignal) and publishes it in
    // SDHostLimits_t.SignalVoltages, together with 1.8 V on a slot whose
    // lines an SD card may switch.
    enum SDBusSignal Signal;
    // Highest device address the bus between host and memory can carry
    // (inclusive). UINT64_MAX when only the ADMA2 format limits it.
    uint64_t DmaAddressLimit;
    // The type of DMA engine the host has.
    enum SDHCIDmaEngineType DmaEngine;
} SDHCICapabilities_t;

/**
 * @brief Hooks and facts of one SDHCI controller variant.
 *
 * A variant describes the controller hardware only, never the board it sits
 * on. Every hook is required. A variant with nothing to do for WriteDelayUs,
 * RestoreConfiguration or ConfigureBus uses the standard variant's hook for
 * it (variants/standard.h), so no empty hook is written twice. That takes
 * less code than allowing NULL, which every caller would have to check.
 * Hooks are called on the worker thread, or on the setup or teardown job
 * while no worker loop runs (see Threading at the top of controller.h). The
 * variant finds its own state in SDHCIController_t.VariantContext, which the
 * engine allocates with ContextSize zeroed bytes during
 * SDHCIControllerPrepare. Zero bytes must be the variant's starting state.
 */
typedef struct SDHCIVariant {
    // Short name used in log lines, for example "standard".
    const char* Name;
    // SDHCI_VARIANT_* bits.
    uint32_t    Flags;
    // Bytes of private state the variant needs. Zero for none.
    size_t      ContextSize;
    // Smallest host register window the variant can work with, in bytes. At
    // least SDHCI_REGISTER_WINDOW_SIZE. A controller with registers beyond
    // the standard map, such as a command queueing block, asks for more. The
    // engine refuses a smaller window before the first register access.
    size_t      RegisterWindowSize;
    // Smallest config register window the variant can work with, in bytes.
    // Only used with SDHCI_VARIANT_CONFIG_REGISTERS, zero otherwise.
    size_t      ConfigWindowSize;

    /**
     * @brief Read a register of the given width at its natural offset.
     *
     * The width is part of the access contract (see registers.h). A host that
     * only accepts 32-bit accesses reads the word holding the register and
     * extracts it. Reads must not have side effects beyond those of the
     * register itself.
     */
    uint8_t  (*Read8)(_In_ SDHCIController_t* controller, _In_ uint32_t offset);
    uint16_t (*Read16)(_In_ SDHCIController_t* controller, _In_ uint32_t offset);
    uint32_t (*Read32)(_In_ SDHCIController_t* controller, _In_ uint32_t offset);

    /**
     * @brief Write a register of the given width at its natural offset.
     *
     * A host that needs a delay after each write at low card clock rates (see
     * WriteDelayUs) waits inside this hook, before it returns.
     *
     * @return OS_EOK, or the error from the bus access.
     */
    oserr_t (*Write8)(_In_ SDHCIController_t* controller, _In_ uint32_t offset, _In_ uint8_t value);
    oserr_t (*Write16)(_In_ SDHCIController_t* controller, _In_ uint32_t offset, _In_ uint16_t value);
    oserr_t (*Write32)(_In_ SDHCIController_t* controller, _In_ uint32_t offset, _In_ uint32_t value);

    /**
     * @brief Report the delay the write hooks apply after each register write.
     *
     * While this is nonzero, the fast interrupt handler cannot write registers
     * safely, so the engine keeps interrupt signals off and completes commands
     * by polling. The standard variant always returns zero.
     *
     * @param controller Controller to query.
     * @param cardClockHz Card clock in Hz. Zero means the clock is stopped.
     * @return Delay in microseconds.
     */
    uint32_t (*WriteDelayUs)(
        _In_ SDHCIController_t* controller,
        _In_ uint32_t           cardClockHz);

    /**
     * @brief Decode the capability registers and apply the variant's
     * corrections.
     *
     * Decodes the fields by host version, then corrects what this controller
     * reports wrongly or cannot do, such as clock limits or DMA formats.
     * Board values (wiring, removable, a board clock limit, card detect) are
     * not set here. The engine applies them from the board hooks afterwards.
     * Rejects a version and capability combination it cannot interpret.
     *
     * @param controller Controller being set up.
     * @param raw Register values as read.
     * @param capabilitiesOut Receives the result. The engine zeroes it first.
     * @return OS_EOK, or OS_ENOTSUPPORTED for an unknown or inconsistent
     *         combination. The hook logs the reason.
     */
    oserr_t (*InterpretCapabilities)(
        _In_  SDHCIController_t*            controller,
        _In_  const SDHCIRawCapabilities_t* raw,
        _Out_ SDHCICapabilities_t*          capabilitiesOut);

    /**
     * @brief Restore variant configuration after a full software reset.
     *
     * Called after the reset bit has cleared and before the engine restores
     * the interrupt enables and bus settings. The standard variant has
     * nothing to restore.
     *
     * @param controller Controller that was reset.
     * @return OS_EOK, or an error that marks the controller failed. The hook
     *         logs the reason.
     */
    oserr_t (*RestoreConfiguration)(
        _In_ SDHCIController_t* controller);

    /**
     * @brief Apply what the variant needs for new bus settings.
     *
     * Called each time the engine applies bus settings, both from
     * SDHCIBusSet and when a full reset restores them. The card clock is
     * stopped at this point, and power, bus width and timing are already
     * written. The new card clock is started after the hook returns, and
     * only when the settings ask for one. This is where Linux calls a host's
     * set_clock hook. The standard variant has nothing to do.
     *
     * @param controller Controller whose bus changes.
     * @param settings Settings being applied. They were checked against the
     *                 host limits.
     * @return OS_EOK, or an error that fails the bus change. The hook logs
     *         the reason.
     */
    oserr_t (*ConfigureBus)(
        _In_ SDHCIController_t*     controller,
        _In_ const SDBusSettings_t* settings);
} SDHCIVariant_t;

#endif //!__SDHCI_VARIANT_H__
