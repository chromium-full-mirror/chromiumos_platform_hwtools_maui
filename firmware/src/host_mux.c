/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include "adc.h"
#include "gpio.h"
#include "host_mux.h"

#ifdef CONFIG_MAUI_HOST_MUX_HUB_REENUM
#include "bypass.h"
#include "h2h.h"
#endif

#if defined(CONFIG_MAUI_HOST_MUX_HUB_REENUM) && \
	DT_NODE_EXISTS(DT_NODELABEL(bbram)) && IS_ENABLED(CONFIG_BBRAM)
#include <zephyr/drivers/bbram.h>
#define HOST_MUX_HAVE_RW_RECORD 1
#endif

#include <errno.h>
#include <stdbool.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>

LOG_MODULE_REGISTER(host_mux);

/* Mux Selection States */
#define MUX_SEL_NORMAL (IS_ENABLED(CONFIG_HOST_MUX_SEL_INVERTED) ? 1 : 0)
#define MUX_SEL_FLIP (IS_ENABLED(CONFIG_HOST_MUX_SEL_INVERTED) ? 0 : 1)

/*
 * VBUS threshold (4.0V minimum for valid USB VBUS)
 * Use 2000 as there is voltage divider there.
 */
#define VBUS_MIN_THRESH_MV 2000

/* Internal Driver States */
enum host_mux_state {
	STATE_INITIAL = 0,
	STATE_DISCONNECTED,
	STATE_CONNECTED_NORMAL,
	STATE_CONNECTED_FLIP,
	/*
	 * Sample-only value: both CC lines above the threshold. It never
	 * becomes the applied state; a stable "both active" reading keeps
	 * whatever is applied instead of resetting the hub.
	 */
	STATE_INVALID,
};

#ifdef CONFIG_MAUI_HOST_MUX_HUB_REENUM
/*
 * The host hub (TUSB8041) runs from ~10 ms after power-up on its own, with
 * the host mux at its strap default (SEL=0 = CC2 path, OEn enabled). The
 * MCU has no SuperSpeed link-status signal: the hub's SS_UP/HS_UP pins only
 * become status outputs when stsOutputEn (reg 0xF0 bit 4) is set over
 * EEPROM/SMBus, and it resets to 0, so the pins are tri-stated and read the
 * 10k strap pull-ups (always 1). Decisions are therefore taken on SEL vs CC
 * only, and the hub is reset only when SEL has to change:
 *
 *  - First valid orientation after App start:
 *      SEL already matches CC (CC2 on a cold boot, or whatever an earlier
 *      boot stage selected)                  -> nothing is touched.
 *      SEL must change                       -> hub reset with the new SEL.
 *  - Host attached after DISCONNECTED: the hub has been held in reset, so
 *    set SEL and release it once.
 *  - Orientation change without a disconnect -> hub reset with the new SEL.
 *
 * Hub reset/release, as a delayable-work state machine on the system
 * workqueue (never blocks beyond the 10 ms settle in h2h_reset_release()):
 *   [hold PL27A1] + HUB_RESET_L, set SEL, OE on --HUB_RESET_MS--> release hub
 *   --H2H_RELEASE_DELAY_MS--> [release PL27A1]
 * The PL27A1 is detached by the hub reset anyway; holding it until the hub
 * has had time to train its SuperSpeed upstream makes it attach once, behind
 * an SS hub. With HOST_MUX_H2H_RELEASE_DELAY_MS=0 it is not held at all.
 */
enum reenum_step {
	REENUM_IDLE = 0,
	REENUM_HUB_UP,
	REENUM_H2H_UP,
};

enum reenum_result {
	REENUM_RESULT_NONE = 0,
	REENUM_RESULT_SKIPPED,
	REENUM_RESULT_DONE,
	REENUM_RESULT_ABORTED,
};
#endif /* CONFIG_MAUI_HOST_MUX_HUB_REENUM */

#ifdef HOST_MUX_HAVE_RW_RECORD
/*
 * Record written to BBRAM by the RW Bootloader's early host-mux hook
 * (CONFIG_MAUI_EARLY_HOSTMUX) on every boot, magic written last. Read once at
 * App start, then the magic is cleared so a later boot without the hook does
 * not show stale data. Must match HMX_BBRAM_* in it82002_mcuboot_hook.c.
 *
 * BBRAM map (see also health.h): 0..11 health/boot target, 12..15 EPLR retry
 * (bootloader), 16..35 this record. 0xbc..0xbf belong to the IT8XXX2 driver.
 */
