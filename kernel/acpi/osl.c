/* MollenOS
 *
 * Copyright 2018, Philip Meulengracht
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
 *
 * MollenOS MCore - ACPI(CA) System Interface (OSL)
 *  - Implementation for setting correct osl and osc settings. 
 */
#define __MODULE "ACPI"
#define __TRACE

#include <acpiinterface.h>
#include <assert.h>
#include <debug.h>

/**
 * _OSC (Operating System Capabilities):
 * The OS calls _OSC to tell the firmware which ACPI features it handles. The
 * firmware may then change the tables and methods it exposes. _OSC takes four
 * arguments:
 *   Arg0: UUID of the _OSC kind. The platform-wide kind lives on \_SB.
 *   Arg1: Revision of that _OSC kind.
 *   Arg2: Number of 32-bit values (DWORDs) in Arg3.
 *   Arg3: Buffer of DWORDs. DWORD 1 holds the query flag, and the firmware
 *         returns status bits in it. DWORD 2 holds the support bits.
 * The firmware returns a buffer with the same layout. In it, the firmware keeps
 * the support bits it accepts and clears the others.
 */
#define ACPI_OSC_QUERY_INDEX                0
#define ACPI_OSC_SUPPORT_INDEX              1
#define ACPI_OSC_PLATFORM_DWORD_COUNT       2
#define ACPI_OSC_PLATFORM_REVISION          1

// DWORD 1 bits. The query flag is sent by the OS, the rest are returned by the firmware.
#define ACPI_OSC_QUERY_ENABLE               0x00000001  // Query only, nothing is agreed.
#define ACPI_OSC_REQUEST_ERROR              0x00000002  // The firmware could not handle the call.
#define ACPI_OSC_INVALID_UUID               0x00000004  // The firmware does not know the UUID.
#define ACPI_OSC_INVALID_REVISION           0x00000008  // The firmware does not know the revision.
#define ACPI_OSC_CAPABILITIES_MASKED        0x00000010  // The firmware cleared some support bits.
#define ACPI_OSC_ERROR_MASK                 (ACPI_OSC_REQUEST_ERROR | ACPI_OSC_INVALID_UUID | \
                                             ACPI_OSC_INVALID_REVISION | ACPI_OSC_CAPABILITIES_MASKED)

/**
 * Platform-wide _OSC support bits (DWORD 2):
 * Each bit tells the firmware that the OS handles one ACPI feature. Firmware may
 * hide methods, change tables or hand work over to the OS based on these bits.
 * Report a bit (add it to ACPI_OSC_SB_SUPPORTED) only after the work listed under
 * "Required" is done, and check that the firmware accepted the bit before using
 * the feature.
 *
 * Bit values are from the ACPI specification, section 6.2.11.2 (Platform-Wide
 * OSPM Capabilities). Bits that are not listed are not covered here.
 */

/* Bit 0: Processor Aggregator Device (ACPI000C).
 * Firmware: can ask the OS, through _PUR, to stop using a number of processors.
 *   It does this to lower power use or heat.
 * Required: handle Notify(0x80) on the ACPI000C device, evaluate _PUR, idle the
 *   requested number of processors and report the result with _OST. */
#define ACPI_OSC_SB_PAD                     0x00000001

/* Bit 1: _PPC change reporting through _OST.
 * Firmware: limits the processor performance states (P-states) through _PPC and
 *   expects the OS to confirm each new limit with _OST.
 * Required: P-state support (_PSS, _PCT, _PPC) that re-reads _PPC on Notify(0x80)
 *   for a processor and confirms the new limit with _OST. */
#define ACPI_OSC_SB_PPC_OST                 0x00000002

/* Bit 2: _PR3 (D3cold).
 * Firmware: describes, through _PR3, the power resources a device needs while in
 *   D3hot. When the OS turns those off, the device is fully powered off (D3cold).
 * Required: device power management that moves devices between D0, D3hot and
 *   D3cold, and turns power resources on and off with _ON, _OFF and _STA. */
