/*
 * Rockchip RK3588 SoC
 *
 * Copyright (C) 2026 Process Mission
 *
 * Authors:
 *    Chao Liu <chao.liu@processmission.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/arm/rk3588.h"
#include "hw/arm/bsa.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/cpu/cluster.h"
#include "hw/misc/rk3588-scmci.h"
#include "hw/misc/unimp.h"
#include "migration/vmstate.h"
#include "qobject/qlist.h"
#include "target/arm/gtimer.h"

/* MPIDR Aff0 values per Aff1: 1 (one CPU per RK3588 cluster). */
#define RK3588_MPIDR_AFF0_PER_AFF1   (1)

#define RK3588_CNTFRQ                24000000
#define RK3588_SFC_SPI               206
#define RK3588_GIC_NUM_IRQS          512

/* UART0 in the PMU power domain is reserved; UART1-UART9 are modeled. */
#define RK3588_FIRST_UART            (1)
#define RK3588_UART1_SPI             332
#define RK3588_UART_CLOCK            24000000
#define RK3588_UART_BAUD_BASE        (RK3588_UART_CLOCK / 16)

/* Memory map of the modeled peripherals. */
static const MemMapEntry rk3588_memmap[] = {
    [RK3588_DEV_GIC_DIST]   = { 0xfe600000, 0x00010000 },
    [RK3588_DEV_GIC_REDIST] = { 0xfe680000, 0x00100000 },
    [RK3588_DEV_CRU]        = { 0xfd7c0000, 0x0005c000 },
    [RK3588_DEV_OTP]        = { 0xfecc0000, 0x00000400 },
    [RK3588_DEV_SFC]        = { 0xfe2b0000, 0x00004000 },
    [RK3588_DEV_UART1]      = { 0xfeb40000, 0x00010000 },
    [RK3588_DEV_UART2]      = { 0xfeb50000, 0x00010000 },
    [RK3588_DEV_UART3]      = { 0xfeb60000, 0x00010000 },
    [RK3588_DEV_UART4]      = { 0xfeb70000, 0x00010000 },
    [RK3588_DEV_UART5]      = { 0xfeb80000, 0x00010000 },
    [RK3588_DEV_UART6]      = { 0xfeb90000, 0x00010000 },
    [RK3588_DEV_UART7]      = { 0xfeba0000, 0x00010000 },
    [RK3588_DEV_UART8]      = { 0xfebb0000, 0x00010000 },
    [RK3588_DEV_UART9]      = { 0xfebc0000, 0x00010000 },
};

#define RK3588_UNIMPLEMENTED(name, base, size) \
    { "unimpl-" name, "rk3588." name, base, size, -1000 }

