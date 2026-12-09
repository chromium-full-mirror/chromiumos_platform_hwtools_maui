/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#ifndef HMX_BBRAM_H_
#define HMX_BBRAM_H_

/*
 * Shared BBRAM record written by the RW Bootloader's early host-mux hook
 * (CONFIG_MAUI_EARLY_HOSTMUX) and read once at App start by host_mux.c.
 * The magic is written last by the hook and cleared by the App so a later
 * boot without the hook does not show stale data.
 *
 * BBRAM map (see also firmware/src/health.h):
 *   0..11   health / boot target
 *   12..15  EPLR retry (RO bootloader)
 *   16..35  this record
 *   0xbc..0xbf reserved by the IT8XXX2 BBRAM driver
 */
#define HMX_BBRAM_OFFSET_MAGIC 16
#define HMX_BBRAM_OFFSET_INFO 20 /* [7:0] action, [31:8] 0 */
#define HMX_BBRAM_OFFSET_CC 24 /* [15:0] CC1 mV, [31:16] CC2 mV */
#define HMX_BBRAM_OFFSET_VBUS 28 /* [15:0] VBUS mV, [31:16] RW uptime ms */
#define HMX_BBRAM_OFFSET_RO_TICKS 32 /* RO free-run timer at RW entry */
#define HMX_BBRAM_MAGIC 0x484D5831UL /* 'HMX1' */
#define HMX_BBRAM_TICK_HZ 32768U

enum hmx_action {
	HMX_ACT_NONE = 0,
	HMX_ACT_NO_HOST = 1, /* VBUS below threshold */
	HMX_ACT_CC_INVALID = 2, /* none or both CC lines active */
	HMX_ACT_ADC_ERROR = 3,
	HMX_ACT_GPIO_ERROR = 4,
	HMX_ACT_CC2_DEFAULT = 5, /* power-up SEL already right */
	HMX_ACT_CC1_RESET = 6, /* hub reset with SEL corrected */
	HMX_ACT_CC1_ALREADY = 7, /* SEL already driven for CC1 */
	HMX_ACT_ADC_TIMEOUT = 8,
};

#endif /* HMX_BBRAM_H_ */
