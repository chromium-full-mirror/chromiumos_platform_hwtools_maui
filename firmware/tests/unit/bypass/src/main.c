/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include "bypass.h"
#include "gpio.h"
#include "h2h.h"
#include "h2h_flash.h"
#include "hwrev.h"

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#ifdef CONFIG_BOARD_MAUI_V2P0_IT82002
#define TEST_USB2_DUT_OE GPIO_USB2_DUT_HUB_OE_L
#define TEST_USB3_DUT_OE GPIO_USB3_DUT_HUB_OE_L
#else
#define TEST_USB2_DUT_OE GPIO_USB2_MUX_DUT_OE_R_L
#define TEST_USB3_DUT_OE GPIO_USB3_MUX_DUT_OE_R_L
#endif

static int mock_hwrev;
static int mock_gpio_val[GPIO_COUNT];
static int h2h_reset_assert_count;
static void (*gpio_set_hook)(enum gpio_t gpio_id, int val);

int hwrev_read(void)
{
	return mock_hwrev;
}

int gpio_get(enum gpio_t gpio_id)
{
	zassert_true(gpio_id >= 0 && gpio_id < GPIO_COUNT);
	return mock_gpio_val[gpio_id];
}

int gpio_set(enum gpio_t gpio_id, int val)
{
	int prev;

	zassert_true(gpio_id >= 0 && gpio_id < GPIO_COUNT);
	prev = mock_gpio_val[gpio_id];
	mock_gpio_val[gpio_id] = val;
	if (gpio_id == GPIO_H2H_RESET_L && prev == 0 && val == 1) {
		h2h_reset_assert_count++;
	}
	if (gpio_set_hook) {
		gpio_set_hook(gpio_id, val);
	}
	return 0;
}

static void before_each(void *fixture)
{
	ARG_UNUSED(fixture);

	gpio_set_hook = NULL;
	bypass_cancel_h2h_cycle(false);
	(void)h2h_bus_release(H2H_OWNER_RPC);
	(void)h2h_bus_release(H2H_OWNER_SHELL);
	(void)h2h_reset_release(H2H_RESET_CLIENT_BYPASS);
	(void)h2h_reset_release(H2H_RESET_CLIENT_PENDRIVE);
	(void)h2h_reset_release(H2H_RESET_CLIENT_FLASH);
	(void)h2h_reset_release(H2H_RESET_CLIENT_DATA_DUT);
	(void)h2h_reset_release(H2H_RESET_CLIENT_HOSTMUX);

	memset(mock_gpio_val, 0, sizeof(mock_gpio_val));
	mock_gpio_val[TEST_USB2_DUT_OE] = 1;
	mock_gpio_val[TEST_USB3_DUT_OE] = 1;
	mock_gpio_val[GPIO_USB2_MUX_HUB_OE_L] = 1;
	mock_gpio_val[GPIO_USB3_MUX_HUB_OE_L] = 1;

	/* Restore default H2H mode between tests */
	mock_hwrev = 2;
	bypass_set_mode(BYPASS_MODE_H2H);
	mock_hwrev = 0;
	h2h_reset_assert_count = 0;
}

ZTEST(suite_bypass, test_cycle_h2h_works_on_hwrev_zero)
{
	mock_hwrev = 0;
	bypass_cycle_h2h();

	/* Immediately holds PL27A1 in reset and disables DUT mux outputs */
	zassert_equal(mock_gpio_val[GPIO_H2H_RESET_L], 1);
	zassert_equal(mock_gpio_val[TEST_USB2_DUT_OE], 0);
	zassert_equal(mock_gpio_val[TEST_USB3_DUT_OE], 0);

	/* After 50ms hold + 10ms release, reset is released while DUT OE=0 */
	k_msleep(80);
	zassert_equal(mock_gpio_val[GPIO_H2H_RESET_L], 0);
	zassert_equal(mock_gpio_val[TEST_USB2_DUT_OE], 0);
	zassert_equal(mock_gpio_val[TEST_USB3_DUT_OE], 0);

	/* After 150ms settle, DUT mux outputs re-enable */
	k_msleep(160);
	zassert_equal(mock_gpio_val[GPIO_H2H_RESET_L], 0);
	zassert_equal(mock_gpio_val[TEST_USB2_DUT_OE], 1);
	zassert_equal(mock_gpio_val[TEST_USB3_DUT_OE], 1);
}