/* Peripheral windows from RK3588 TRM v1.0, Table 1-1. */
static const UnimplementedDeviceConfig rk3588_unimpl_devices[] = {
    RK3588_UNIMPLEMENTED("pcie3x4-config", 0xf0000000, 16 * MiB),
    RK3588_UNIMPLEMENTED("pcie3x2-config", 0xf1000000, 16 * MiB),
    RK3588_UNIMPLEMENTED("pcie2x1l0-config", 0xf2000000, 16 * MiB),
    RK3588_UNIMPLEMENTED("pcie2x1l1-config", 0xf3000000, 16 * MiB),
    RK3588_UNIMPLEMENTED("pcie2x1l2-config", 0xf4000000, 16 * MiB),
    RK3588_UNIMPLEMENTED("pcie3x4-dbi-low", 0xf5000000, 4 * MiB),
    RK3588_UNIMPLEMENTED("pcie3x2-dbi-low", 0xf5400000, 4 * MiB),
    RK3588_UNIMPLEMENTED("pcie2x1l0-dbi-low", 0xf5800000, 4 * MiB),
    RK3588_UNIMPLEMENTED("pcie2x1l1-dbi-low", 0xf5c00000, 4 * MiB),
    RK3588_UNIMPLEMENTED("pcie2x1l2-dbi-low", 0xf6000000, 4 * MiB),
    RK3588_UNIMPLEMENTED("firewall-ddr", 0xfe030000, 32 * KiB),
    RK3588_UNIMPLEMENTED("firewall-sysmem", 0xfe038000, 32 * KiB),
    RK3588_UNIMPLEMENTED("gpu-g610", 0xfb000000, 16 * MiB),
    RK3588_UNIMPLEMENTED("usb3-0", 0xfc000000, 4 * MiB),
    RK3588_UNIMPLEMENTED("usb3-1", 0xfc400000, 4 * MiB),
    RK3588_UNIMPLEMENTED("usb2host0", 0xfc800000, 512 * KiB),
    RK3588_UNIMPLEMENTED("usb2host1", 0xfc880000, 512 * KiB),
    RK3588_UNIMPLEMENTED("mmu600-pcie", 0xfc900000, 2 * MiB),
    RK3588_UNIMPLEMENTED("mmu600-php", 0xfcb00000, 2 * MiB),
    RK3588_UNIMPLEMENTED("usb3-2", 0xfcd00000, 4 * MiB),
    RK3588_UNIMPLEMENTED("daplite2", 0xfd100000, 512 * KiB),
    RK3588_UNIMPLEMENTED("pmu0-grf", 0xfd588000, 8 * KiB),
    RK3588_UNIMPLEMENTED("pmu1-grf", 0xfd58a000, 8 * KiB),
    RK3588_UNIMPLEMENTED("sys-grf", 0xfd58c000, 16 * KiB),
    RK3588_UNIMPLEMENTED("bigcore0-grf", 0xfd590000, 8 * KiB),
    RK3588_UNIMPLEMENTED("bigcore1-grf", 0xfd592000, 8 * KiB),
    RK3588_UNIMPLEMENTED("litcore-grf", 0xfd594000, 16 * KiB),
    RK3588_UNIMPLEMENTED("dsu-grf", 0xfd598000, 16 * KiB),
    RK3588_UNIMPLEMENTED("center-grf", 0xfd59e000, 8 * KiB),
    RK3588_UNIMPLEMENTED("gpu-grf", 0xfd5a0000, 8 * KiB),
    RK3588_UNIMPLEMENTED("npu-grf", 0xfd5a2000, 8 * KiB),
    RK3588_UNIMPLEMENTED("vop-grf", 0xfd5a4000, 8 * KiB),
    RK3588_UNIMPLEMENTED("vo0-grf", 0xfd5a6000, 8 * KiB),
    RK3588_UNIMPLEMENTED("vo1-grf", 0xfd5a8000, 16 * KiB),
    RK3588_UNIMPLEMENTED("usb-grf", 0xfd5ac000, 16 * KiB),
    RK3588_UNIMPLEMENTED("php-grf", 0xfd5b0000, 16 * KiB),
    RK3588_UNIMPLEMENTED("csidphy0-grf", 0xfd5b4000, 4 * KiB),
    RK3588_UNIMPLEMENTED("csidphy1-grf", 0xfd5b5000, 4 * KiB),
    RK3588_UNIMPLEMENTED("pcie3phy-grf", 0xfd5b8000, 16 * KiB),
    RK3588_UNIMPLEMENTED("pipe-phy0-grf", 0xfd5bc000, 16 * KiB),
    RK3588_UNIMPLEMENTED("pipe-phy1-grf", 0xfd5c0000, 16 * KiB),
    RK3588_UNIMPLEMENTED("pipe-phy2-grf", 0xfd5c4000, 16 * KiB),
    RK3588_UNIMPLEMENTED("usbdpphy0-grf", 0xfd5c8000, 16 * KiB),
    RK3588_UNIMPLEMENTED("usbdpphy1-grf", 0xfd5cc000, 16 * KiB),
    RK3588_UNIMPLEMENTED("usb2phy0-grf", 0xfd5d0000, 16 * KiB),
    RK3588_UNIMPLEMENTED("usb2phy1-grf", 0xfd5d4000, 16 * KiB),
    RK3588_UNIMPLEMENTED("usb2phy2-grf", 0xfd5d8000, 16 * KiB),
    RK3588_UNIMPLEMENTED("usb2phy3-grf", 0xfd5dc000, 16 * KiB),
    RK3588_UNIMPLEMENTED("hdptxphy0-grf", 0xfd5e0000, 16 * KiB),
    RK3588_UNIMPLEMENTED("hdptxphy1-grf", 0xfd5e4000, 16 * KiB),
    RK3588_UNIMPLEMENTED("mipidcphy0-grf", 0xfd5e8000, 16 * KiB),
    RK3588_UNIMPLEMENTED("mipidcphy1-grf", 0xfd5ec000, 16 * KiB),
    RK3588_UNIMPLEMENTED("pmu1-ioc", 0xfd5f0000, 16 * KiB),
    RK3588_UNIMPLEMENTED("pmu2-ioc", 0xfd5f4000, 16 * KiB),
    RK3588_UNIMPLEMENTED("bus-ioc", 0xfd5f8000, 4 * KiB),
    RK3588_UNIMPLEMENTED("vccio1-4-ioc", 0xfd5f9000, 4 * KiB),
    RK3588_UNIMPLEMENTED("vccio3-5-ioc", 0xfd5fa000, 4 * KiB),
    RK3588_UNIMPLEMENTED("vccio2-ioc", 0xfd5fb000, 4 * KiB),
    RK3588_UNIMPLEMENTED("vccio6-ioc", 0xfd5fc000, 4 * KiB),
    RK3588_UNIMPLEMENTED("emmc-ioc", 0xfd5fd000, 4 * KiB),
    RK3588_UNIMPLEMENTED("i2c0", 0xfd880000, 64 * KiB),
    RK3588_UNIMPLEMENTED("uart0", 0xfd890000, 64 * KiB),
    RK3588_UNIMPLEMENTED("gpio0", 0xfd8a0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("pwm0", 0xfd8b0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("pvtm-pmu", 0xfd8c0000, 32 * KiB),
    RK3588_UNIMPLEMENTED("hptimer", 0xfd8c8000, 16 * KiB),
    RK3588_UNIMPLEMENTED("pmu", 0xfd8d0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("wdt-pmu", 0xfd8e0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("timer-pmu", 0xfd8f0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("osc-chk", 0xfd9b0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("pvtm-core-b0", 0xfda40000, 32 * KiB),
    RK3588_UNIMPLEMENTED("pvtm-core-b1", 0xfda50000, 32 * KiB),
    RK3588_UNIMPLEMENTED("pvtm-core-l", 0xfda60000, 64 * KiB),
    RK3588_UNIMPLEMENTED("rknn-c0", 0xfdab0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("rknn-c1", 0xfdac0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("rknn-c2", 0xfdad0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("pvtm-npu", 0xfdaf0000, 32 * KiB),
    RK3588_UNIMPLEMENTED("wdt-npu", 0xfdaf8000, 32 * KiB),
    RK3588_UNIMPLEMENTED("timer-npu", 0xfdb00000, 32 * KiB),
    RK3588_UNIMPLEMENTED("pvtm-gpu", 0xfdb30000, 64 * KiB),
    RK3588_UNIMPLEMENTED("vdpu", 0xfdb50000, 64 * KiB),
    RK3588_UNIMPLEMENTED("rga3-0", 0xfdb60000, 64 * KiB),
    RK3588_UNIMPLEMENTED("rga3-1", 0xfdb70000, 64 * KiB),
    RK3588_UNIMPLEMENTED("rga2", 0xfdb80000, 64 * KiB),
    RK3588_UNIMPLEMENTED("jpeg-dec", 0xfdb90000, 64 * KiB),
    RK3588_UNIMPLEMENTED("jpeg-enc0", 0xfdba0000, 16 * KiB),
    RK3588_UNIMPLEMENTED("jpeg-enc1", 0xfdba4000, 16 * KiB),
    RK3588_UNIMPLEMENTED("jpeg-enc2", 0xfdba8000, 16 * KiB),
    RK3588_UNIMPLEMENTED("jpeg-enc3", 0xfdbac000, 16 * KiB),
    RK3588_UNIMPLEMENTED("iep", 0xfdbb0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("rkvenc0", 0xfdbd0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("rkvenc1", 0xfdbe0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("rkvdec-ccu", 0xfdc30000, 32 * KiB),
    RK3588_UNIMPLEMENTED("rkvdec0", 0xfdc38000, 32 * KiB),
    RK3588_UNIMPLEMENTED("rkvdec1", 0xfdc40000, 64 * KiB),
    RK3588_UNIMPLEMENTED("av1", 0xfdc70000, 256 * KiB),
    RK3588_UNIMPLEMENTED("isp0", 0xfdcb0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("isp1", 0xfdcc0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("fisheye0", 0xfdcd0000, 32 * KiB),
    RK3588_UNIMPLEMENTED("fisheye1", 0xfdcd8000, 32 * KiB),
    RK3588_UNIMPLEMENTED("vicap", 0xfdce0000, 128 * KiB),
    RK3588_UNIMPLEMENTED("csi-host0", 0xfdd10000, 64 * KiB),
    RK3588_UNIMPLEMENTED("csi-host1", 0xfdd20000, 64 * KiB),
    RK3588_UNIMPLEMENTED("csi-host2", 0xfdd30000, 64 * KiB),
    RK3588_UNIMPLEMENTED("csi-host3", 0xfdd40000, 64 * KiB),
    RK3588_UNIMPLEMENTED("csi-host4", 0xfdd50000, 64 * KiB),
    RK3588_UNIMPLEMENTED("csi-host5", 0xfdd60000, 64 * KiB),
    RK3588_UNIMPLEMENTED("vop", 0xfdd90000, 64 * KiB),
    RK3588_UNIMPLEMENTED("hdcp0-mmu", 0xfdda0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("spdif-tx2", 0xfddb0000, 32 * KiB),
    RK3588_UNIMPLEMENTED("spdif-tx5", 0xfddb8000, 32 * KiB),
    RK3588_UNIMPLEMENTED("i2s4", 0xfddc0000, 32 * KiB),
    RK3588_UNIMPLEMENTED("i2s8", 0xfddc8000, 32 * KiB),
    RK3588_UNIMPLEMENTED("hdcp1-mmu", 0xfddd0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("spdif-tx3", 0xfdde0000, 32 * KiB),
    RK3588_UNIMPLEMENTED("spdif-tx4", 0xfdde8000, 32 * KiB),
    RK3588_UNIMPLEMENTED("i2s5", 0xfddf0000, 16 * KiB),
    RK3588_UNIMPLEMENTED("i2s6", 0xfddf4000, 16 * KiB),
    RK3588_UNIMPLEMENTED("i2s7", 0xfddf8000, 16 * KiB),
    RK3588_UNIMPLEMENTED("i2s9", 0xfddfc000, 16 * KiB),
    RK3588_UNIMPLEMENTED("i2s10", 0xfde00000, 16 * KiB),
    RK3588_UNIMPLEMENTED("spdif-rx0", 0xfde08000, 32 * KiB),
    RK3588_UNIMPLEMENTED("spdif-rx1", 0xfde10000, 32 * KiB),
    RK3588_UNIMPLEMENTED("spdif-rx2", 0xfde18000, 32 * KiB),
    RK3588_UNIMPLEMENTED("dsi-host0", 0xfde20000, 64 * KiB),
    RK3588_UNIMPLEMENTED("dsi-host1", 0xfde30000, 64 * KiB),
    RK3588_UNIMPLEMENTED("hdcp0", 0xfde40000, 32 * KiB),
    RK3588_UNIMPLEMENTED("hdcp0-trng", 0xfde48000, 32 * KiB),
    RK3588_UNIMPLEMENTED("dp0", 0xfde50000, 64 * KiB),
    RK3588_UNIMPLEMENTED("dp1", 0xfde60000, 64 * KiB),
    RK3588_UNIMPLEMENTED("hdcp1", 0xfde70000, 32 * KiB),
    RK3588_UNIMPLEMENTED("hdcp1-trng", 0xfde78000, 32 * KiB),
    RK3588_UNIMPLEMENTED("hdmi-tx0", 0xfde80000, 128 * KiB),
    RK3588_UNIMPLEMENTED("hdmi-tx1", 0xfdea0000, 128 * KiB),
    RK3588_UNIMPLEMENTED("edp0", 0xfdec0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("edp1", 0xfded0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("hdmi-rx", 0xfdee0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("interconnect", 0xfdf30000, 896 * KiB),
    RK3588_UNIMPLEMENTED("ahb2apb", 0xfe128000, 32 * KiB),
    RK3588_UNIMPLEMENTED("pcie3x4-apb", 0xfe150000, 64 * KiB),
    RK3588_UNIMPLEMENTED("pcie3x2-apb", 0xfe160000, 64 * KiB),
    RK3588_UNIMPLEMENTED("pcie2x1l0-apb", 0xfe170000, 64 * KiB),
    RK3588_UNIMPLEMENTED("pcie2x1l1-apb", 0xfe180000, 64 * KiB),
    RK3588_UNIMPLEMENTED("pcie2x1l2-apb", 0xfe190000, 64 * KiB),
    RK3588_UNIMPLEMENTED("gmac0", 0xfe1b0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("gmac1", 0xfe1c0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("sata0", 0xfe210000, 64 * KiB),
    RK3588_UNIMPLEMENTED("sata1", 0xfe220000, 64 * KiB),
    RK3588_UNIMPLEMENTED("sata2", 0xfe230000, 64 * KiB),
    RK3588_UNIMPLEMENTED("sdmmc", 0xfe2c0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("sdio", 0xfe2d0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("emmc", 0xfe2e0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("crypto-ns", 0xfe370000, 32 * KiB),
    RK3588_UNIMPLEMENTED("trng-ns", 0xfe378000, 32 * KiB),
    RK3588_UNIMPLEMENTED("i2s0", 0xfe470000, 64 * KiB),
    RK3588_UNIMPLEMENTED("i2s1", 0xfe480000, 64 * KiB),
    RK3588_UNIMPLEMENTED("i2s2", 0xfe490000, 64 * KiB),
    RK3588_UNIMPLEMENTED("i2s3", 0xfe4a0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("pdm0", 0xfe4b0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("pdm1", 0xfe4c0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("vad", 0xfe4d0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("spdif-tx0", 0xfe4e0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("spdif-tx1", 0xfe4f0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("acdcdig-dsm", 0xfe500000, 64 * KiB),
    RK3588_UNIMPLEMENTED("spinlock", 0xfe5a0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("dmac0", 0xfea10000, 64 * KiB),
    RK3588_UNIMPLEMENTED("dmac1", 0xfea30000, 64 * KiB),
    RK3588_UNIMPLEMENTED("can0", 0xfea50000, 64 * KiB),
    RK3588_UNIMPLEMENTED("can1", 0xfea60000, 64 * KiB),
    RK3588_UNIMPLEMENTED("can2", 0xfea70000, 64 * KiB),
    RK3588_UNIMPLEMENTED("decompress", 0xfea80000, 64 * KiB),
    RK3588_UNIMPLEMENTED("i2c1", 0xfea90000, 64 * KiB),
    RK3588_UNIMPLEMENTED("i2c2", 0xfeaa0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("i2c3", 0xfeab0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("i2c4", 0xfeac0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("i2c5", 0xfead0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("timer-ns0", 0xfeae0000, 32 * KiB),
    RK3588_UNIMPLEMENTED("timer-ns1", 0xfeae8000, 32 * KiB),
    RK3588_UNIMPLEMENTED("wdt-ns", 0xfeaf0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("spi0", 0xfeb00000, 64 * KiB),
    RK3588_UNIMPLEMENTED("spi1", 0xfeb10000, 64 * KiB),
    RK3588_UNIMPLEMENTED("spi2", 0xfeb20000, 64 * KiB),
    RK3588_UNIMPLEMENTED("spi3", 0xfeb30000, 64 * KiB),
    RK3588_UNIMPLEMENTED("pwm1", 0xfebd0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("pwm2", 0xfebe0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("pwm3", 0xfebf0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("tsadc", 0xfec00000, 64 * KiB),
    RK3588_UNIMPLEMENTED("saradc", 0xfec10000, 64 * KiB),
    RK3588_UNIMPLEMENTED("gpio1", 0xfec20000, 64 * KiB),
    RK3588_UNIMPLEMENTED("gpio2", 0xfec30000, 64 * KiB),
    RK3588_UNIMPLEMENTED("gpio3", 0xfec40000, 64 * KiB),
    RK3588_UNIMPLEMENTED("gpio4", 0xfec50000, 64 * KiB),
    RK3588_UNIMPLEMENTED("mailbox0", 0xfec60000, 64 * KiB),
    RK3588_UNIMPLEMENTED("mailbox1", 0xfec70000, 64 * KiB),
    RK3588_UNIMPLEMENTED("i2c6", 0xfec80000, 64 * KiB),
    RK3588_UNIMPLEMENTED("i2c7", 0xfec90000, 64 * KiB),
    RK3588_UNIMPLEMENTED("i2c8", 0xfeca0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("spi4", 0xfecb0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("mailbox2", 0xfece0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("intmux-pmu", 0xfecf0000, 32 * KiB),
    RK3588_UNIMPLEMENTED("dmac2", 0xfed10000, 64 * KiB),
    RK3588_UNIMPLEMENTED("hdptx-phy0", 0xfed60000, 64 * KiB),
    RK3588_UNIMPLEMENTED("hdptx-phy1", 0xfed70000, 64 * KiB),
    RK3588_UNIMPLEMENTED("usbdp-phy0", 0xfed80000, 64 * KiB),
    RK3588_UNIMPLEMENTED("usbdp-phy1", 0xfed90000, 64 * KiB),
    RK3588_UNIMPLEMENTED("mipi-cd-phy0", 0xfeda0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("mipi-cd-phy1", 0xfedb0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("mipi-csi-dphy0", 0xfedc0000, 32 * KiB),
    RK3588_UNIMPLEMENTED("mipi-csi-dphy1", 0xfedc8000, 32 * KiB),
    RK3588_UNIMPLEMENTED("hdmi-rx-phy", 0xfede0000, 64 * KiB),
    RK3588_UNIMPLEMENTED("combo-pipe-phy0", 0xfee00000, 64 * KiB),
    RK3588_UNIMPLEMENTED("combo-pipe-phy1", 0xfee10000, 64 * KiB),
    RK3588_UNIMPLEMENTED("combo-pipe-phy2", 0xfee20000, 64 * KiB),
    RK3588_UNIMPLEMENTED("pcie3-phy", 0xfee80000, 512 * KiB),
    RK3588_UNIMPLEMENTED("pcie3x4-memory", 0x900000000ULL, 1 * GiB),
    RK3588_UNIMPLEMENTED("pcie3x2-memory", 0x940000000ULL, 1 * GiB),
    RK3588_UNIMPLEMENTED("pcie2x1l0-memory", 0x980000000ULL, 1 * GiB),
    RK3588_UNIMPLEMENTED("pcie2x1l1-memory", 0x9c0000000ULL, 1 * GiB),
    RK3588_UNIMPLEMENTED("pcie2x1l2-memory", 0xa00000000ULL, 1 * GiB),
    RK3588_UNIMPLEMENTED("pcie3x4-dbi-high", 0xa40000000ULL, 4 * MiB),
    RK3588_UNIMPLEMENTED("pcie3x2-dbi-high", 0xa40400000ULL, 4 * MiB),
    RK3588_UNIMPLEMENTED("pcie2x1l0-dbi-high", 0xa40800000ULL, 4 * MiB),
    RK3588_UNIMPLEMENTED("pcie2x1l1-dbi-high", 0xa40c00000ULL, 4 * MiB),
    RK3588_UNIMPLEMENTED("pcie2x1l2-dbi-high", 0xa41000000ULL, 4 * MiB),
    { }
};

#undef RK3588_UNIMPLEMENTED

/* The RK3588 CPU map has one A55 quad cluster and two A76 dual clusters. */
static const struct {
    unsigned int num_cpus;
    const char *cpu_type;
} rk3588_cpu_clusters[] = {
    [RK3588_CLUSTER_A55] = {
        .num_cpus = RK3588_A55_CPUS,
        .cpu_type = ARM_CPU_TYPE_NAME("cortex-a55"),
    },
    [RK3588_CLUSTER_A76_0] = {
        .num_cpus = RK3588_A76_CPUS_PER_CLUSTER,
        .cpu_type = ARM_CPU_TYPE_NAME("cortex-a76"),
    },
    [RK3588_CLUSTER_A76_1] = {
        .num_cpus = RK3588_A76_CPUS_PER_CLUSTER,
        .cpu_type = ARM_CPU_TYPE_NAME("cortex-a76"),
    },
};

G_STATIC_ASSERT(ARRAY_SIZE(rk3588_cpu_clusters) == RK3588_CLUSTER_COUNT);

static bool rk3588_soc_create_gic(RK3588SoCState *s, Error **errp)
{
    DeviceState *gicdev = DEVICE(&s->gic);
    SysBusDevice *gicsbd = SYS_BUS_DEVICE(gicdev);
    QList *redist_region_count = qlist_new();

    qdev_prop_set_uint32(gicdev, "num-cpu", RK3588_NUM_CPUS);
    qdev_prop_set_uint32(gicdev, "num-irq", RK3588_GIC_NUM_IRQS);
    qlist_append_int(redist_region_count, RK3588_NUM_CPUS);
    qdev_prop_set_array(gicdev, "redist-region-count", redist_region_count);
    object_property_set_link(OBJECT(gicdev), "sysmem",
                             OBJECT(s->memory), &error_abort);

    if (!sysbus_realize(gicsbd, errp)) {
        return false;
    }

    memory_region_add_subregion(s->memory,
        rk3588_memmap[RK3588_DEV_GIC_DIST].base,
        sysbus_mmio_get_region(gicsbd, 0));
    memory_region_add_subregion(s->memory,
        rk3588_memmap[RK3588_DEV_GIC_REDIST].base,
        sysbus_mmio_get_region(gicsbd, 1));

    for (unsigned int i = 0; i < RK3588_NUM_CPUS; i++) {
        DeviceState *cpudev = DEVICE(&s->cpu[i]);
        int intidbase = RK3588_GIC_NUM_IRQS - GIC_INTERNAL + (i * GIC_INTERNAL);
        static const int timer_irqs[] = {
            [GTIMER_PHYS] = ARCH_TIMER_NS_EL1_IRQ,
            [GTIMER_VIRT] = ARCH_TIMER_VIRT_IRQ,
            [GTIMER_HYP] = ARCH_TIMER_NS_EL2_IRQ,
            [GTIMER_SEC] = ARCH_TIMER_S_EL1_IRQ,
            [GTIMER_HYPVIRT] = ARCH_TIMER_NS_EL2_VIRT_IRQ,
        };

        for (unsigned int j = 0; j < ARRAY_SIZE(timer_irqs); j++) {
            qdev_connect_gpio_out(cpudev, j,
                                  qdev_get_gpio_in(gicdev,
                                                   intidbase + timer_irqs[j]));
        }

        qdev_connect_gpio_out_named(cpudev, "gicv3-maintenance-interrupt", 0,
                                    qdev_get_gpio_in(gicdev,
                                                     intidbase +
                                                     ARCH_GIC_MAINT_IRQ));
        qdev_connect_gpio_out_named(cpudev, "pmu-interrupt", 0,
                                    qdev_get_gpio_in(gicdev,
                                                     intidbase +
                                                     VIRTUAL_PMU_IRQ));

        sysbus_connect_irq(gicsbd, i,
                           qdev_get_gpio_in(cpudev, ARM_CPU_IRQ));
        sysbus_connect_irq(gicsbd, i + RK3588_NUM_CPUS,
                           qdev_get_gpio_in(cpudev, ARM_CPU_FIQ));
        sysbus_connect_irq(gicsbd, i + 2 * RK3588_NUM_CPUS,
                           qdev_get_gpio_in(cpudev, ARM_CPU_VIRQ));
        sysbus_connect_irq(gicsbd, i + 3 * RK3588_NUM_CPUS,
                           qdev_get_gpio_in(cpudev, ARM_CPU_VFIQ));
    }

    return true;
}

static bool rk3588_soc_create_cru(RK3588SoCState *s, Error **errp)
{
    SysBusDevice *cru = SYS_BUS_DEVICE(s->cru);

    if (!sysbus_realize(cru, errp)) {
        return false;
    }

    memory_region_add_subregion(s->memory,
        rk3588_memmap[RK3588_DEV_CRU].base,
        sysbus_mmio_get_region(cru, 0));

    return true;
}

static bool rk3588_soc_create_otp(RK3588SoCState *s, Error **errp)
{
    SysBusDevice *otp = SYS_BUS_DEVICE(s->otp);

    if (!sysbus_realize(otp, errp)) {
        return false;
    }

    memory_region_add_subregion(s->memory,
        rk3588_memmap[RK3588_DEV_OTP].base,
        sysbus_mmio_get_region(otp, 0));

    return true;
}

static bool rk3588_soc_create_sfc(RK3588SoCState *s, Error **errp)
{
    SysBusDevice *sfc = SYS_BUS_DEVICE(s->sfc);

    object_property_set_link(OBJECT(s->sfc), "dma-memory",
                             OBJECT(s->memory), &error_abort);
    if (!sysbus_realize(sfc, errp)) {
        return false;
    }

    memory_region_add_subregion(s->memory,
        rk3588_memmap[RK3588_DEV_SFC].base,
        sysbus_mmio_get_region(sfc, 0));
    sysbus_connect_irq(sfc, 0,
                       qdev_get_gpio_in(DEVICE(&s->gic), RK3588_SFC_SPI));

    return true;
}

static bool rk3588_soc_create_scmi(RK3588SoCState *s, Error **errp)
{
    SysBusDevice *scmi = SYS_BUS_DEVICE(s->scmi);

    if (!sysbus_realize(scmi, errp)) {
        return false;
    }

    memory_region_add_subregion_overlap(s->memory,
        RK3588_SCMI_SHMEM_BASE,
        rk3588_scmi_get_shmem(RK3588_SCMCI(s->scmi)), 1);

    return true;
}

static bool rk3588_soc_create_uart(RK3588SoCState *s, Error **errp)
{
    for (unsigned int i = RK3588_FIRST_UART; i < RK3588_NUM_UARTS; i++) {
        SysBusDevice *uart = SYS_BUS_DEVICE(&s->uart[i]);
        unsigned int n = i - RK3588_FIRST_UART;

        qdev_prop_set_uint32(DEVICE(uart), "baudbase", RK3588_UART_BAUD_BASE);
        if (!sysbus_realize(uart, errp)) {
            return false;
        }

        memory_region_add_subregion(s->memory,
            rk3588_memmap[RK3588_DEV_UART1 + n].base,
            sysbus_mmio_get_region(uart, 0));
        sysbus_connect_irq(uart, 0,
                           qdev_get_gpio_in(DEVICE(&s->gic),
                                            RK3588_UART1_SPI + n));
    }

    return true;
}

static void rk3588_soc_realize(DeviceState *dev, Error **errp)
{
    RK3588SoCState *s = RK3588_SOC(dev);

    if (!s->memory) {
        error_setg(errp, "rk3588: memory link is required");
        return;
    }

    for (unsigned int c = 0; c < RK3588_CLUSTER_COUNT; c++) {
        if (!qdev_realize(DEVICE(&s->cluster[c]), NULL, errp)) {
            return;
        }
    }

    for (unsigned int n = 0; n < RK3588_NUM_CPUS; n++) {
        ARMCPU *cpu = &s->cpu[n];
        uint64_t mpidr = arm_build_mp_affinity(n, RK3588_MPIDR_AFF0_PER_AFF1);

        CPU(cpu)->cpu_index = n;
        object_property_set_int(OBJECT(cpu), "mp-affinity", mpidr,
                                &error_abort);
        object_property_set_int(OBJECT(cpu), "cntfrq", RK3588_CNTFRQ,
                                &error_abort);
        object_property_set_link(OBJECT(cpu), "memory",
                                 OBJECT(s->memory), &error_abort);
        if (n > 0) {
            object_property_set_bool(OBJECT(cpu), "start-powered-off", true,
                                     &error_abort);
        }

        if (!qdev_realize(DEVICE(cpu), NULL, errp)) {
            return;
        }
    }

    if (!rk3588_soc_create_gic(s, errp) ||
        !rk3588_soc_create_cru(s, errp) ||
        !rk3588_soc_create_otp(s, errp) ||
        !rk3588_soc_create_sfc(s, errp) ||
        !rk3588_soc_create_scmi(s, errp) ||
        !rk3588_soc_create_uart(s, errp)) {
        return;
    }

    create_unimplemented_devices(OBJECT(s), s->memory, rk3588_unimpl_devices);
}

static void rk3588_soc_instance_init(Object *obj)
{
    RK3588SoCState *s = RK3588_SOC(obj);
    unsigned int n = 0;

    for (unsigned int c = 0; c < RK3588_CLUSTER_COUNT; c++) {
        g_autofree char *cluster_name = g_strdup_printf("cluster%u", c);

        object_initialize_child(obj, cluster_name, &s->cluster[c],
                                TYPE_CPU_CLUSTER);
        qdev_prop_set_uint32(DEVICE(&s->cluster[c]), "cluster-id", c);

        for (unsigned int i = 0; i < rk3588_cpu_clusters[c].num_cpus; i++) {
            g_autofree char *name = g_strdup_printf("cpu%u", n);

            object_initialize_child(OBJECT(&s->cluster[c]), name,
                                    &s->cpu[n],
                                    rk3588_cpu_clusters[c].cpu_type);
            n++;
        }
    }

    object_initialize_child(obj, "gic", &s->gic, TYPE_ARM_GICV3);

    for (unsigned int i = RK3588_FIRST_UART; i < RK3588_NUM_UARTS; i++) {
        g_autofree char *name = g_strdup_printf("uart%u", i);
        g_autofree char *alias = g_strdup_printf("uart%u-chardev", i);

        object_initialize_child(obj, name, &s->uart[i], TYPE_DW8250);
        object_property_add_alias(obj, alias, OBJECT(&s->uart[i]),
                                  "chardev");
    }

    s->cru = qdev_new("rockchip-cru");
    object_property_add_child(obj, "cru", OBJECT(s->cru));
    object_unref(OBJECT(s->cru));

    s->otp = qdev_new("rockchip-otp");
    object_property_add_child(obj, "otp", OBJECT(s->otp));
    object_unref(OBJECT(s->otp));

    s->sfc = qdev_new("rockchip-sfc");
    object_property_add_child(obj, "sfc", OBJECT(s->sfc));
    object_unref(OBJECT(s->sfc));

    s->scmi = qdev_new(TYPE_RK3588_SCMCI);
    object_property_add_child(obj, "scmi", OBJECT(s->scmi));
    object_unref(OBJECT(s->scmi));
}

static const Property rk3588_soc_properties[] = {
    DEFINE_PROP_LINK("memory", RK3588SoCState, memory, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static const VMStateDescription vmstate_rk3588_soc = {
    .name = TYPE_RK3588_SOC,
    .unmigratable = true,
};

static void rk3588_soc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = rk3588_soc_realize;
    dc->desc = "Rockchip RK3588";
    dc->vmsd = &vmstate_rk3588_soc;
    dc->user_creatable = false;
    device_class_set_props(dc, rk3588_soc_properties);
}

static const TypeInfo rk3588_soc_typeinfo = {
    .name = TYPE_RK3588_SOC,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(RK3588SoCState),
    .class_init = rk3588_soc_class_init,
    .instance_init = rk3588_soc_instance_init,
};

static void rk3588_soc_register_types(void)
{
    type_register_static(&rk3588_soc_typeinfo);
}

type_init(rk3588_soc_register_types)