#define ACPI_OSC_SB_PR3                     0x00000004

/* Bit 3: Device insert and eject reporting through _OST.
 * Firmware: waits for the OS to report, through _OST, whether a device insert
 *   or eject request was handled.
 * Required: handle Device Check, Bus Check and Eject Request (Notify 0x00, 0x01
 *   and 0x03), rescan or remove the device, evaluate _EJ0 when ejecting and
 *   report the result with _OST. */
#define ACPI_OSC_SB_HOTPLUG_OST             0x00000008

/* Bit 4: APEI (ACPI Platform Error Interfaces).
 * Firmware: reports hardware errors (memory, PCIe, processor) to the OS through
 *   the HEST table and its GHES error sources, instead of only handling them
 *   itself.
 * Required: parse HEST, read and acknowledge GHES error records when the error
 *   source signals (polled, SCI, interrupt or NMI), and log or act on them. */
#define ACPI_OSC_SB_APEI                    0x00000010

/* Bit 5: CPPC (Collaborative Processor Performance Control).
 * Firmware: describes processor performance controls with _CPC, either instead
 *   of or next to the P-state methods (_PSS). Some firmware only exposes _CPC
 *   when this bit is accepted.
 * Required: a CPPC driver that reads the _CPC registers and requests processor
 *   performance levels through them. */
#define ACPI_OSC_SB_CPPC                    0x00000020

/* Bit 6: CPPC revision 2.
 * Firmware: may describe _CPC with the revision 2 layout.
 * Required: CPPC support (bit 5) that handles the revision 2 _CPC layout. */
#define ACPI_OSC_SB_CPPC_REVISION2          0x00000040

/* Bit 7: Platform-coordinated low power idle (LPI).
 * Firmware: describes processor and cluster idle states through _LPI, and
 *   decides itself when a cluster as a whole goes idle.
 * Required: parse _LPI on processors and processor containers, and enter the
 *   states through the entry method _LPI describes (PSCI CPU_SUSPEND on
 *   AArch64). AArch64 ACPI has no _CST, so _LPI is its only idle description. */
#define ACPI_OSC_SB_PLATFORM_LPI            0x00000080

/* Bit 8: OS-initiated low power idle (LPI).
 * Firmware: expects the OS to decide when a cluster as a whole may go idle.
 * Required: _LPI support (bit 7), plus tracking of which processors in each
 *   cluster are idle. On AArch64, PSCI must also be switched to OS-initiated
 *   mode. */
#define ACPI_OSC_SB_OS_LPI                  0x00000100

/* Bit 9: Fast thermal sampling.
 * Firmware: may provide _TFP for thermal zones that must be read more often
 *   than _TSP allows.
 * Required: thermal zone support (_TMP and trip points) that reads the zone at
 *   the period _TFP gives. */
#define ACPI_OSC_SB_FAST_THERMAL_SAMPLING   0x00000200

/* Bit 10: More than 16 P-states.
 * Firmware: may list more than 16 performance states in _PSS.
 * Required: P-state support (_PSS, _PCT, _PPC) without a 16-state limit. */
#define ACPI_OSC_SB_OVER_16_PSTATES         0x00000400

/* Bit 11: Generic Event Device (ACPI0013).
 * Firmware: may signal events through the interrupts of a GED device instead
 *   of general-purpose events (GPEs). QEMU virt on AArch64 does this for the
 *   power button.
 * Required: a GED driver that installs a handler for each interrupt in the
 *   device's _CRS and evaluates _EVT with the interrupt number. */
#define ACPI_OSC_SB_GED                     0x00000800

/* Bit 12: Different highest performance per processor.
 * Firmware: may report a different highest performance level for each
 *   processor in _CPC, and sends Notify(0x85) when it changes.
 * Required: CPPC support (bit 5) that keeps the highest performance level per
 *   processor and re-reads it on Notify(0x85). */
