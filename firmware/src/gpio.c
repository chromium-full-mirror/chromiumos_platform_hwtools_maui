/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#ifdef CONFIG_BOARD_MAUI_V2P0_IT82002
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#endif
#include "gpio.h"

LOG_MODULE_REGISTER(gpio);

#ifdef CONFIG_BOARD_MAUI_V2P0_IT82002
/*
 * ITE IT82002 SMFI Flash Control Register 3 (FLHCTRL3R, datasheet 6.4.4.32):
 *   Offset 0x63 from flashctrl (0x00F01000) -> 0x00F01063
 *   Bit 0 (FFSPITRI): 1 = force external FSPI pins (GPG3/4/5/7) into Hi-Z
 *   tri-state; other bits (e.g. SIFE) are preserved via read-modify-write.
 */
#define IT82002_SMFI_FLHCTRL3R (DT_REG_ADDR(DT_NODELABEL(flashctrl)) + 0x63U)
#define IT82002_SMFI_FFSPITRI BIT(0)

BUILD_ASSERT(IT82002_SMFI_FLHCTRL3R == 0x00F01063U,
	     "Unexpected IT82002 SMFI FLHCTRL3R address");
#endif

#define DT_DRV_COMPAT google_maui_gpios

#if DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) != 1
#error Invalid number of google,maui-sbu-mux instances
#endif

struct gpio_dt_spec_ext {
	/** GPIO device controlling the pin */
	const struct device *port;
	/** The pin's number on the device */
	gpio_pin_t pin;
	/** The pin's configuration flags as specified in devicetree */
	gpio_flags_t flags;
	/** Pin name used with shell commands */
	const char *name;
	/** Buffered value set for output pin */
	int value;
};

#define GPIO_DT_SPEC_EXT_GET_BY_IDX(node_id)                                   \
	[GPIO_NAME_TO_ENUM(DT_NODE_FULL_NAME_UPPER_TOKEN(node_id))] = {        \
		.port = DEVICE_DT_GET(DT_GPIO_CTLR_BY_IDX(node_id, gpios, 0)), \
		.pin = DT_GPIO_PIN_BY_IDX(node_id, gpios, 0),                  \
		.flags = DT_GPIO_FLAGS_BY_IDX(node_id, gpios, 0),              \
		.name = DT_NODE_FULL_NAME(node_id),                            \
		.value = 0,                                                    \
	}

#define GPIO_DT_SPEC_EXT_GET_BY_IDX_WITH_COMMA(node) \
	GPIO_DT_SPEC_EXT_GET_BY_IDX(node),

#define ALL_CHILDREN(idx) DT_FOREACH_CHILD(DT_DRV_INST(idx), \
	GPIO_DT_SPEC_EXT_GET_BY_IDX_WITH_COMMA)

static struct gpio_dt_spec_ext drv_gpios[] = {
	DT_INST_FOREACH_STATUS_OKAY(ALL_CHILDREN)
};

const char *gpio_get_name(enum gpio_t gpio_id)
{
	return drv_gpios[gpio_id].name;
}

int gpio_get_init_flags(enum gpio_t gpio_id)
{
	return drv_gpios[gpio_id].flags;
}

int gpio_get(enum gpio_t gpio_id)
{
	struct gpio_dt_spec_ext *gp = &drv_gpios[gpio_id];

	if (gp->flags & GPIO_INPUT)
		return gpio_pin_get(gp->port, gp->pin);
	else if (gp->flags & GPIO_OUTPUT)
		return gp->value;
	else
		return -EIO;
}

int gpio_set(enum gpio_t gpio_id, int val)
{
	struct gpio_dt_spec_ext *gp = &drv_gpios[gpio_id];
	int rv;

	if (!(gp->flags & GPIO_OUTPUT))
		return -EINVAL;

	rv = gpio_pin_set(gp->port, gp->pin, val);
	if (rv < 0)
		return rv;

	LOG_DBG("GPIO %s set to %d", gp->name, val);
	gp->value = val;

	return 0;
}


static int gpios_init(const struct device *dev)
{
	int rv;

#ifdef CONFIG_BOARD_MAUI_V2P0_IT82002
	/*
	 * Tri-state the unused external FSPI pins (GPG3/4/5/7 = FSCE#/FMOSI/
	 * FMISO/FSCK) into Hi-Z before driving GPD1/2/3 and GPG0 as outputs
	 * (4-pin U0811/U0812 rework). Zero impact on internal eFlash XIP,
	 * NVS writes, or MCUboot updates.
	 */
	sys_write8(sys_read8(IT82002_SMFI_FLHCTRL3R) | IT82002_SMFI_FFSPITRI,
		   IT82002_SMFI_FLHCTRL3R);
#endif

	for (unsigned a = 0; a < ARRAY_SIZE(drv_gpios); a++) {
		struct gpio_dt_spec_ext *gp = &drv_gpios[a];

		LOG_DBG("Configuring GPIO: %s", gp->name);
		rv = gpio_pin_configure(gp->port, gp->pin, gp->flags);

		if (rv < 0)
			LOG_ERR("Couldn't configure GPIO: %s", gp->name);

		if ((gp->flags & GPIO_OUTPUT) &&
		    !(gp->flags &
		      (GPIO_OUTPUT_INIT_LOW | GPIO_OUTPUT_INIT_HIGH))) {
			/*
			 * No init level: the pin keeps the level an earlier
			 * boot stage left in the output latch, so read it back
			 * instead of assuming 0.
			 */
			rv = gpio_pin_get(gp->port, gp->pin);
			gp->value = (rv > 0) ? 1 : 0;
		} else if (gp->flags & GPIO_OUTPUT) {
			gp->value = !!(gp->flags & GPIO_OUTPUT_INIT_HIGH);
			if ((gp->flags &
			     (GPIO_ACTIVE_LOW | GPIO_OUTPUT_INIT_LOGICAL)) ==
			    GPIO_ACTIVE_LOW)
				gp->value = !gp->value;
		}
	}

	LOG_INF("Initialized GPIOs");
	return 0;
}

DEVICE_DT_INST_DEFINE(0, gpios_init, NULL, NULL, NULL, POST_KERNEL,
		      CONFIG_GPIO_INIT_PRIORITY, NULL);
