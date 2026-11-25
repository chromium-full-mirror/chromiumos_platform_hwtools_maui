/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include "bypass.h"
#include "gpio.h"
#include "h2h.h"
#include "h2h_flash.h"
#include "hwrev.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(bypass);

#define BYPASS_HWREV_MIN_REQUIRED 1

/*
 * Measured on maui_proto + TUSB8041: the upstream hub and Linux usbcore tear
 * down 18d1:506d in ~21 ms once H2H_RESET_L asserts, so 50 ms (+ 10 ms in
 * h2h_reset_release()) gives >2.5x margin while keeping host bus downtime
 * short. H2H_RESET_L is already released during H2H_SETTLE_DELAY_MS; 150 ms
 * only keeps DUT mux OEs gated while PL27A1 boots from SPI NOR flash.
 */
#define H2H_RESET_HOLD_MS 50
#define H2H_SETTLE_DELAY_MS 150

enum h2h_cycle_state {
	H2H_CYCLE_IDLE,
	H2H_CYCLE_RESET,
	H2H_CYCLE_SETTLE,
};

static K_MUTEX_DEFINE(bypass_lock);
static enum bypass_mode_t bypass_requested_mode = BYPASS_MODE_H2H;
static enum h2h_cycle_state cycle_state = H2H_CYCLE_IDLE;
#ifdef CONFIG_BOARD_MAUI_V2P0_IT82002
static bool bypass_dut_flash_override;
#endif

static void h2h_cycle_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(h2h_cycle_work, h2h_cycle_work_handler);

static void bypass_set_dut_oe(int output_enable)
{
#ifdef CONFIG_BOARD_MAUI_V2P0_IT82002
	gpio_set(GPIO_USB2_DUT_HUB_OE_L, output_enable);
	gpio_set(GPIO_USB3_DUT_HUB_OE_L, output_enable);
#else
	gpio_set(GPIO_USB2_MUX_DUT_OE_R_L, output_enable);
	gpio_set(GPIO_USB3_MUX_DUT_OE_R_L, output_enable);
#endif
}

static void bypass_restore_dut_oe_locked(void)
{
	int output_enable = (bypass_requested_mode != BYPASS_MODE_DISCONNECTED);

#ifdef CONFIG_BOARD_MAUI_V2P0_IT82002
	if (bypass_dut_flash_override) {
		output_enable = 1;
	}
#endif
	bypass_set_dut_oe(output_enable);
}

static bool h2h_flash_busy(void)
{
#if IS_ENABLED(CONFIG_MAUI_H2H_FLASH)
	return h2h_bus_owner() != H2H_OWNER_NONE;
#else
	return false;
#endif
}

static bool h2h_other_reset_held(void)
{
	return (h2h_reset_holders() & ~BIT(H2H_RESET_CLIENT_CYCLE)) != 0;
}

#ifdef CONFIG_BOARD_MAUI_V2P0_IT82002
/*
 * On Maui v2.0, U0811 (USB2) and U0812 (USB3) are the Stage-1 DUT bypass muxes
 * routing the DUT either directly to Hub DN3 (Direct Device Mode) or onward to
 * Stage-2 U9/U10 (H2H / USB-C flash). U9/U10 and U1/U18 are owned by
 * pendrive.c.
 */
#define USB2_DUT_HUB_SEL_DIRECT 0
#define USB2_DUT_HUB_SEL_H2H 1

#define USB3_DUT_HUB_SEL_DIRECT 1
#define USB3_DUT_HUB_SEL_H2H 0

static void bypass_route_muxes(enum bypass_mode_t mode)
{
	int output_enable = (mode != BYPASS_MODE_DISCONNECTED);
	int dut_oe = (cycle_state == H2H_CYCLE_IDLE) ? output_enable : 0;

	if (mode == BYPASS_MODE_DIRECT) {
		gpio_set(GPIO_USB2_DUT_HUB_SEL, USB2_DUT_HUB_SEL_DIRECT);
		gpio_set(GPIO_USB3_DUT_HUB_SEL, USB3_DUT_HUB_SEL_DIRECT);

		LOG_INF("Mux set to Direct Device Mode");
	} else if (mode == BYPASS_MODE_H2H) {
		gpio_set(GPIO_USB2_DUT_HUB_SEL, USB2_DUT_HUB_SEL_H2H);
		gpio_set(GPIO_USB3_DUT_HUB_SEL, USB3_DUT_HUB_SEL_H2H);

		LOG_INF("Mux set to Host-to-Host Bridge Mode");
	} else {
		LOG_INF("Mux disconnected");
	}

	gpio_set(GPIO_USB2_DUT_HUB_OE_L, dut_oe);
	gpio_set(GPIO_USB3_DUT_HUB_OE_L, dut_oe);
}
#else
#define USB2_MUX_DUT_SEL_DIRECT 1
#define USB2_MUX_DUT_SEL_H2H 0

