#ifndef _WAFFLE_BOOT_DEFAULTS_H
#define _WAFFLE_BOOT_DEFAULTS_H

/*
 * Stable kernel-only boot-args for OnePlus 12 (waffle / SM8650 / iOS 26 23G90).
 * Activated explicitly when the payload command line carries boot_defaults=2
 * (PE_parse_boot_default in pexpert/gen/bootargs.c). K90 (boot_defaults=1 or
 * omitted) continues to read ANNIBALE_BOOT_DEFAULTS exclusively.
 *
 * Any token present on the payload command line overrides this list.
 * Tokens read by xnuloader (cpus=, bootcpu=, ufs=, ufs_native=, pcie=, cam=,
 * waffle_cam_dev=, torch=, autounlock=) or userland via sysctl("kern.bootargs")
 * (root_apfs=, launchd_unsecure_cache=, dl_max=, island_w=, island_h=,
 * island_top=) MUST stay on the payload command line.
 */
#define WAFFLE_BOOT_DEFAULTS \
	"cpufreq=1 fb_dcs=4 buttons=1 touchscreen=1 trikey=3 qbg=2 grip=1 " \
	"fb_flip=2 fb_hz=120 fb_ca_hz=120 fb_vrr=2 fb_panel_sleep=1 touch_sleep=1 " \
	"adreno8=23 adreno8_keep=1 adreno8_secure_preflight=4 adreno8_speed=12 adreno8_inflight=8 " \
	"gpu_recover=1 gpu_tail=2 metal=1 gpu_cached=1 gpu_coherent=1 " \
	"fbwidth=1200 fbheight=2640 fbpitch=460 fb_threads=4 fb_idle_probe=3 " \
	"waffle_audio=1 waffle_sensors=1 surf_rowalign=512 waffle_battmgr=1 " \
	"pcie_power=1 pcie_sleep_clock=board pcie_smps_hpm=1 pcie_bt_en=1 " \
	"pcie_aop_pdc=1 pcie_board=bdwlan.b0c wifi_mlo=1 wifi_station=1 wifi_ba=1 wifi_idle_poll_ms=10 wifi_lpi=3 bt=4 " \
	"ufs_native_auto_hibern8=2 psci_idle=1 waffle_epss_events=1 bb_radio_diag=1"

#endif /* _WAFFLE_BOOT_DEFAULTS_H */