#define RW_REC_OFF_MAGIC 16
#define RW_REC_OFF_INFO 20 /* [7:0] action */
#define RW_REC_OFF_CC 24 /* [15:0] CC1 mV, [31:16] CC2 mV */
#define RW_REC_OFF_VBUS_UPTIME 28 /* [15:0] VBUS mV, [31:16] RW uptime ms */
#define RW_REC_OFF_RO_TICKS 32 /* RO free-run timer at RW entry */
#define RW_REC_MAGIC 0x484D5831UL /* 'HMX1' */
#define RW_REC_TICK_HZ 32768U

/* Actions recorded by the RW hook (HMX_ACT_* in it82002_mcuboot_hook.c). */
enum rw_rec_action {
	RW_REC_ACT_NO_HOST = 1,
	RW_REC_ACT_CC_INVALID = 2,
	RW_REC_ACT_ADC_ERROR = 3,
	RW_REC_ACT_GPIO_ERROR = 4,
	RW_REC_ACT_CC2_DEFAULT = 5,
	RW_REC_ACT_CC1_RESET = 6,
	RW_REC_ACT_CC1_ALREADY = 7,
	RW_REC_ACT_ADC_TIMEOUT = 8,
};

struct rw_hook_record {
	bool valid;
	uint32_t info;
	uint32_t cc;
	uint32_t vbus_uptime;
	uint32_t ro_ticks;
};

static struct rw_hook_record rw_record;
#endif /* HOST_MUX_HAVE_RW_RECORD */

struct host_mux_data {
	struct k_timer drv_timer;
	struct k_work drv_wq;

	enum host_mux_state current_state; /* Currently applied state */
	enum host_mux_state candidate_state; /* State being debounced */
	int count;

	/* Last raw readings, for 'hostmux status'. */
	int last_cc1_mv;
	int last_cc2_mv;
	int last_vbus_mv;

#ifdef CONFIG_MAUI_HOST_MUX_HUB_REENUM
	struct k_work_delayable reenum_work;
	struct k_work reenum_request_work;
	enum reenum_step step;
	int sel; /* SEL value applied by the running sequence */

	/* Statistics / explanation for 'hostmux status'. */
	uint32_t hub_resets;
	uint32_t skips;
	enum reenum_result last_result;
	const char *last_reason;
	uint32_t last_action_ms; /* Uptime of the last decision */
#endif
};

static struct host_mux_data host_mux;
static bool host_mux_started;

/* Logic:
 * - Block connection until VBUS is present to avoid D+ back-drive on host PC.
 * - Normal Orientation: CC1 > Thresh, CC2 < Thresh, VBUS > 4V
 * - Flipped Orientation: CC2 > Thresh, CC1 < Thresh, VBUS > 4V
 * - Disconnected: Both CC < Thresh OR VBUS < 4V
 * - Both CC > Thresh: invalid; legacy mode treats it as disconnected, the
 *   re-enumeration mode keeps the applied state.
 */
static enum host_mux_state determine_state(int cc1_mv, int cc2_mv, int vbus_mv,
					   int cc_thresh)
{
	bool cc1_active = (cc1_mv > cc_thresh);
	bool cc2_active = (cc2_mv > cc_thresh);
	bool vbus_active = (vbus_mv > VBUS_MIN_THRESH_MV);

	/* If the host hasn't supplied VBUS yet, treat as disconnected */
	if (!vbus_active) {
		return STATE_DISCONNECTED;
	}

	if (cc1_active && !cc2_active) {
		return STATE_CONNECTED_NORMAL;
	} else if (!cc1_active && cc2_active) {
		return STATE_CONNECTED_FLIP;
	} else if (cc1_active && cc2_active) {
		return IS_ENABLED(CONFIG_MAUI_HOST_MUX_HUB_REENUM) ?
			       STATE_INVALID :
			       STATE_DISCONNECTED;
	}

	/* Both inactive */
	return STATE_DISCONNECTED;
}