#define ACPI_OSC_SB_CPPC_DIVERSE_HIGHEST    0x00001000

/* Bit 13: ResourceSource in interrupt descriptors.
 * Firmware: may describe device interrupts that go through a second interrupt
 *   controller, by naming that controller in the ResourceSource field of
 *   Extended Interrupt descriptors.
 * Required: interrupt routing that looks up the named controller in the ACPI
 *   namespace and routes the interrupt through it, instead of treating the
 *   interrupt number as a GSI (global system interrupt). */
#define ACPI_OSC_SB_IRQ_RESOURCE_SOURCE     0x00002000

/* Bit 14: CPPC registers in any address space.
 * Firmware: may place _CPC registers in system memory, system I/O, PCC or FFH
 *   (Functional Fixed Hardware).
 * Required: CPPC support (bit 5) that can access _CPC registers in all of
 *   these address spaces. */
#define ACPI_OSC_SB_CPPC_FLEXIBLE_ADDRESS   0x00004000

/* Bit 17: Generic Initiator.
 * Firmware: may describe devices such as GPUs and accelerators as their own
 *   NUMA nodes, through Generic Initiator entries in SRAT and _PXM on the
 *   devices.
 * Required: NUMA support that parses SRAT Generic Initiator entries and places
 *   those devices in their nodes. */
#define ACPI_OSC_SB_GENERIC_INITIATOR       0x00020000

/* Bit 18: Native USB4.
 * Firmware: hands control of USB4 tunnels (USB 3, DisplayPort and PCIe) to the
 *   OS. The OS then agrees on the details through the separate USB4 _OSC.
 * Required: a USB4 host router driver with a software connection manager, and
 *   the USB4 _OSC call. */
#define ACPI_OSC_SB_NATIVE_USB4             0x00040000

/* Bit 19: Battery charge limiting.
 * Firmware: may report through _BST that it is limiting how far the battery is
 *   charged.
 * Required: a battery driver (_BIX, _BST) that handles the charge limiting
 *   state. */
#define ACPI_OSC_SB_BATTERY_CHARGE_LIMITING 0x00080000

/* Bit 21: PRM (Platform Runtime Mechanism).
 * Firmware: may move work that used to run in SMM (System Management Mode) into
 *   PRM handlers listed in the PRMT table, and call them from AML through the
 *   PlatformRtMechanism operation region.
 * Required: parse PRMT, map the PRM handler modules and install a handler for
 *   the PlatformRtMechanism operation region. */
#define ACPI_OSC_SB_PRM                     0x00200000

/* Bit 22: FFH (Functional Fixed Hardware) operation regions.
 * Firmware: may access FFH operation regions from AML. On AArch64 these are
 *   SMC or HVC calls to firmware.
 * Required: an operation region handler for FFH that makes the calls the Arm
 *   FFH specification describes. */
#define ACPI_OSC_SB_FFH_OPREGION            0x00400000

// Support bits Vali reports today. None of the features above are handled yet.
#define ACPI_OSC_SB_SUPPORTED               0

// UUID of the platform-wide _OSC. Not const, as AcpiUtConvertStringToUuid takes a char*.
static char g_platformOscUuid[] = "0811B06E-4A27-44F9-8D60-3CBBC22E7B48";

/**
 * _OSI (Operating System Interfaces):
 * AML calls _OSI("name") to ask whether the OS supports an interface. ACPICA
 * answers yes to the Windows version strings, so firmware takes the paths it
 * takes for Windows. It answers no to the optional feature strings until the
 * OS installs them. Only install a string when Vali handles the feature, or
 * when the firmware change it asks for is safe without a driver.
 *
 * Left out on purpose:
 *   "Processor Aggregator Device": firmware may then add an ACPI000C device and
 *     ask the OS, through _PUR, to idle processors. Vali does not handle it
 *     (see ACPI_OSC_SB_PAD).
 *   "3.0 _SCP Extensions" and "3.0 Thermal Model": firmware then expects the
 *     ACPI 3.0 thermal zone interface. Vali has no thermal zone support.
 *   "Darwin": only Apple firmware asks for it. A yes makes the firmware expect
 *     an OS that manages hardware such as Thunderbolt the way macOS does. With
 *     the default no, Apple firmware takes its Windows paths.
 */