#define USB3_MUX_DUT_SEL_DIRECT 0
#define USB3_MUX_DUT_SEL_H2H 1

#define USB2_MUX_HUB_SEL_DIRECT 1
#define USB2_MUX_HUB_SEL_H2H 0

#define USB3_MUX_HUB_SEL_DIRECT 1
#define USB3_MUX_HUB_SEL_H2H 0

static void bypass_route_muxes(enum bypass_mode_t mode)
{
	int output_enable = (mode != BYPASS_MODE_DISCONNECTED);
	int dut_oe = (cycle_state == H2H_CYCLE_IDLE) ? output_enable : 0;

	if (mode == BYPASS_MODE_DIRECT) {
		gpio_set(GPIO_USB2_MUX_DUT_SEL_R, USB2_MUX_DUT_SEL_DIRECT);
		gpio_set(GPIO_USB3_MUX_DUT_SEL_R, USB3_MUX_DUT_SEL_DIRECT);

		gpio_set(GPIO_USB2_MUX_HUB_SEL, USB2_MUX_HUB_SEL_DIRECT);
		gpio_set(GPIO_USB3_MUX_HUB_SEL, USB3_MUX_HUB_SEL_DIRECT);

		LOG_INF("Mux set to Direct Device Mode");
	} else if (mode == BYPASS_MODE_H2H) {
		gpio_set(GPIO_USB2_MUX_DUT_SEL_R, USB2_MUX_DUT_SEL_H2H);
		gpio_set(GPIO_USB3_MUX_DUT_SEL_R, USB3_MUX_DUT_SEL_H2H);

		gpio_set(GPIO_USB2_MUX_HUB_SEL, USB2_MUX_HUB_SEL_H2H);
		gpio_set(GPIO_USB3_MUX_HUB_SEL, USB3_MUX_HUB_SEL_H2H);

		LOG_INF("Mux set to Host-to-Host Bridge Mode");
	} else {
		LOG_INF("Mux disconnected");
	}

	gpio_set(GPIO_USB2_MUX_DUT_OE_R_L, dut_oe);
	gpio_set(GPIO_USB3_MUX_DUT_OE_R_L, dut_oe);
	gpio_set(GPIO_USB2_MUX_HUB_OE_L, output_enable);
	gpio_set(GPIO_USB3_MUX_HUB_OE_L, output_enable);
}
#endif

static void h2h_cycle_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	k_mutex_lock(&bypass_lock, K_FOREVER);
	if (h2h_flash_busy()) {
		cycle_state = H2H_CYCLE_IDLE;
		(void)h2h_reset_release(H2H_RESET_CLIENT_CYCLE);
		if ((h2h_reset_holders() & BIT(H2H_RESET_CLIENT_DATA_DUT)) ==
		    0) {
			bypass_restore_dut_oe_locked();
		}
		k_mutex_unlock(&bypass_lock);
		return;
	}
	if (h2h_other_reset_held()) {
		cycle_state = H2H_CYCLE_IDLE;
		(void)h2h_reset_release(H2H_RESET_CLIENT_CYCLE);
		k_mutex_unlock(&bypass_lock);
		return;
	}

	if (cycle_state == H2H_CYCLE_RESET) {
		(void)h2h_reset_release(H2H_RESET_CLIENT_CYCLE);
		cycle_state = H2H_CYCLE_SETTLE;
		k_work_reschedule(&h2h_cycle_work, K_MSEC(H2H_SETTLE_DELAY_MS));
	} else if (cycle_state == H2H_CYCLE_SETTLE) {
		cycle_state = H2H_CYCLE_IDLE;
		bypass_restore_dut_oe_locked();
		LOG_INF("H2H bridge reset complete");
	}
	k_mutex_unlock(&bypass_lock);
}

void bypass_cycle_h2h(void)
{
	k_mutex_lock(&bypass_lock, K_FOREVER);
	if (h2h_flash_busy() || h2h_other_reset_held()) {
		LOG_INF("Skipping H2H reset while bridge reset/flash is held");
		k_mutex_unlock(&bypass_lock);
		return;
	}
#ifdef CONFIG_BOARD_MAUI_V2P0_IT82002
	if (bypass_dut_flash_override) {
		k_mutex_unlock(&bypass_lock);
		return;
	}
#endif

	/*
	 * If a plug bounce or PD port reset arrives during H2H_CYCLE_SETTLE,
	 * DUT mux OEs have remained continuously gated since before reset, so
	 * extend the settle window instead of re-asserting H2H_RESET_L while
	 * PL27A1 is mid-enumeration on the host.
	 */
	if (cycle_state == H2H_CYCLE_SETTLE) {
		LOG_INF("Extending H2H settle on bounce/port reset");
		k_work_reschedule(&h2h_cycle_work, K_MSEC(H2H_SETTLE_DELAY_MS));
		k_mutex_unlock(&bypass_lock);
		return;
	}

	LOG_INF("Cycling H2H bridge");
	bypass_set_dut_oe(0);
	(void)h2h_reset_hold(H2H_RESET_CLIENT_CYCLE);
	cycle_state = H2H_CYCLE_RESET;
	k_work_reschedule(&h2h_cycle_work, K_MSEC(H2H_RESET_HOLD_MS));
	k_mutex_unlock(&bypass_lock);
}

