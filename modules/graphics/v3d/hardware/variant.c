/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * What differs between the GPUs the library drives, and the steps of the sms
 * block that only V3D 7.1 has. Everything else is the same on both, so no
 * other file asks which GPU it drives. Code that needs an sms step asks the
 * variant whether the block exists.
 */
#include "private.h"
#include <string.h>

static const struct GraphicsV3dVariant g_variants[] = {
    {
        .Compatible = "brcm,2711-v3d",
        .Name = "BCM2711 (V3D 4.2)",
        .Version = 42,
        .Sms = GraphicsV3dSmsNone,
        .InterruptLines = 1
    },
    {
        .Compatible = "brcm,2712-v3d",
        .Name = "BCM2712 (V3D 7.1)",
        .Version = 71,
        .Sms = GraphicsV3dSmsPresent,
        .InterruptLines = 2
    }
};

const struct GraphicsV3dVariant*
GraphicsV3dVariantFind(
    _In_ const char* compatible)
{
    size_t i;

    if (compatible == NULL) {
        return NULL;
    }
    for (i = 0; i < sizeof(g_variants) / sizeof(g_variants[0]); i++) {
        if (strcmp(g_variants[i].Compatible, compatible) == 0) {
            return &g_variants[i];
        }
    }
    return NULL;
}

oserr_t
GraphicsV3dSmsRequestReset(
    _In_ struct GraphicsV3dBackend* backend)
{
    // The request goes into the state field of the reset path. The block then
    // isolates the GPU and resets it, and reports both states while it works.
    return GraphicsV3dWrite(backend, backend->Sms, V3D_SMS_RESET_CONTROL, V3D_SMS_RESET_REQUEST);
}

bool
GraphicsV3dSmsResetDone(
    _In_ struct GraphicsV3dBackend* backend)
{
    uint32_t state = V3D_SMS_STATE(GraphicsV3dRead(backend->Sms, V3D_SMS_RESET_CONTROL));

    return state != V3D_SMS_STATE_ISOLATING_FOR_RESET && state != V3D_SMS_STATE_RESETTING;
}

oserr_t
GraphicsV3dSmsRequestPowerUp(
    _In_ struct GraphicsV3dBackend* backend)
{
    return GraphicsV3dWrite(backend, backend->Sms, V3D_SMS_POWER_CONTROL, V3D_SMS_CLEAR_POWER_OFF);
}

bool
GraphicsV3dSmsPoweredUp(
    _In_ struct GraphicsV3dBackend* backend)
{
    return V3D_SMS_STATE(GraphicsV3dRead(backend->Sms, V3D_SMS_POWER_CONTROL)) == V3D_SMS_STATE_IDLE;
}