static const char *state_name(enum host_mux_state state)
{
	switch (state) {
	case STATE_INITIAL:
		return "initial";
	case STATE_DISCONNECTED:
		return "disconnected";
	case STATE_CONNECTED_NORMAL:
		return "connected-normal (CC1)";
	case STATE_CONNECTED_FLIP:
		return "connected-flip (CC2)";
	case STATE_INVALID:
		return "invalid (both CC)";
	default:
		return "?";
	}
}

#ifdef CONFIG_MAUI_HOST_MUX_HUB_REENUM

static const char *reenum_step_name(enum reenum_step step)
{
	switch (step) {
	case REENUM_IDLE:
		return "idle";
	case REENUM_HUB_UP:
		return "hub-reset";
	case REENUM_H2H_UP:
		return "h2h-hold";
	default:
		return "?";
	}
}

static const char *reenum_result_name(enum reenum_result result)
{
	switch (result) {
	case REENUM_RESULT_NONE:
		return "none";
	case REENUM_RESULT_SKIPPED:
		return "skipped (no reset)";
	case REENUM_RESULT_DONE:
		return "hub released";
	case REENUM_RESULT_ABORTED:
		return "aborted";
	default:
		return "?";
	}
}

static void reenum_set_reason(struct host_mux_data *data, const char *reason)
{
	data->last_reason = reason;
	data->last_action_ms = k_uptime_get_32();
	LOG_INF("%s", reason);
}

/* Hub reset (or release, if already held) with @p sel. */
static void reenum_start_reset(struct host_mux_data *data, int sel,
			       const char *reason)
{
	if (data->step != REENUM_IDLE) {
		LOG_INF("Host mux sequence restarted (was in %s)",
			reenum_step_name(data->step));
	}

	data->sel = sel;
	reenum_set_reason(data, reason);

	if (CONFIG_HOST_MUX_H2H_RELEASE_DELAY_MS > 0) {
		(void)h2h_reset_hold(H2H_RESET_CLIENT_HOSTMUX);
	}
	/*
	 * An in-flight DUT-plug H2H cycle would bail out on a foreign hold
	 * without restoring the DUT mux outputs, and must not pulse the
	 * PL27A1 behind a hub in reset either; cancel it and restore them
	 * (same as h2h_flash). Both run on the system workqueue.
	 */
	bypass_cancel_h2h_cycle(true);
	gpio_set(GPIO_HUB_RESET_L, 1); /* Hold hub in reset (no-op if held) */
	gpio_set(GPIO_USB3_MUX_HOST_SEL_R, sel);
	gpio_set(GPIO_USB3_MUX_HOST_OE_R_L, 1); /* Enable Output */
	data->hub_resets++;
	data->step = REENUM_HUB_UP;
	k_work_reschedule(&data->reenum_work,
			  K_MSEC(CONFIG_HOST_MUX_HUB_RESET_MS));
}

/* Cancel a running sequence without touching the hub (caller decides). */
static void reenum_cancel(struct host_mux_data *data)
{
	(void)k_work_cancel_delayable(&data->reenum_work);
	if (data->step != REENUM_IDLE) {
		data->last_result = REENUM_RESULT_ABORTED;
		data->step = REENUM_IDLE;
	}
}

static void reenum_work_cb(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct host_mux_data *data =
		CONTAINER_OF(dwork, struct host_mux_data, reenum_work);

	switch (data->step) {
	case REENUM_HUB_UP:
		gpio_set(GPIO_HUB_RESET_L, 0); /* Take Hub out of reset */
		if (CONFIG_HOST_MUX_H2H_RELEASE_DELAY_MS > 0) {
			data->step = REENUM_H2H_UP;
			k_work_reschedule(
				dwork,
				K_MSEC(CONFIG_HOST_MUX_H2H_RELEASE_DELAY_MS));
		} else {
			data->step = REENUM_IDLE;
			data->last_result = REENUM_RESULT_DONE;
			LOG_INF("Host hub released (SEL=%d)", data->sel);
		}
		break;

	case REENUM_H2H_UP:
		/* Sleeps 10 ms internally when it actually deasserts reset. */
		(void)h2h_reset_release(H2H_RESET_CLIENT_HOSTMUX);
		data->step = REENUM_IDLE;
		data->last_result = REENUM_RESULT_DONE;
		LOG_INF("Host hub released (SEL=%d), PL27A1 released",
			data->sel);
		break;

	case REENUM_IDLE:
	default:
		break;
	}
}