static const char* g_osiInterfaces[] = {
    // Firmware may group devices under a module device (ACPI0004). The
    // namespace scan treats it as a plain device and scans its children.
    "Module Device",

    // Firmware may declare processors as Device(ACPI0007) instead of
    // Processor(). The namespace scan handles both, and processors are
    // found through the MADT.
    "Processor Device",

    // Dell firmware then turns off runtime power-off (RTD3) for NVIDIA GPUs
    // and keeps them powered. Vali has no GPU power management, so a
    // powered GPU is the safe state.
    "Linux-Dell-Video",

    // Lenovo firmware then powers on the NVIDIA HDMI audio function, which
    // it otherwise leaves off to save power.
    "Linux-Lenovo-NV-HDMI-Audio",

    // HP firmware then connects the external display outputs of some mobile
    // workstations to the discrete GPU. Vali drives neither GPU, so this
    // only keeps Vali on the firmware path HP tests with Linux.
    "Linux-HPI-Hybrid-Graphics",
};

extern void AcpiUtConvertStringToUuid(char*, UINT8*);

/* Global ACPI Information */
char *osc_uuid_str = "33DB4D5B-1FF7-401C-9657-7441C03DD766";
char *osc_batt_uuid_str = "F18FC78B-0F15-4978-B793-53F833A1D35B";

/**
 * @brief Evaluates _OSC once and copies the returned DWORDs into results.
 *
 * @param device Device that holds the _OSC method.
 * @param uuidString UUID of the _OSC kind, as a string.
 * @param revision Revision of the _OSC kind.
 * @param capabilities DWORDs to send in Arg3. Must hold count values.
 * @param results Receives the returned DWORDs. Must hold count values.
 * @param count Number of DWORDs in capabilities and results.
 * @return AE_OK if the firmware returned a buffer of count DWORDs. AE_NOT_FOUND
 *         if the device has no _OSC. Status bits in the reply are not checked.
 */
static ACPI_STATUS
__OscEvaluate(
    _In_  ACPI_HANDLE device,
    _In_  char*       uuidString,
    _In_  UINT32      revision,
    _In_  UINT32*     capabilities,
    _Out_ UINT32*     results,
    _In_  UINT32      count)
{
    ACPI_OBJECT_LIST input;
    ACPI_OBJECT      parameters[4];
    ACPI_BUFFER      output;
    ACPI_OBJECT*     reply;
    UINT8            uuid[16];
    ACPI_STATUS      status;

    AcpiUtConvertStringToUuid(uuidString, uuid);

    parameters[0].Type = ACPI_TYPE_BUFFER;
    parameters[0].Buffer.Length = sizeof(uuid);
    parameters[0].Buffer.Pointer = uuid;

    parameters[1].Type = ACPI_TYPE_INTEGER;
    parameters[1].Integer.Value = revision;

    parameters[2].Type = ACPI_TYPE_INTEGER;
    parameters[2].Integer.Value = count;

    parameters[3].Type = ACPI_TYPE_BUFFER;
    parameters[3].Buffer.Length = count * sizeof(UINT32);
    parameters[3].Buffer.Pointer = (UINT8*)capabilities;

    input.Count = 4;
    input.Pointer = parameters;

    output.Length = ACPI_ALLOCATE_BUFFER;
    output.Pointer = NULL;

    status = AcpiEvaluateObject(device, "_OSC", &input, &output);
    if (ACPI_FAILURE(status)) {
        // Not every platform has _OSC, so let the caller decide whether to log it.
        return status;
    }

    reply = output.Pointer;
    if (reply == NULL) {
        WARNING("__OscEvaluate: _OSC returned no object");
        return AE_NULL_OBJECT;
    }

    if (reply->Type != ACPI_TYPE_BUFFER || reply->Buffer.Length != count * sizeof(UINT32)) {
        WARNING("__OscEvaluate: _OSC returned object type %u, expected a buffer of %u bytes",
                reply->Type, count * (UINT32)sizeof(UINT32));
        AcpiOsFree(output.Pointer);
        return AE_TYPE;
    }

    memcpy(results, reply->Buffer.Pointer, count * sizeof(UINT32));
    AcpiOsFree(output.Pointer);
    return AE_OK;
}

