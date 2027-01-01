/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * annibale_fp_waffle.h - OnePlus 12 (waffle, SM8650) fingerprint hardware
 * profile captured from a live PJD110 unit (ColorOS 16, BP2A.250605.015,
 * project 22825) through /sys/firmware/devicetree/base and the stock
 * oplus_bsp_uff_fp_driver sysfs.
 *
 * This header records the platform facts a kernel transport needs. It is not
 * yet wired into a driver: the OnePlus 12 sensor is a Goodix G7s optical UFF
 * (persist.vendor.fingerprint.fp_id = G_OPTICAL_G7s_uff, package
 * v04.00.01.35_BOE) whose SPI transfers are issued by a Qualcomm TEE "spi TA"
 * loaded from the userspace HAL, not by a Linux spi_device. The device tree
 * has no fingerprint child under any QUP SPI controller (only the Synaptics
 * touchscreen synaptics_tcm_hbp@0 and the IR consumerIr@0); the kernel only
 * sees the UFF control node /dev/fingerprint_dev (FP_IOC_* magic 'O') plus
 * TP notifier / netlink events.
 *
 * Device tree facts (/soc/fingerprint_dev, compatible "oplus,fp_spi"):
 *   ldo-config            <3008000 3008000 150000>   (uV, uV, headroom uV)
 *   ldo-supply            phandle -> rpmh-regulator-ldob14/regulator-pm-humu-l14
 *   power-mode            1 (ldo), power_source_1: power-name "ldo", delay 0
 *   pinctrl-0             2 states: fp_irq_gpio_default, fp_reset_gpio_default
 *   notify_tpinfo_flag    1
 *   uff,gpio_irq          <TLMM phandle 0xc5, 92, GPIO_ACTIVE_HIGH>
 *   uff,gpio_reset        <TLMM phandle 0xc5, 89, flags 0>
 *   interrupts            <92 0> (TLMM GPIO 92 -> GIC, label "oplusfp")
 * Runtime regulator: /sys/class/regulator/regulator.38 name pm_humu_l14,
 *   state enabled, microvolts 3008000.
 */
#ifndef _ANNIBALE_FP_WAFFLE_H_
#define _ANNIBALE_FP_WAFFLE_H_

#define ANNIBALE_FP_WAFFLE_COMPATIBLE   "oplus,fp_spi"
#define ANNIBALE_FP_WAFFLE_MODULE       "oplus_bsp_uff_fp_driver"
#define ANNIBALE_FP_WAFFLE_DEVNODE      "/dev/fingerprint_dev"
#define ANNIBALE_FP_WAFFLE_IOCTL_MAGIC  'O'

/* TLMM (f000000.pinctrl) pins owned by soc:fingerprint_dev, function gpio. */
#define ANNIBALE_FP_WAFFLE_TLMM_PHYS    0x0f100000UL
#define ANNIBALE_FP_WAFFLE_GPIO_RESET   89u
#define ANNIBALE_FP_WAFFLE_GPIO_IRQ     92u
#define ANNIBALE_FP_WAFFLE_IRQ_TRIGGER  "edge"
#define ANNIBALE_FP_WAFFLE_IRQ_NAME     "oplusfp"

/* RPMh LDOB14 (PM HUMU L14), 3.008 V fixed, no extra headroom needed. */
#define ANNIBALE_FP_WAFFLE_LDO_NAME     "ldob14"
#define ANNIBALE_FP_WAFFLE_LDO_UV       3008000u
#define ANNIBALE_FP_WAFFLE_LDO_MIN_UV   3008000u
#define ANNIBALE_FP_WAFFLE_LDO_MAX_UV   3008000u
#define ANNIBALE_FP_WAFFLE_LDO_HEADROOM_UV 150000u
#define ANNIBALE_FP_WAFFLE_POWER_DELAY_MS  0u
#define ANNIBALE_FP_WAFFLE_NOTIFY_TPINFO   1u

/* Sensors on this unit reported by stock userspace properties. */
#define ANNIBALE_FP_WAFFLE_SENSOR_ID    "G_OPTICAL_G7s_uff"
#define ANNIBALE_FP_WAFFLE_SENSOR_TYPE  "optical"
#define ANNIBALE_FP_WAFFLE_SENSOR_LOC   "720::2353"      /* x::y, panel pixels */
#define ANNIBALE_FP_WAFFLE_SENSOR_ROT   "77.5"

/*
 * TEE TA probe (read-only, adb + KernelSU root, 2027-01-01):
 *   - TA image present: /vendor/firmware_mnt/image/fingerpr.mdt + .b00..b08
 *     (GUID-named TAs alongside; no separate "spi" or "goodix" image name)
 *   - TEE device exposed: /dev/smcinvoke (system:drmrpc, 0660); /dev/qseecom
 *     is absent on Android 16 / QSEECom replaced by SMCInvoke
 *   - HAL: /odm/bin/hw/vendor.oplus.hardware.biometrics.fingerprint@2.1-service_uff
 *     + libQSEEComAPI.so / vendor.qti.hardware.qseecom-V1-ndk.so
 * Consequence: Touch ID needs either an iOS-side SMCInvoke TEE client able to
 * load the signed Android fingerprint TA and speak its command protocol, or a
 * clean-room Goodix G7s transport + matching stack. Both are multi-week
 * reverse-engineering efforts; the QFS4008 (K90) path stays gated off.
 */
#endif /* _ANNIBALE_FP_WAFFLE_H_ */