static int state_sel(enum host_mux_state state)
{
	return (state == STATE_CONNECTED_NORMAL) ? MUX_SEL_NORMAL :
						   MUX_SEL_FLIP;
}

static void reenum_request_cb(struct k_work *work)
{
	struct host_mux_data *data =
		CONTAINER_OF(work, struct host_mux_data, reenum_request_work);

	if (data->current_state == STATE_CONNECTED_NORMAL ||
	    data->current_state == STATE_CONNECTED_FLIP) {
		reenum_start_reset(data, state_sel(data->current_state),
				   "Hub reset: requested from shell");
	} else {
		LOG_WRN("Re-enumeration requested but host is %s",
			state_name(data->current_state));
	}
}

static void host_mux_apply_state(struct host_mux_data *data,
				 enum host_mux_state prev,
				 enum host_mux_state state)
{
	switch (state) {
	case STATE_CONNECTED_NORMAL:
	case STATE_CONNECTED_FLIP: {
		int sel = state_sel(state);

		LOG_INF("Connected %s", state == STATE_CONNECTED_NORMAL ?
						"Normal (CC1)" :
						"Flip (CC2)");
		if (prev == STATE_DISCONNECTED) {
			/* Hub has been held in reset: release it once. */
			reenum_start_reset(
				data, sel,
				"Hub release: host attached while hub was held in reset");
		} else if (prev == STATE_INITIAL &&
			   gpio_get(GPIO_USB3_MUX_HOST_SEL_R) == sel) {
			/* Make sure the mux drives (no-op on the boot state).
			 */
			gpio_set(GPIO_USB3_MUX_HOST_OE_R_L, 1);
			data->skips++;
			data->last_result = REENUM_RESULT_SKIPPED;
			reenum_set_reason(
				data,
				"No reset: SEL already matches CC (hub left as booted)");
		} else if (prev == STATE_INITIAL) {
			reenum_start_reset(
				data, sel,
				"Hub reset: SEL must change for this orientation (App start)");
		} else {
			reenum_start_reset(
				data, sel,
				"Hub reset: orientation changed without disconnect");
		}
		break;
	}
	case STATE_DISCONNECTED:
	default:
		reenum_cancel(data);
		gpio_set(GPIO_USB3_MUX_HOST_OE_R_L, 0); /* Disable Output */
		gpio_set(GPIO_HUB_RESET_L, 1); /* Keep Hub in reset */
		/* Do not keep the PL27A1 down on our account. */
		(void)h2h_reset_release(H2H_RESET_CLIENT_HOSTMUX);
		reenum_set_reason(data, "Disconnected: hub held in reset");
		break;
	}
}

#else /* !CONFIG_MAUI_HOST_MUX_HUB_REENUM: legacy behavior, unchanged */

static void host_mux_apply_state(struct host_mux_data *data,
				 enum host_mux_state prev,
				 enum host_mux_state state)
{
	ARG_UNUSED(data);
	ARG_UNUSED(prev);

	switch (state) {
	case STATE_INITIAL:
		gpio_set(GPIO_USB3_MUX_HOST_OE_R_L, 0); /* Disable Output */
		gpio_set(GPIO_HUB_RESET_L, 0); /* Take Hub out of reset */
		LOG_INF("Initial (Waiting for Host)");
		break;
	case STATE_CONNECTED_NORMAL:
		gpio_set(GPIO_USB3_MUX_HOST_SEL_R, MUX_SEL_NORMAL);
		gpio_set(GPIO_USB3_MUX_HOST_OE_R_L, 1); /* Enable Output */
		gpio_set(GPIO_HUB_RESET_L, 0); /* Take Hub out of reset */
		LOG_INF("Connected Normal (CC1)");
		break;
	case STATE_CONNECTED_FLIP:
		gpio_set(GPIO_USB3_MUX_HOST_SEL_R, MUX_SEL_FLIP);
		gpio_set(GPIO_USB3_MUX_HOST_OE_R_L, 1); /* Enable Output */
		gpio_set(GPIO_HUB_RESET_L, 0); /* Take Hub out of reset */
		LOG_INF("Connected Flip (CC2)");
		break;
	case STATE_DISCONNECTED:
	default:
		gpio_set(GPIO_USB3_MUX_HOST_OE_R_L, 0); /* Disable Output */
		gpio_set(GPIO_HUB_RESET_L, 1); /* Keep Hub in reset */
		LOG_INF("Disconnected");
		break;
	}
}