/**
 * @brief Checks the status bits the firmware returned in DWORD 1.
 *
 * @param capabilities DWORDs sent to _OSC.
 * @param results DWORDs returned by _OSC.
 * @return AE_OK if the support bits in results can be used, AE_ERROR if the
 *         firmware rejected the call.
 */
static ACPI_STATUS
__OscCheckReply(
    _In_ const UINT32* capabilities,
    _In_ const UINT32* results)
{
    UINT32 isQuery = capabilities[ACPI_OSC_QUERY_INDEX] & ACPI_OSC_QUERY_ENABLE;
    UINT32 cleared = capabilities[ACPI_OSC_SUPPORT_INDEX] & ~results[ACPI_OSC_SUPPORT_INDEX];
    UINT32 errors  = results[ACPI_OSC_QUERY_INDEX] & ACPI_OSC_ERROR_MASK;

    // The firmware sets ACPI_OSC_CAPABILITIES_MASKED when it clears support bits
    // it does not accept, and some firmware also sets it when all bits are kept.
    // It is the expected answer to a query, and harmless if no bit was cleared.
    if (isQuery || cleared == 0) {
        errors &= ~ACPI_OSC_CAPABILITIES_MASKED;
    }
    if (errors == 0) {
        return AE_OK;
    }

    WARNING("__OscCheckReply: _OSC returned status 0x%x (query %u, support bits sent 0x%x, returned 0x%x)",
            results[ACPI_OSC_QUERY_INDEX], isQuery,
            capabilities[ACPI_OSC_SUPPORT_INDEX], results[ACPI_OSC_SUPPORT_INDEX]);

    // A failed query has agreed nothing. After a real call the firmware may
    // already act on the support bits it kept, so those must still be used,
    // unless it did not know the UUID at all.
    if (isQuery || (errors & ACPI_OSC_INVALID_UUID)) {
        return AE_ERROR;
    }
    return AE_OK;
}

/**
 * @brief Agrees on the platform-wide support bits with the firmware through \_SB._OSC.
 *
 * Flow:
 *   1. Query call (query flag set). The firmware returns the support bits it
 *      would accept. Nothing is agreed yet.
 *   2. Real call (query flag clear) with only the accepted bits. This is the
 *      call that agrees on the features. It is made even when no bit is
 *      accepted, so the firmware always sees a completed handshake.
 *   3. The bits sent in the real call and kept in its reply are the agreed bits.
 *
 * @param device The \_SB device.
 * @param supported Support bits Vali handles (ACPI_OSC_SB_*).
 * @param agreedOut Receives the agreed support bits. Set to 0 on failure.
 * @return AE_OK if the handshake completed. AE_NOT_FOUND if there is no \_SB._OSC.
 */
