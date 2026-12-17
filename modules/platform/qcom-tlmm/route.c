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
 * The route rule of the TLMM pins and the PDC writes, see route.h. Every
 * register access of the driver is in this file: one read of the version,
 * and a read and a write of the IRQ_CFG of a pin deviced connects or
 * disconnects.
 */

#include <ddk/utils.h>

#include "route.h"

// The PDC registers (drivers/irqchip/qcom-pdc.c, layout pdc_cfg_v3_2):
// VERSION   major in bits 23:16, minor in 15:8, step in 7:0.
// IRQ_CFG   one 32-bit register per PDC pin, at 0x110 + 4 * pin. Bits 2:0
//           are the type the pin has, bit 3 the enable. Bits 4 and 5 are
//           GPIO_MASK and GPIO_STATUS, which only another mode of another
//           SoC uses. They are kept as they are.
#define __PDC_VERSION            0x1000U
#define __PDC_VERSION_MAJOR(v)   (((v) >> 16) & 0xFFU)
#define __PDC_VERSION_MINOR(v)   (((v) >> 8) & 0xFFU)
#define __PDC_VERSION_STEP(v)    ((v) & 0xFFU)
#define __PDC_IRQ_CFG(pin)       (0x110U + 4U * (pin))
#define __PDC_IRQ_CFG_TYPE_MASK  0x7U
#define __PDC_IRQ_CFG_ENABLE     0x8U

// The highest PDC pin. The version 3 PDC of this SoC has 111 SPI and 96
// GPIO pins (its IRQ_PARAM reads 0x0060606F), and the table below ends at
// pin 206. Every IRQ_CFG lies inside TLMM_PDC_LENGTH.
#define __PDC_LAST_PIN           206U

// The PDC types (enum pdc_irq_config_bits in Linux).
#define __PDC_LEVEL_LOW          0x0U
#define __PDC_EDGE_FALLING       0x2U
#define __PDC_LEVEL_HIGH         0x4U
#define __PDC_EDGE_RISING        0x6U
#define __PDC_EDGE_DUAL          0x7U

// The bits of ctt_gpio_interrupt_flags (contracts/gpio.gr). main.c checks
// that they match the contract.
#define __FLAG_LEVEL             0x1U
#define __FLAG_ACTIVE_LOW        0x2U
#define __FLAG_ACTIVE_BOTH       0x4U

// On AArch64 a GSIV is the GIC ID of the line. Linux's table names a line
// by its GIC ID minus 32, the SPI number, and does the same for the
// extended SPIs (GSIV 4157 is 4125 there).
#define __GIC_SPI_BASE           32U

/**
 * One row of "qcom,pdc-ranges" of glymur.dtsi: Count PDC pins from Pin on
 * drive the SPI numbers from Spi on.
 */
struct __PdcRange {
    uint32_t Pin;
    uint32_t Spi;
    uint32_t Count;
};

static const struct __PdcRange g_pdcRanges[] = {
    { 0,   745,  38 },
    { 40,  785,  11 },
    { 51,  527,  4 },
    { 57,  533,  10 },
    { 70,  546,  4 },
    { 75,  551,  18 },
    { 108, 619,  22 },
    { 130, 717,  12 },
    { 142, 251,  5 },
    { 147, 796,  16 },
    { 171, 4104, 36 }
};

oserr_t
TLMMRouteResource(
    _In_  uint32_t  pin,
    _In_  uint32_t  resourceCount,
    _Out_ uint32_t* resourceIndex)
{
    uint32_t resource;

    // A real GPIO number has no line of its own. It would need the summary
    // interrupt, which the driver does not serve (I8).
    if (pin % TLMM_DIRECT_PIN_STEP != 0) {
        return OS_ENOTSUPPORTED;
    }

    resource = pin / TLMM_DIRECT_PIN_STEP;
    if (resource < TLMM_SUMMARY_RESOURCES || resource >= resourceCount || resource >= TLMM_MAX_RESOURCES) {
        return OS_ENOTSUPPORTED;
    }
    *resourceIndex = resource;
    return OS_EOK;
}

oserr_t
TLMMPdcPinOfLine(
    _In_  uint32_t  gsiv,
    _Out_ uint32_t* pdcPin)
{
    uint32_t spi;

    if (gsiv < __GIC_SPI_BASE) {
        return OS_ENOTSUPPORTED;
    }

    spi = gsiv - __GIC_SPI_BASE;
    for (size_t i = 0; i < sizeof(g_pdcRanges) / sizeof(g_pdcRanges[0]); i++) {
        if (spi >= g_pdcRanges[i].Spi && spi - g_pdcRanges[i].Spi < g_pdcRanges[i].Count) {
            *pdcPin = g_pdcRanges[i].Pin + (spi - g_pdcRanges[i].Spi);
            return OS_EOK;
        }
    }
    return OS_ENOTSUPPORTED;
}