#endif /* CONFIG_MAUI_HOST_MUX_HUB_REENUM */

static void host_mux_wq_cb(struct k_work *wq)
{
	struct host_mux_data *data =
		CONTAINER_OF(wq, struct host_mux_data, drv_wq);

	/* Read CC voltage levels */
	int cc1 = adc_ch_read(ADC_CH_USB_HOST_CC1);
	int cc2 = adc_ch_read(ADC_CH_USB_HOST_CC2);

	int vbus = adc_ch_read(ADC_CH_PP5000_USB_HOST_VBUS);

	data->last_cc1_mv = cc1;
	data->last_cc2_mv = cc2;
	data->last_vbus_mv = vbus;

	/*
	 * A failed read must not look like "no VBUS": that would hold the hub
	 * (and this console) in reset.
	 */
	if (cc1 < 0 || cc2 < 0 || vbus < 0) {
		LOG_ERR("Error reading host ADC values: cc1=%d cc2=%d vbus=%d",
			cc1, cc2, vbus);
		return;
	}

	enum host_mux_state new_sample_state =
		determine_state(cc1, cc2, vbus, CONFIG_HOST_MUX_HIGH_THRESH);

	if (new_sample_state == data->candidate_state) {
		/* Sample matches candidate, continue debounce */
		data->count++;
	} else {
		/* Sample differs, start new debounce candidate */
		data->candidate_state = new_sample_state;
		data->count = 1;
	}

	/* Check for debounce completion */
	if (data->count >= CONFIG_HOST_MUX_DEBOUNCE_SAMPLES) {
		if (data->candidate_state != data->current_state &&
		    data->candidate_state != STATE_INVALID) {
			enum host_mux_state prev = data->current_state;

			data->current_state = data->candidate_state;
			host_mux_apply_state(data, prev, data->current_state);
		}
		/* Clamp count to avoid overflow if running for long time,
		   but keep it >= threshold to show stability */
		data->count = CONFIG_HOST_MUX_DEBOUNCE_SAMPLES;
	}
}

static void host_mux_timer_cb(struct k_timer *timer)
{
	struct host_mux_data *data =
		CONTAINER_OF(timer, struct host_mux_data, drv_timer);
	k_work_submit(&data->drv_wq);
}

#ifdef HOST_MUX_HAVE_RW_RECORD
static void rw_record_capture(void)
{
	const struct device *const bbram_dev =
		DEVICE_DT_GET(DT_NODELABEL(bbram));
	uint32_t magic = 0;

	if (!device_is_ready(bbram_dev) ||
	    bbram_read(bbram_dev, RW_REC_OFF_MAGIC, sizeof(magic),
		       (uint8_t *)&magic) != 0 ||
	    magic != RW_REC_MAGIC) {
		return;
	}

	(void)bbram_read(bbram_dev, RW_REC_OFF_INFO, sizeof(uint32_t),
			 (uint8_t *)&rw_record.info);
	(void)bbram_read(bbram_dev, RW_REC_OFF_CC, sizeof(uint32_t),
			 (uint8_t *)&rw_record.cc);
	(void)bbram_read(bbram_dev, RW_REC_OFF_VBUS_UPTIME, sizeof(uint32_t),
			 (uint8_t *)&rw_record.vbus_uptime);
	(void)bbram_read(bbram_dev, RW_REC_OFF_RO_TICKS, sizeof(uint32_t),
			 (uint8_t *)&rw_record.ro_ticks);
	rw_record.valid = true;

	magic = 0;
	(void)bbram_write(bbram_dev, RW_REC_OFF_MAGIC, sizeof(magic),
			  (const uint8_t *)&magic);
}

