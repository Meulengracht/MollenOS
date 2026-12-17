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
 * The interrupt routes of the Qualcomm TLMM (QCOM0F0C) on the Snapdragon X2
 * Elite ("Glymur"), stage N4 of docs/acpi-input-design.md (I8, I9, I10).
 *
 * Which pins have a line: the ACPI tables name a pin that has a line of its
 * own by the number 64 * k, where k is the index of the TLMM device's own
 * interrupt resource that carries it. Resources 0 to 3 are the summary
 * interrupt, which this driver does not serve (I8). Every other pin number
 * is a real GPIO and has no line of its own.
 *
 * How a line gets the pin's signal: the PDC (Power Domain Controller) sits
 * between those pins and the GIC. Its IRQ_CFG register of a PDC pin holds
 * the type the pin has (bits 2:0) and the enable (bit 3). The PDC turns a
 * level-low or falling-edge pin into a level-high or rising-edge line, as
 * the GIC only knows those two. Firmware leaves the pins disabled, so this
 * driver writes type and enable when deviced connects a pin, and clears the
 * enable when deviced disconnects it (I9). Nothing else is written, and no
 * TLMM register is touched.
 *
 * The PDC is not in the ACPI tables. Its address and the table from GIC
 * lines to PDC pins come from Linux's Device Tree for this SoC
 * (arch/arm64/boot/dts/qcom/glymur.dtsi, "qcom,pdc-ranges"), the register
 * layout from drivers/irqchip/qcom-pdc.c.
 */

#ifndef __QCOM_TLMM_ROUTE_H__
#define __QCOM_TLMM_ROUTE_H__

#include <ddk/io.h>
#include <os/osdefs.h>

// The physical address of the PDC and the part of it this driver maps: the
// IRQ_CFG registers at 0x110 and the version register at 0x1000. The same
// window is declared under register-windows in qcom-tlmm.yaml.
#define TLMM_PDC_BASE   0xB220000U
#define TLMM_PDC_LENGTH 0x2000U

// The step between the pin numbers that name an interrupt resource, and the
// number of resources at the start that are the summary interrupt.
#define TLMM_DIRECT_PIN_STEP     64U
#define TLMM_SUMMARY_RESOURCES   4U

// The most interrupt resources the driver keeps track of, as many as the
// bus hands over the GSIVs of (DEVICE_CONNECTIONS_MAX_LINES). The Zenbook's
// TLMM has 17.
#define TLMM_MAX_RESOURCES       32U

/**
 * Which register layout the PDC has. The version register decides it once.
 */
enum TLMMPdcLayout {
    // Not read yet, or the read did not work. Nothing is written.
    TLMMPdcLayoutUnknown = 0,
    // Version 3.2 and later of major version 3: the enable is bit 3 of each
    // pin's IRQ_CFG (pdc_cfg_v3_2 in Linux).
    TLMMPdcLayoutConfigEnable,
    // A version this driver does not know. Nothing is written.
    TLMMPdcLayoutRefused
};

/**
 * @brief The PDC of one TLMM. Registers is the mapped window, Version the
 * value of the version register once Layout is not TLMMPdcLayoutUnknown.
 */
typedef struct TLMMPdc {
    DeviceIo_t         Registers;
    enum TLMMPdcLayout Layout;
    uint32_t           Version;
} TLMMPdc_t;

/**
 * @brief Finds the interrupt resource that carries a pin.
 *
 * @param pin           The pin of a GpioInt descriptor.
 * @param resourceCount The number of interrupt resources of the TLMM device.
 * @param resourceIndex Receives the resource. Unchanged on failure.
 * @return OS_EOK, or OS_ENOTSUPPORTED for a pin that is no multiple of 64,
 *         names the summary interrupt or a resource the device does not have.
 */
__EXTERN oserr_t
TLMMRouteResource(
    _In_  uint32_t  pin,
    _In_  uint32_t  resourceCount,
    _Out_ uint32_t* resourceIndex);

/**
 * @brief Finds the PDC pin that drives a GIC line, with the table of
 * glymur.dtsi.
 *
 * @param gsiv   The GSIV of the line.
 * @param pdcPin Receives the PDC pin. Unchanged on failure.
 * @return OS_EOK, or OS_ENOTSUPPORTED for a line no PDC pin drives.
 */
__EXTERN oserr_t
TLMMPdcPinOfLine(
    _In_  uint32_t  gsiv,
    _Out_ uint32_t* pdcPin);

/**
 * @brief Reads the version register once and picks the layout. Logs one
 * error line for a version the driver does not know. Registers must be
 * acquired.
 *
 * @param pdc  The PDC.
 * @param name The TLMM device's path, for the log.
 * @return OS_EOK for a known layout, OS_ENOTSUPPORTED otherwise.
 */
__EXTERN oserr_t
TLMMPdcIdentify(
    _InOut_ TLMMPdc_t*  pdc,
    _In_    const char* name);

/**
 * @brief Writes the type of a pin into its IRQ_CFG, then sets its enable.
 * The other bits of the register are kept.
 *
 * @param pdc    The PDC, with a known layout.
 * @param pdcPin The PDC pin.
 * @param flags  The ctt_gpio_interrupt_flags of the pin.
 * @return OS_EOK, or OS_ENOTSUPPORTED without a known layout.
 */
__EXTERN oserr_t
TLMMPdcConnect(
    _InOut_ TLMMPdc_t* pdc,
    _In_    uint32_t   pdcPin,
    _In_    uint32_t   flags);

/**
 * @brief Clears the enable in the IRQ_CFG of a pin. The type stays.
 *
 * @return OS_EOK, or OS_ENOTSUPPORTED without a known layout.
 */
__EXTERN oserr_t
TLMMPdcDisconnect(
    _InOut_ TLMMPdc_t* pdc,
    _In_    uint32_t   pdcPin);

#endif //!__QCOM_TLMM_ROUTE_H__