static ACPI_STATUS
__OscPlatformHandshake(
    _In_  ACPI_HANDLE device,
    _In_  UINT32      supported,
    _Out_ UINT32*     agreedOut)
{
    UINT32      capabilities[ACPI_OSC_PLATFORM_DWORD_COUNT];
    UINT32      results[ACPI_OSC_PLATFORM_DWORD_COUNT];
    ACPI_STATUS status;

    *agreedOut = 0;

    capabilities[ACPI_OSC_QUERY_INDEX] = ACPI_OSC_QUERY_ENABLE;
    capabilities[ACPI_OSC_SUPPORT_INDEX] = supported;
    
    status = __OscEvaluate(
        device,
        g_platformOscUuid,
        ACPI_OSC_PLATFORM_REVISION,
        capabilities,
        results,
        ACPI_OSC_PLATFORM_DWORD_COUNT
    );
    if (status == AE_NOT_FOUND) {
        return status;
    } else if (ACPI_FAILURE(status)) {
        WARNING("__OscPlatformHandshake: query call failed: %u", status);
        return status;
    }

    status = __OscCheckReply(capabilities, results);
    if (ACPI_FAILURE(status)) {
        WARNING("__OscPlatformHandshake: firmware rejected the query call");
        return status;
    }
    TRACE("__OscPlatformHandshake: firmware accepts support bits 0x%x of 0x%x",
          results[ACPI_OSC_SUPPORT_INDEX], supported);

    capabilities[ACPI_OSC_QUERY_INDEX] = 0;
    capabilities[ACPI_OSC_SUPPORT_INDEX] = supported & results[ACPI_OSC_SUPPORT_INDEX];
    
    status = __OscEvaluate(
        device,
        g_platformOscUuid,
        ACPI_OSC_PLATFORM_REVISION,
        capabilities,
        results,
        ACPI_OSC_PLATFORM_DWORD_COUNT
    );
    if (ACPI_FAILURE(status)) {
        WARNING("__OscPlatformHandshake: real call failed: %u", status);
        return status;
    }

    status = __OscCheckReply(capabilities, results);
    if (ACPI_FAILURE(status)) {
        WARNING("__OscPlatformHandshake: firmware rejected the real call");
        return status;
    }

    *agreedOut = capabilities[ACPI_OSC_SUPPORT_INDEX] & results[ACPI_OSC_SUPPORT_INDEX];
    return AE_OK;
}

/**
 * @brief Runs the platform-wide _OSC handshake on \_SB with ACPI_OSC_SB_SUPPORTED.
 * Must run after AcpiInitializeObjects. Failures are logged and leave no bit agreed.
 */
void
AcpiInitializeOsc(void)
{
    ACPI_HANDLE handle;
    ACPI_STATUS status;
    UINT32      agreed;

    status = AcpiGetHandle(NULL, "\\_SB", &handle);
    if (ACPI_FAILURE(status)) {
        WARNING("AcpiInitializeOsc: failed to find \\_SB: %u", status);
        return;
    }

    status = __OscPlatformHandshake(handle, ACPI_OSC_SB_SUPPORTED, &agreed);
    if (status == AE_NOT_FOUND) {
        TRACE("AcpiInitializeOsc: firmware has no \\_SB._OSC");
        return;
    } else if (ACPI_FAILURE(status)) {
        WARNING("AcpiInitializeOsc: platform _OSC handshake failed: %u", status);
        return;
    }
    TRACE("AcpiInitializeOsc: agreed support bits 0x%x", agreed);
}

/**
 * @brief Installs the _OSI strings in g_osiInterfaces. AcpiInitialize calls it
 * before AcpiEnableSubsystem, so the _INI methods see the installed strings.
 */
void
AcpiOsiInstall(void)
{
    for (size_t i = 0; i < SIZEOF_ARRAY(g_osiInterfaces); i++) {
        // ACPICA copies the name, so the cast does not let it change the string.
        ACPI_STATUS status = AcpiInstallInterface((ACPI_STRING)g_osiInterfaces[i]);
        if (ACPI_FAILURE(status)) {
            WARNING("AcpiOsiInstall: failed to install _OSI string \"%s\": %u",
                    g_osiInterfaces[i], status);
        }
    }
}