static const char *rw_record_action_name(uint32_t action)
{
	switch (action) {
	case RW_REC_ACT_NO_HOST:
		return "no host (VBUS low)";
	case RW_REC_ACT_CC_INVALID:
		return "CC invalid";
	case RW_REC_ACT_ADC_ERROR:
		return "ADC error";
	case RW_REC_ACT_GPIO_ERROR:
		return "GPIO error";
	case RW_REC_ACT_CC2_DEFAULT:
		return "CC2, default SEL kept (no-op)";
	case RW_REC_ACT_CC1_RESET:
		return "CC1, hub reset with SEL=1";
	case RW_REC_ACT_CC1_ALREADY:
		return "CC1, SEL already set by an earlier stage (no reset)";
	case RW_REC_ACT_ADC_TIMEOUT:
		return "ADC timeout (nothing touched)";
	default:
		return "unknown";
	}
}

static void rw_record_print(const struct shell *sh)
{
	if (!rw_record.valid) {
		shell_print(sh,
			    "RW early hook: no record (RW without the hook)");
		return;
	}

	uint32_t action = rw_record.info & 0xFFU;
	uint32_t stage_uptime_ms = rw_record.vbus_uptime >> 16;
	uint32_t ro_ms = (uint32_t)(((uint64_t)rw_record.ro_ticks * 1000U) /
				    RW_REC_TICK_HZ);

	shell_print(sh, "RW early hook: %s", rw_record_action_name(action));
	shell_print(sh, "  CC1/CC2/VBUS: %u / %u / %u mV",
		    (unsigned int)(rw_record.cc & 0xFFFFU),
		    (unsigned int)(rw_record.cc >> 16),
		    (unsigned int)(rw_record.vbus_uptime & 0xFFFFU));
	shell_print(
		sh,
		"  RW entry ~ %u ms after power-up (RO %u ms + RW %u ms, +ROM/RO-early ~1-3 ms)",
		(unsigned int)(ro_ms + stage_uptime_ms), (unsigned int)ro_ms,
		(unsigned int)stage_uptime_ms);
}
#endif /* HOST_MUX_HAVE_RW_RECORD */

int host_mux_init(void)
{
	struct host_mux_data *data = &host_mux;

	if (host_mux_started) {
		return -EALREADY;
	}

	data->current_state = STATE_INITIAL;
	data->candidate_state = STATE_INITIAL;

#ifdef CONFIG_MAUI_HOST_MUX_HUB_REENUM
	/*
	 * Leave the mux, hub and PL27A1 in the state the board booted with.
	 * Dropping the mux output here (as the legacy path does) takes the
	 * hub's SuperSpeed upstream down while the hub keeps running, which is
	 * what stranded the PL27A1 on USB2. The first debounced orientation
	 * decides whether anything needs to change at all.
	 */
#ifdef HOST_MUX_HAVE_RW_RECORD
	rw_record_capture();
#endif
	k_work_init_delayable(&data->reenum_work, reenum_work_cb);
	k_work_init(&data->reenum_request_work, reenum_request_cb);
	data->step = REENUM_IDLE;
	data->last_result = REENUM_RESULT_NONE;
	data->last_reason = "None yet (waiting for host orientation)";
	LOG_INF("Initial (Waiting for Host, hub re-enumeration enabled)");
#else
	/* Start with initial state applied */
	host_mux_apply_state(data, STATE_INITIAL, STATE_INITIAL);
#endif

	k_work_init(&data->drv_wq, host_mux_wq_cb);
	k_timer_init(&data->drv_timer, host_mux_timer_cb, NULL);
	k_timer_start(&data->drv_timer, K_MSEC(CONFIG_HOST_MUX_INIT_DELAY),
		      K_MSEC(CONFIG_HOST_MUX_PERIOD));

	host_mux_started = true;
	return 0;
}

/* ---------------------------------------------------------------------- */
/* Shell: 'hostmux status' / 'hostmux reenum'                              */
/* ---------------------------------------------------------------------- */

static void print_gpio(const struct shell *sh, const char *label,
		       enum gpio_t id)
{
	int v = gpio_get(id);