void bypass_cancel_h2h_cycle(bool restore_dut_oe)
{
	struct k_work_sync sync;
	bool was_active;

	k_work_cancel_delayable_sync(&h2h_cycle_work, &sync);
	k_mutex_lock(&bypass_lock, K_FOREVER);
	was_active = (cycle_state != H2H_CYCLE_IDLE);
	cycle_state = H2H_CYCLE_IDLE;
	(void)h2h_reset_release(H2H_RESET_CLIENT_CYCLE);
	if (was_active && restore_dut_oe) {
		bypass_restore_dut_oe_locked();
	}
	k_mutex_unlock(&bypass_lock);
}

void bypass_set_mode(enum bypass_mode_t mode)
{
	if (hwrev_read() < BYPASS_HWREV_MIN_REQUIRED) {
		if (mode != BYPASS_MODE_H2H) {
			LOG_ERR("Bypass not supported on this maui revision");
		}

		return;
	}

	k_mutex_lock(&bypass_lock, K_FOREVER);

	bypass_requested_mode = mode;

	if (mode != BYPASS_MODE_H2H) {
		/*
		 * Hold Prolific PL27A1 in reset BEFORE switching muxes away
		 * from it so the bridge stays cleanly off USB while unused, and
		 * drop any in-flight H2H cycle so Direct mode enables DUT OEs
		 * immediately.
		 */
		(void)h2h_reset_hold(H2H_RESET_CLIENT_BYPASS);
		k_work_cancel_delayable(&h2h_cycle_work);
		cycle_state = H2H_CYCLE_IDLE;
		(void)h2h_reset_release(H2H_RESET_CLIENT_CYCLE);
	}

#ifdef CONFIG_BOARD_MAUI_V2P0_IT82002
	if (bypass_dut_flash_override) {
		/*
		 * Keep Stage-1 U0811/U0812 routed onward to Stage-2 U9/U10
		 * while the pendrive-to-DUT path is active.
		 */
		gpio_set(GPIO_USB2_DUT_HUB_SEL, USB2_DUT_HUB_SEL_H2H);
		gpio_set(GPIO_USB3_DUT_HUB_SEL, USB3_DUT_HUB_SEL_H2H);
		gpio_set(GPIO_USB2_DUT_HUB_OE_L, 1);
		gpio_set(GPIO_USB3_DUT_HUB_OE_L, 1);
		if (mode != BYPASS_MODE_H2H) {
			LOG_INF("Bypass mode %d deferred while pendrive DUT override is active",
				mode);
		}
	} else {
		bypass_route_muxes(mode);
	}
#else
	bypass_route_muxes(mode);
#endif

	if (mode == BYPASS_MODE_H2H) {
		/*
		 * Release our reset hold AFTER switching muxes back to H2H.
		 * h2h_reset_release() keeps PL27A1 in reset if another client
		 * still holds it, and is a no-op when already running.
		 */
		(void)h2h_reset_release(H2H_RESET_CLIENT_BYPASS);
	}

	k_mutex_unlock(&bypass_lock);
}

void bypass_set_dut_flash_override(bool active)
{
#ifdef CONFIG_BOARD_MAUI_V2P0_IT82002
	k_mutex_lock(&bypass_lock, K_FOREVER);

	if (bypass_dut_flash_override == active) {
		k_mutex_unlock(&bypass_lock);
		return;
	}

	bypass_dut_flash_override = active;

	if (active) {
		if (bypass_requested_mode != BYPASS_MODE_H2H) {
			gpio_set(GPIO_USB2_DUT_HUB_SEL, USB2_DUT_HUB_SEL_H2H);
			gpio_set(GPIO_USB3_DUT_HUB_SEL, USB3_DUT_HUB_SEL_H2H);
			gpio_set(GPIO_USB2_DUT_HUB_OE_L, 1);
			gpio_set(GPIO_USB3_DUT_HUB_OE_L, 1);
			LOG_INF("Stage-1 DUT muxes overridden to U9/U10 for pendrive");
		}
	} else {
		if (bypass_requested_mode != BYPASS_MODE_H2H) {
			bypass_route_muxes(bypass_requested_mode);
		}
	}

	k_mutex_unlock(&bypass_lock);
#else
	ARG_UNUSED(active);
#endif
}