ZTEST(suite_bypass, test_set_mode_during_cycle_keeps_dut_oe_gated_until_settled)
{
	mock_hwrev = 2;
	bypass_cycle_h2h();

	/*
	 * New PD contract arriving mid-reset must not prematurely enable
	 * DUT OE.
	 */
	k_msleep(20);
	bypass_set_mode(BYPASS_MODE_H2H);
	zassert_equal(mock_gpio_val[GPIO_H2H_RESET_L], 1);
	zassert_equal(mock_gpio_val[TEST_USB2_DUT_OE], 0);
	zassert_equal(mock_gpio_val[TEST_USB3_DUT_OE], 0);

	k_msleep(230);
	zassert_equal(mock_gpio_val[GPIO_H2H_RESET_L], 0);
	zassert_equal(mock_gpio_val[TEST_USB2_DUT_OE], 1);
	zassert_equal(mock_gpio_val[TEST_USB3_DUT_OE], 1);
}

ZTEST(suite_bypass, test_plug_bounce_during_settle_does_not_reassert_reset)
{
	bypass_cycle_h2h();
	zassert_equal(h2h_reset_assert_count, 1);

	/* Advance into H2H_CYCLE_SETTLE (after 50ms + 10ms release) */
	k_msleep(130);
	zassert_equal(mock_gpio_val[GPIO_H2H_RESET_L], 0);
	zassert_equal(mock_gpio_val[TEST_USB2_DUT_OE], 0);

	/*
	 * Another plug bounce or PD port reset arriving near the end of settle
	 * must extend settle without re-asserting H2H_RESET_L.
	 */
	bypass_cycle_h2h();
	zassert_equal(h2h_reset_assert_count, 1);
	zassert_equal(mock_gpio_val[GPIO_H2H_RESET_L], 0);
	zassert_equal(mock_gpio_val[TEST_USB2_DUT_OE], 0);

	/* Original settle would have expired 80ms later; extended by 150ms */
	k_msleep(100);
	zassert_equal(mock_gpio_val[TEST_USB2_DUT_OE], 0);

	k_msleep(80);
	zassert_equal(mock_gpio_val[TEST_USB2_DUT_OE], 1);
	zassert_equal(mock_gpio_val[TEST_USB3_DUT_OE], 1);
}

static bool plug_irq_fired_during_bus_on;

static void simulate_plug_irq_in_bus_on(enum gpio_t gpio_id, int val)
{
	if (gpio_id == GPIO_EC_MEM_SEL && val == 1 &&
	    !plug_irq_fired_during_bus_on) {
		plug_irq_fired_during_bus_on = true;
		bypass_cycle_h2h();
	}
}

ZTEST(suite_bypass, test_h2h_flash_claim_cancels_cycle_and_restores_dut_oe)
{
	/* Start an H2H cycle that gates DUT OE off */
	bypass_cycle_h2h();
	zassert_equal(mock_gpio_val[TEST_USB2_DUT_OE], 0);
	zassert_equal(mock_gpio_val[TEST_USB3_DUT_OE], 0);

	/*
	 * Claiming the SPI flash bus mid-cycle must:
	 * 1. Keep H2H_RESET_L asserted continuously while cancelling the cycle.
	 * 2. Restore DUT mux OEs so bus_release() does not leave them at 0.
	 * 3. Expose bus_owner before bus_on() sleeps so a concurrent plug IRQ
	 *    during bus_on() sees the bus owned and does not start a new cycle.
	 */
	plug_irq_fired_during_bus_on = false;
	gpio_set_hook = simulate_plug_irq_in_bus_on;
	zassert_ok(h2h_bus_claim(H2H_OWNER_RPC));
	gpio_set_hook = NULL;

	zassert_true(plug_irq_fired_during_bus_on);
	zassert_equal(h2h_reset_assert_count, 1);
	zassert_equal(mock_gpio_val[GPIO_H2H_RESET_L], 1);
	zassert_equal(mock_gpio_val[TEST_USB2_DUT_OE], 1);
	zassert_equal(mock_gpio_val[TEST_USB3_DUT_OE], 1);

	zassert_ok(h2h_bus_release(H2H_OWNER_RPC));
	zassert_equal(mock_gpio_val[GPIO_H2H_RESET_L], 0);
	zassert_equal(mock_gpio_val[TEST_USB2_DUT_OE], 1);
	zassert_equal(mock_gpio_val[TEST_USB3_DUT_OE], 1);
}

ZTEST(suite_bypass, test_cycle_skipped_when_other_reset_client_holds_bridge)
{
	zassert_ok(h2h_reset_hold(H2H_RESET_CLIENT_PENDRIVE));
	h2h_reset_assert_count = 0;

	bypass_cycle_h2h();
	zassert_equal(h2h_reset_assert_count, 0);
	zassert_equal(mock_gpio_val[TEST_USB2_DUT_OE], 1);
	zassert_equal(mock_gpio_val[TEST_USB3_DUT_OE], 1);
}

ZTEST_SUITE(suite_bypass, NULL, NULL, before_each, NULL, NULL);