oserr_t
TLMMPdcIdentify(
    _InOut_ TLMMPdc_t*  pdc,
    _In_    const char* name)
{
    uint32_t version;

    version = (uint32_t)DeviceIoRead(&pdc->Registers, __PDC_VERSION, sizeof(uint32_t));
    pdc->Version = version;

    // Linux uses this layout from 3.2 on. Other major versions, and the
    // versions before 3.2 with their enable bank, are not known here.
    if (__PDC_VERSION_MAJOR(version) != 3 || __PDC_VERSION_MINOR(version) < 2) {
        ERROR("qcom-tlmm: %s: the PDC has version %u.%u.%u (0x%x), which this driver does not know, "
              "no pin gets a line", name, __PDC_VERSION_MAJOR(version), __PDC_VERSION_MINOR(version),
              __PDC_VERSION_STEP(version), version);
        pdc->Layout = TLMMPdcLayoutRefused;
        return OS_ENOTSUPPORTED;
    }

    NOTICE("qcom-tlmm: %s: PDC version %u.%u.%u", name, __PDC_VERSION_MAJOR(version), __PDC_VERSION_MINOR(version),
           __PDC_VERSION_STEP(version));
    pdc->Layout = TLMMPdcLayoutConfigEnable;
    return OS_EOK;
}

// The PDC type of a pin. The PDC hands the GIC a level-high or rising-edge
// line for it, the trigger deviced gives the GIC (I10).
static uint32_t
__PdcType(
    _In_ uint32_t flags)
{
    if (flags & __FLAG_LEVEL) {
        return (flags & __FLAG_ACTIVE_LOW) ? __PDC_LEVEL_LOW : __PDC_LEVEL_HIGH;
    }
    if (flags & __FLAG_ACTIVE_BOTH) {
        return __PDC_EDGE_DUAL;
    }
    return (flags & __FLAG_ACTIVE_LOW) ? __PDC_EDGE_FALLING : __PDC_EDGE_RISING;
}

oserr_t
TLMMPdcConnect(
    _InOut_ TLMMPdc_t* pdc,
    _In_    uint32_t   pdcPin,
    _In_    uint32_t   flags)
{
    uint32_t value;
    oserr_t  status;

    if (pdc->Layout != TLMMPdcLayoutConfigEnable || pdcPin > __PDC_LAST_PIN) {
        return OS_ENOTSUPPORTED;
    }

    // The type first, then the enable, as Linux sets the type before it
    // unmasks the pin (qcom_pdc_gic_set_type, pdc_enable_intr_cfg).
    value = (uint32_t)DeviceIoRead(&pdc->Registers, __PDC_IRQ_CFG(pdcPin), sizeof(uint32_t));
    value = (value & ~__PDC_IRQ_CFG_TYPE_MASK) | __PdcType(flags);
    status = DeviceIoWrite(&pdc->Registers, __PDC_IRQ_CFG(pdcPin), value, sizeof(uint32_t));
    if (status != OS_EOK) {
        ERROR("qcom-tlmm: the type of PDC pin %u could not be written (%u)", pdcPin, status);
        return status;
    }

    value = (uint32_t)DeviceIoRead(&pdc->Registers, __PDC_IRQ_CFG(pdcPin), sizeof(uint32_t));
    status = DeviceIoWrite(&pdc->Registers, __PDC_IRQ_CFG(pdcPin), value | __PDC_IRQ_CFG_ENABLE, sizeof(uint32_t));
    if (status != OS_EOK) {
        ERROR("qcom-tlmm: PDC pin %u could not be enabled (%u)", pdcPin, status);
        return status;
    }
    return OS_EOK;
}

oserr_t
TLMMPdcDisconnect(
    _InOut_ TLMMPdc_t* pdc,
    _In_    uint32_t   pdcPin)
{
    uint32_t value;
    oserr_t  status;

    if (pdc->Layout != TLMMPdcLayoutConfigEnable || pdcPin > __PDC_LAST_PIN) {
        return OS_ENOTSUPPORTED;
    }

    value = (uint32_t)DeviceIoRead(&pdc->Registers, __PDC_IRQ_CFG(pdcPin), sizeof(uint32_t));
    status = DeviceIoWrite(&pdc->Registers, __PDC_IRQ_CFG(pdcPin), value & ~__PDC_IRQ_CFG_ENABLE, sizeof(uint32_t));
    if (status != OS_EOK) {
        ERROR("qcom-tlmm: PDC pin %u could not be disabled (%u)", pdcPin, status);
        return status;
    }
    return OS_EOK;
}