	if (v < 0) {
		shell_print(sh, "  %-18s: error (%d)", label, v);
	} else {
		shell_print(sh, "  %-18s: %d", label, v);
	}
}

static int cmd_hostmux_status(const struct shell *sh, size_t argc, char **argv)
{
	struct host_mux_data *data = &host_mux;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	if (!host_mux_started) {
		shell_print(sh, "host_mux not started");
		return 0;
	}

	shell_print(sh, "State      : %s (candidate %s, %d/%d)",
		    state_name(data->current_state),
		    state_name(data->candidate_state), data->count,
		    CONFIG_HOST_MUX_DEBOUNCE_SAMPLES);
	shell_print(sh, "CC1/CC2    : %d / %d mV (threshold %d mV)",
		    data->last_cc1_mv, data->last_cc2_mv,
		    CONFIG_HOST_MUX_HIGH_THRESH);
	shell_print(sh, "Host VBUS  : %d mV at ADC (threshold %d mV)",
		    data->last_vbus_mv, VBUS_MIN_THRESH_MV);
	shell_print(sh, "SEL polarity: CC1->%d CC2->%d", MUX_SEL_NORMAL,
		    MUX_SEL_FLIP);
	shell_print(sh, "GPIOs (logical):");
	print_gpio(sh, "usb3_mux_host_sel_r", GPIO_USB3_MUX_HOST_SEL_R);
	print_gpio(sh, "usb3_mux_host_oe", GPIO_USB3_MUX_HOST_OE_R_L);
	print_gpio(sh, "hub_reset_l", GPIO_HUB_RESET_L);
#ifdef CONFIG_MAUI_HOST_MUX_HUB_REENUM
	print_gpio(sh, "h2h_reset_l", GPIO_H2H_RESET_L);
	shell_print(sh, "H2H holders: 0x%x", (unsigned int)h2h_reset_holders());
	/*
	 * Hub SS_UP/HS_UP are straps with 10k pull-ups and stsOutputEn=0, so
	 * they read 1 regardless of the link. Shown for HW debug only.
	 */
	shell_print(
		sh,
		"Hub straps : ss_up=%d hs_up=%d (strap pins, not link status)",
		gpio_get(GPIO_HUB_SS_UP_STATUS),
		gpio_get(GPIO_HUB_HS_UP_STATUS));
	shell_print(sh, "Last action: %s (at %u ms uptime)", data->last_reason,
		    (unsigned int)data->last_action_ms);
	shell_print(sh, "Sequence   : step=%s last=%s hub_resets=%u skips=%u",
		    reenum_step_name(data->step),
		    reenum_result_name(data->last_result),
		    (unsigned int)data->hub_resets, (unsigned int)data->skips);
#ifdef HOST_MUX_HAVE_RW_RECORD
	rw_record_print(sh);
#endif
#else
	shell_print(
		sh,
		"Re-enum    : disabled (CONFIG_MAUI_HOST_MUX_HUB_REENUM=n)");
#endif
	return 0;
}

static int cmd_hostmux_reenum(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

#ifdef CONFIG_MAUI_HOST_MUX_HUB_REENUM
	struct host_mux_data *data = &host_mux;

	if (!host_mux_started) {
		shell_error(sh, "host_mux not started");
		return -EAGAIN;
	}
	if (data->current_state != STATE_CONNECTED_NORMAL &&
	    data->current_state != STATE_CONNECTED_FLIP) {
		shell_error(sh, "Host not connected (%s)",
			    state_name(data->current_state));
		return -ENOTCONN;
	}
	shell_print(sh, "Re-enumerating hub + H2H: this console disconnects "
			"and comes back in ~1-2 s");
	/* Let the message drain before the hub drops the console. */
	k_msleep(50);
	k_work_submit(&data->reenum_request_work);
	return 0;
#else
	shell_error(sh, "Not supported on this board");
	return -ENOTSUP;
#endif
}

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_hostmux,
	SHELL_CMD(status, NULL, "Show host mux / hub / H2H state",
		  cmd_hostmux_status),
	SHELL_CMD(reenum, NULL,
		  "Re-run hub reset and H2H release (console drops)",
		  cmd_hostmux_reenum),
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(hostmux, &sub_hostmux, "Host USB mux / hub control", NULL);
