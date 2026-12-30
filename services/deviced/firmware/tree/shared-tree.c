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
 * The device tree that firmware hands to deviced: mapping the blob, parsing
 * it once during startup, the startup result, and the release at shutdown.
 */

#include <ddk/firmware/firmware.h>
#include <os/syslog.h>

#include <firmware/tree/shared-tree.h>

// Where the firmware tree is in its life. Startup holds the result that
// FirmwareInitialize reports, which can be a retry or a failure in
// __FirmwareNotMapped.
enum __FirmwareTreeState {
    // Nothing is mapped. The static state starts here, and a successful
    // FirmwareShutdown returns here. FirmwareInitialize maps the table when
    // the stored result asks for a retry.
    __FirmwareNotMapped = 0,
    // Firmware has no device tree table. Nothing is mapped and the startup
    // result is complete.
    __FirmwareNoTree,
    // Parsing failed and the blob is still mapped. Unmapping must succeed
    // before the table can be mapped again. FirmwareInitialize retries it.
    __FirmwareCleanupPending,
    // The blob is mapped and the tree is parsed.
    __FirmwareReady
};

static struct {
    enum __FirmwareTreeState State;
    const void*              Blob;
    size_t                   Length;
    struct FdtTree*          Tree;
    DmStartupResult_t        Startup;
} g_firmware = { 
    .State = __FirmwareNotMapped,
    .Startup.Outcome = DmStartupRetry
};

oserr_t
FirmwareShutdown(void)
{
    oserr_t status;

    // The service must serialize initialization and shutdown. Before unmapping,
    // every reference must be released.
    if (g_firmware.Tree != NULL && FdtTreeGetReferenceCount(g_firmware.Tree) != 1) {
        WARNING("FirmwareShutdown: tree %p still has active references (%u)",
                g_firmware.Tree, OS_EBUSY);
        return OS_EBUSY;
    }

    if (g_firmware.Blob != NULL) {
        status = FirmwareTableUnmap(g_firmware.Blob, g_firmware.Length);
        if (status != OS_EOK) {
            ERROR("FirmwareShutdown: could not unmap blob %p of length %zu (%u)",
                  g_firmware.Blob, g_firmware.Length, status);
            return status;
        }
    }

    FdtTreeRelease(g_firmware.Tree);

    g_firmware.Tree = NULL;
    g_firmware.Blob = NULL;
    g_firmware.Length = 0;
    g_firmware.State = __FirmwareNotMapped;

    g_firmware.Startup.Outcome = DmStartupRetry;
    g_firmware.Startup.Status  = OS_EOK;
    return OS_EOK;
}

static void
__FirmwareCleanupFailure(
    _Out_ DmStartupResult_t* result)
{
    DmStartupResult_t setup = g_firmware.Startup;
    oserr_t           cleanup;

    cleanup = FirmwareShutdown();
    // Keep the parse result after cleanup to decide whether startup can retry.
    // A direct FirmwareShutdown call resets this result.
    g_firmware.Startup = setup;
    if (cleanup != OS_EOK) {
        TRACE("__FirmwareCleanupFailure: mapping cleanup must be retried (%u)",
              cleanup);
        __DmStartupRetryResult(cleanup, result);
        return;
    }

    *result = setup;
}

void
FirmwareInitialize(
    _Out_ DmStartupResult_t* result)
{
    OSFirmwareTableKey_t   key = { .Source = OSFIRMWARE_DEVICETREE };
    oserr_t                status;

    // Finish unmapping a failed parse before trying to map the table again.
    if (g_firmware.State == __FirmwareCleanupPending) {
        __FirmwareCleanupFailure(result);
        if (g_firmware.State == __FirmwareCleanupPending || result->Outcome != DmStartupRetry) {
            return;
        }
    }
    if (g_firmware.Startup.Outcome != DmStartupRetry) {
        *result = g_firmware.Startup;
        return;
    }

    status = FirmwareTableMap(&key, &g_firmware.Blob, &g_firmware.Length);
    __DmStartupFromStatus(status, &g_firmware.Startup);
    if (status != OS_EOK) {
        if (status == OS_ENOENT) {
            TRACE("FirmwareInitialize: no device tree table is available for source %u",
                  key.Source);
            // Firmware without a device tree needs no further initialization here.
            g_firmware.Startup.Outcome = DmStartupComplete;
            g_firmware.State = __FirmwareNoTree;
        } else {
            ERROR("FirmwareInitialize: could not map firmware table for source %u (%u)",
                  key.Source, status);
        }
        *result = g_firmware.Startup;
        return;
    }

    status = FdtTreeCreate(g_firmware.Blob, g_firmware.Length, &g_firmware.Tree);
    __DmStartupFromStatus(status, &g_firmware.Startup);
    if (status != OS_EOK) {
        ERROR("FirmwareInitialize: could not parse device tree blob %p of length %zu (%u)",
              g_firmware.Blob, g_firmware.Length, status);
        g_firmware.State = __FirmwareCleanupPending;
        __FirmwareCleanupFailure(result);
        return;
    }
    g_firmware.State = __FirmwareReady;
    
    *result = g_firmware.Startup;
}

void
FirmwareGetStartupResult(
    _Out_ DmStartupResult_t* result)
{
    if (g_firmware.State == __FirmwareCleanupPending) {
        WARNING("FirmwareGetStartupResult: blob %p still needs mapping cleanup (%u)",
                g_firmware.Blob, OS_EBUSY);
        __DmStartupRetryResult(OS_EBUSY, result);
        return;
    }
    
    *result = g_firmware.Startup;
}

struct FdtTree*
FirmwareGetTree(void)
{
    return g_firmware.Tree;
}
