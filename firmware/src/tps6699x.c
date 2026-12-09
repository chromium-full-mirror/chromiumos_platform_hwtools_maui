/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
#include "adc.h"
#include "bypass.h"
#include "gpio.h"
#include "led.h"
#include "sbu_mux.h"
#include "tps6699x.h"
#include "tps6699x_reg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#define DT_DRV_COMPAT ti_tps6699x

#if DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) != 1
#error Invalid number of ti_tps6699x instances
#endif

#define TPS_4CC_POLL_DELAY K_USEC(200)
#define TPS_GAID_BOOT_DELAY K_MSEC(1500)
#define TPS_GAID_POLL_DELAY K_MSEC(50)
#define TPS_GAID_POLL_TIMEOUT_MS 2000
#define TPS_DR_SWAP_POLL_ATTEMPTS 10
#define TPS_DR_SWAP_POLL_DELAY_MS 50
#define TPS_PROBE_RETRIES CONFIG_TPS6699X_PROBE_RETRIES
#define TPS_PROBE_RETRY_DELAY_MS 100
#define TPS_HOST_VBUS_MIN_MV 2000 /* >4.0 V pre-divider, matches host_mux.c */
#define TPS_DBFG_MAX_RETRIES 3
#define TPS_HEALTH_POLL_MS 1000
#define TPS_HEALTH_RETRY_MS 250
#define TPS_HEALTH_ERR_KICK_MS 300
#define TPS_IRQ_MAX_BURST 4
#define TPS_IRQ_BURST_YIELD_MS 50
#define TPS_IRQ_ERR_BACKOFF_STEP_MS 100
#define TPS_IRQ_ERR_BACKOFF_MAX_MS 500
#define TPS_IRQ_STUCK_BACKOFF_MS 100

/** Split streaming transfers down into chunks of this size for more manageable
 *  I2C write lengths.
 *  Reduced to 24 to accommodate driver overhead (limit 32 bytes).
 */
#define TPS_STREAM_CHUNK_SIZE (24)

/*
 * The TPS6699x answers on a separate I2C target address per USB-C port. The
 * DT node holds the port 1 (DUT) address; with the address strapping used on
 * Maui, port 2 (Charger) sits 4 above it (0x20 -> 0x24).
 */
#define TPS_PORT2_I2C_ADDR_OFFSET 4

LOG_MODULE_REGISTER(tps6699x, CONFIG_LOG_DEFAULT_LEVEL);

/**
 * @brief Debug Accessory Advertisement Mode
 */
enum tps_debug_accessory_mode {
	DEBUG_ACCESSORY_AUTO = -1,
	DEBUG_ACCESSORY_OFF = 0,
	DEBUG_ACCESSORY_ON = 1,
};

struct tps6699x_config {
	struct i2c_dt_spec i2c;
#ifdef CONFIG_TPS6699X_INTERRUPTS
	struct gpio_dt_spec irq_gpio;
#endif
};

struct tps6699x_data {
	struct k_mutex lock;
	/* Scratch buffer guarded by lock; keeps 52-byte struct off workqueue
	 * stack */
	union reg_boot_flags boot_flags_buf;
	atomic_t dbfg_fail_count;
#ifdef CONFIG_TPS6699X_INTERRUPTS
	struct k_work_delayable irq_work;
	struct k_work_delayable health_work;
	struct k_work_delayable re_enable_work;
	struct gpio_callback irq_cb;
	atomic_t health_pause_cnt;
	atomic_t health_started;
	atomic_t reinit_pending;
	uint32_t last_health_mode;
	int last_health_err;
	uint8_t irq_err_count;
	uint8_t irq_burst_count;
#endif
	const struct device *dev;
	int forced_debug_accessory_mode;
	bool dut_connected;
	bool charger_connected;
	enum tps_pd_data_role dut_desired_role;
	bool pendrive_dut_active;
};

static const struct tps6699x_config tps6699x_config = {
	.i2c = I2C_DT_SPEC_INST_GET(0),
#ifdef CONFIG_TPS6699X_INTERRUPTS
	.irq_gpio = GPIO_DT_SPEC_INST_GET(0, irq_gpios),
#endif
};

static struct tps6699x_data tps6699x_data;

#ifdef CONFIG_PDC_DEBUG

const struct device *tps_uart = DEVICE_DT_GET(DT_ALIAS(pdc_debug_uart));

void TPS_Uart_CB(const struct device *dev, void *user_data)
{
	static char v[16];
	static char msg[sizeof(v) * 2 + 5 + 1] = "PDC: ";
	unsigned v_size = 0;
	int pos = 5;

	v_size = uart_fifo_read(dev, v, sizeof(v));

	for (unsigned a = 0; a < v_size; a++) {
		pos += sprintf(msg + pos, "%02x", v[a]);
	}

	LOG_INF("%s", msg);
}

static int tps_uart_init()
{
	if (!device_is_ready(tps_uart)) {
		LOG_ERR("UART1 not ready~!");
		return -EIO;
	}

	if (uart_irq_callback_user_data_set(tps_uart, TPS_Uart_CB, NULL) < 0) {
		LOG_ERR("UART1 no cb~!");
		return -ENOTSUP;
	}

	uart_irq_rx_enable(tps_uart);
	LOG_INF("PDC debug enabled");

	return 0;
}
#endif

static inline uint16_t
tps_port_to_i2c_addr(const struct tps6699x_config *config, enum tps_port port)
{
	if (port == TPS_PORT_CHARGER) {
		return config->i2c.addr + TPS_PORT2_I2C_ADDR_OFFSET;
	}
	return config->i2c.addr;
}

static int tps_read_reg_port(const struct tps6699x_config *config,
			     enum tps_port port, enum tps6699x_reg reg,
			     uint8_t *buf, uint8_t len)
{
	uint8_t byte_cnt;
	const struct i2c_dt_spec port_i2c = {
		.bus = config->i2c.bus,
		.addr = tps_port_to_i2c_addr(config, port),
	};

	struct i2c_msg msg[] = {
		{
			.buf = (uint8_t *)&reg,
			.len = 1,
			.flags = I2C_MSG_WRITE,
		},
		{
			.buf = &byte_cnt,
			.len = 1,
			.flags = I2C_MSG_READ | I2C_MSG_RESTART,
		},
		{
			.buf = buf,
			.len = len,
			.flags = I2C_MSG_READ | I2C_MSG_STOP,
		},
	};

	return i2c_transfer_dt(&port_i2c, msg, ARRAY_SIZE(msg));
}

static int tps_write_reg_port(const struct tps6699x_config *config,
			      enum tps_port port, enum tps6699x_reg reg,
			      uint8_t *buf, uint8_t len)
{
	const struct i2c_dt_spec port_i2c = {
		.bus = config->i2c.bus,
		.addr = tps_port_to_i2c_addr(config, port),
	};

	struct i2c_msg msg[] = {
		{
			.buf = (uint8_t *)&reg,
			.len = 1,
			.flags = I2C_MSG_WRITE,
		},
		{
			.buf = &len,
			.len = 1,
			.flags = I2C_MSG_WRITE,
		},
		{
			.buf = buf,
			.len = len,
			.flags = I2C_MSG_WRITE | I2C_MSG_STOP,
		},
	};

	return i2c_transfer_dt(&port_i2c, msg, ARRAY_SIZE(msg));
}

static int tps_xfer_reg_port(const struct tps6699x_config *config,
			     enum tps_port port, enum tps6699x_reg reg,
			     uint8_t *buf, uint8_t len, int flag)
{
	if (!config || (!buf && len > 0)) {
		return -EINVAL;
	}

	if (flag == I2C_MSG_READ) {
		return tps_read_reg_port(config, port, reg, buf, len);
	} else {
		return tps_write_reg_port(config, port, reg, buf, len);
	}
}

static int tps_read_reg(const struct i2c_dt_spec *i2c, enum tps6699x_reg reg,
			uint8_t *buf, uint8_t len)
{
	uint8_t byte_cnt;

	/* TPS Read Protocol
	 *   1. Write of register to be read
	 *   2. Read byte count
	 *   3. Read register contents
	 */
	struct i2c_msg msg[] = {
		{
			.buf = (uint8_t *)&reg,
			.len = 1,
			.flags = I2C_MSG_WRITE,
		},
		{
			.buf = &byte_cnt,
			.len = 1,
			.flags = I2C_MSG_READ | I2C_MSG_RESTART,
		},
		{
			.buf = buf,
			.len = len,
			.flags = I2C_MSG_READ | I2C_MSG_STOP,
		},
	};

	return i2c_transfer_dt(i2c, msg, ARRAY_SIZE(msg));
}

static int tps_write_reg(const struct i2c_dt_spec *i2c, enum tps6699x_reg reg,
			 uint8_t *buf, uint8_t len)
{
	/* TPS Write Protocol
	 *   1. Write Register
	 *   2. Write Byte Count
	 *   3. Write data
	 */
	struct i2c_msg msg[] = {
		{
			.buf = (uint8_t *)&reg,
			.len = 1,
			.flags = I2C_MSG_WRITE,
		},
		{
			.buf = &len,
			.len = 1,
			.flags = I2C_MSG_WRITE,
		},
		{
			.buf = buf,
			.len = len,
			.flags = I2C_MSG_WRITE | I2C_MSG_STOP,
		},
	};

	return i2c_transfer_dt(i2c, msg, ARRAY_SIZE(msg));
}

static int tps_xfer_reg(const struct i2c_dt_spec *i2c, enum tps6699x_reg reg,
			uint8_t *buf, uint8_t len, int flag)
{
	if (!i2c || (!buf && len > 0)) {
		return -EINVAL;
	}

	if (flag == I2C_MSG_READ) {
		return tps_read_reg(i2c, reg, buf, len);
	} else {
		return tps_write_reg(i2c, reg, buf, len);
	}
}

int tps_rd_mode(const struct device *dev, union reg_mode *buf)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = tps_xfer_reg(&config->i2c, REG_MODE, buf->raw_value,
			   sizeof(union reg_mode), I2C_MSG_READ);
	k_mutex_unlock(&data->lock);

	return ret;
}

int tps_rw_command_for_i2c1(const struct device *dev, union reg_command *buf,
			    int flag)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = tps_xfer_reg(&config->i2c, REG_COMMAND_FOR_I2C1, buf->raw_value,
			   sizeof(union reg_command), flag);
	k_mutex_unlock(&data->lock);

	return ret;
}

int tps_rw_data_for_cmd1(const struct device *dev, union reg_data *buf,
			 size_t len, int flag)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = tps_xfer_reg(&config->i2c, REG_DATA_FOR_CMD1, buf->raw_value, len,
			   flag);
	k_mutex_unlock(&data->lock);

	return ret;
}

int tps_stream_data(const struct device *dev, const uint8_t broadcast_address,
		    const uint8_t *buf, size_t buf_len)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	struct i2c_msg msg;
	int rv = 0;

	/* Create new i2c target for transfer. */
	const struct i2c_dt_spec stream_i2c = {
		.bus = config->i2c.bus,
		.addr = (uint16_t)broadcast_address,
	};

	k_mutex_lock(&data->lock, K_FOREVER);

	/* Perform the transfer in chunks */
	for (int chunk_offset = 0; chunk_offset < buf_len;
	     chunk_offset += TPS_STREAM_CHUNK_SIZE) {
		/* Set up I2C write */
		msg.buf = (uint8_t *)buf + chunk_offset;
		msg.len = MIN(TPS_STREAM_CHUNK_SIZE, buf_len - chunk_offset);
		msg.flags = I2C_MSG_WRITE | I2C_MSG_STOP;

		rv = i2c_transfer_dt(&stream_i2c, &msg, 1);
		if (rv) {
			LOG_ERR("Streaming data block failed (ret=%d, "
				"offset_into_block=%d, total_block_size=%u,"
				"chunk_size=%d)",
				rv, chunk_offset, buf_len,
				TPS_STREAM_CHUNK_SIZE);
			break;
		}
	}

	k_mutex_unlock(&data->lock);

	if (rv == 0) {
		LOG_DBG("  Block complete (%u)", buf_len);
	}
	return rv;
}

int tps_rd_version(const struct device *dev, union reg_version *buf)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = tps_xfer_reg(&config->i2c, REG_VERSION, buf->raw_value,
			   sizeof(union reg_version), I2C_MSG_READ);
	k_mutex_unlock(&data->lock);

	return ret;
}

int tps_rd_customer_use(const struct device *dev, union reg_customer_use *buf)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = tps_xfer_reg(&config->i2c, REG_CUSTOMER_USE, buf->raw_value,
			   sizeof(union reg_customer_use), I2C_MSG_READ);
	k_mutex_unlock(&data->lock);

	return ret;
}

/**
 * @brief Convert a 4CC command/task enum to a NUL-terminated printable string
 *
 * @param task The 4CC task enum
 * @param str_out Pointer to a char array capable of holding 5 characters where
 *        the output will be written to.
 */
static void command_task_to_string(enum command_task task, char str_out[5])
{
	if (task == 0) {
		const char no_task[5] = "0000";
		strncpy(str_out, no_task, strlen(no_task));
		return;
	}

	str_out[0] = (((uint32_t)task) >> 0);
	str_out[1] = (((uint32_t)task) >> 8);
	str_out[2] = (((uint32_t)task) >> 16);
	str_out[3] = (((uint32_t)task) >> 24);
	str_out[4] = '\0';
}

int run_task_sync(const struct device *dev, enum command_task task,
		  union reg_data *cmd_data, size_t write_len, size_t read_len,
		  uint8_t *user_buf)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	int64_t timeout;
	union reg_command cmd;
	int rv;
	char task_str[5];

	if (write_len > sizeof(union reg_data) ||
	    read_len > sizeof(union reg_data)) {
		return -EINVAL;
	}

	command_task_to_string(task, task_str);

	k_mutex_lock(&data->lock, K_FOREVER);

	/* Set up self-contained synchronous command call */
	if (cmd_data) {
		rv = tps_xfer_reg(&config->i2c, REG_DATA_FOR_CMD1,
				  cmd_data->raw_value, write_len,
				  I2C_MSG_WRITE);
		if (rv) {
			LOG_ERR("Cannot set command data for '%s' (%d)",
				task_str, rv);
			goto unlock_exit;
		}
	}

	cmd.command = task;

	rv = tps_xfer_reg(&config->i2c, REG_COMMAND_FOR_I2C1, cmd.raw_value,
			  sizeof(union reg_command), I2C_MSG_WRITE);
	if (rv) {
		LOG_ERR("Cannot set command for '%s' (%d)", task_str, rv);
		goto unlock_exit;
	}

	/* Poll for successful completion */
	timeout = k_uptime_get() + 1200;

	while (1) {
		k_sleep(TPS_4CC_POLL_DELAY);

		rv = tps_xfer_reg(&config->i2c, REG_COMMAND_FOR_I2C1,
				  cmd.raw_value, sizeof(union reg_command),
				  I2C_MSG_READ);
		if (rv) {
			LOG_ERR("Cannot poll command status for '%s' (%d)",
				task_str, rv);
			goto unlock_exit;
		}

		if (cmd.command == 0) {
			/* Command complete */
			break;
		} else if (cmd.command == 0x444d4321) {
			/* Unknown command ("!CMD") */
			LOG_ERR("Command '%s' is invalid", task_str);
			rv = -ENOTSUP;
			goto unlock_exit;
		}

		if (k_uptime_get() > timeout) {
			LOG_ERR("Command '%s' timed out", task_str);
			rv = -ETIMEDOUT;
			goto unlock_exit;
		}
	}

	LOG_INF("Command '%s' finished...", task_str);

	/* Read out success code */
	static union reg_data cmd_data_check;
	/* Ensure we read at least 1 byte for status check */
	size_t actual_read_len = (read_len > 0) ? read_len : 1;

	rv = tps_xfer_reg(&config->i2c, REG_DATA_FOR_CMD1,
			  cmd_data_check.raw_value, actual_read_len,
			  I2C_MSG_READ);
	if (rv) {
		LOG_ERR("Cannot get command result status for '%s' (%d)",
			task_str, rv);
		goto unlock_exit;
	}

	/* Data byte offset 0 is the return error code */
	if (cmd_data_check.data[0] != 0) {
		LOG_ERR("Command '%s' failed. Chip says %02x", task_str,
			cmd_data_check.data[0]);
		rv = -EIO; /* Or specific error code */
		goto unlock_exit;
	}

	LOG_INF("Command '%s' succeeded!!", task_str);

	/* Provide response data to user if a buffer is provided */
	if (user_buf != NULL) {
		memcpy(user_buf, cmd_data_check.data, actual_read_len);
	}

unlock_exit:
	k_mutex_unlock(&data->lock);
	return rv;
}

int tps_cmd_sbud(const struct device *dev, uint8_t en)
{
	union reg_data cmd_data;
	int ret;

	memset(&cmd_data, 0, sizeof(cmd_data));
	cmd_data.data[0] = en;

	ret = run_task_sync(dev, COMMAND_TASK_SBUD, &cmd_data, 1, 0, NULL);

	return ret;
}

int tps_cmd_sbdf(const struct device *dev, uint8_t flip)
{
	union reg_data cmd_data;
	int ret;

	memset(&cmd_data, 0, sizeof(cmd_data));
	cmd_data.data[0] = flip;

	ret = run_task_sync(dev, COMMAND_TASK_SBDF, &cmd_data, 1, 0, NULL);

	return ret;
}

int tps_cmd_data_role_swap(const struct device *dev, enum tps_pd_data_role role)
{
	enum command_task task = (role == TPS_PD_DATA_ROLE_DFP) ?
					 COMMAND_TASK_SWDF :
					 COMMAND_TASK_SWUF;

	return run_task_sync(dev, task, NULL, 0, 0, NULL);
}

int tps_cmd_disc(const struct device *dev, uint8_t delay)
{
	union reg_data cmd_data;
	int ret;

	memset(&cmd_data, 0, sizeof(cmd_data));
	cmd_data.data[0] = delay;

	ret = run_task_sync(dev, COMMAND_TASK_DISC, &cmd_data, 1, 0, NULL);

	return ret;
}

static int tps_set_debug_accessory_mode(const struct device *dev,
					enum tps_debug_accessory_mode mode);
#ifdef CONFIG_TPS6699X_INTERRUPTS
static int tps_configure_irq_masks(const struct device *dev);
static int tps_reinit_after_reset(const struct device *dev);
#endif

static bool tps_mode_is_ready(const union reg_mode *mode)
{
	uint32_t m = sys_get_le32(mode->data);

	return m == REG_MODE_APP0 || m == REG_MODE_APP1;
}

static bool tps_mode_is_operational(const union reg_mode *mode)
{
	uint32_t m = sys_get_le32(mode->data);

	return tps_mode_is_ready(mode) || m == REG_MODE_DSC0 ||
	       m == REG_MODE_DSC1 || m == REG_MODE_DSC;
}

static bool tps_vin_3v3_present(void)
{
	int host_vbus_mv = adc_ch_read(ADC_CH_PP5000_USB_HOST_VBUS);
	int pp3300_pg = gpio_get(GPIO_PP3300_PG_OD);
	int pp5000_cutoff = gpio_get(GPIO_PP5000_CUTOFF);

	/*
	 * PP3300_PG_OD has an internal pull-up and is Hi-Z when PP5000 is
	 * absent or cut off, so require valid Host VBUS (>4.0 V pre-divider),
	 * PP5000_CUTOFF deasserted (0), and PP3300 Power Good (1) before
	 * confirming TPS66994 VIN_3V3 is up.
	 */
	return host_vbus_mv > TPS_HOST_VBUS_MIN_MV && pp3300_pg == 1 &&
	       pp5000_cutoff == 0;
}

static int tps_rd_power_path_status(const struct device *dev,
				    union reg_power_path_status *buf)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = tps_xfer_reg(&config->i2c, REG_POWER_PATH_STATUS, buf->raw_value,
			   sizeof(union reg_power_path_status), I2C_MSG_READ);
	k_mutex_unlock(&data->lock);

	return ret;
}

static int tps_exit_dead_battery_if_ready(const struct device *dev)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	union reg_power_path_status pps;
	bool dead_battery;
	atomic_val_t fails;
	int rv;

	if (!tps_vin_3v3_present()) {
		atomic_set(&data->dbfg_fail_count, 0);
		return 0;
	}

	rv = tps_rd_power_path_status(dev, &pps);
	if (rv) {
		LOG_WRN("Failed to read Power Path Status (%d)", rv);
		return rv;
	}

	if (pps.power_source != TPS_POWER_SOURCE_VBUS) {
		if (pps.power_source == TPS_POWER_SOURCE_VIN_3V3) {
			atomic_set(&data->dbfg_fail_count, 0);
		}
		return 0;
	}

	if (atomic_get(&data->dbfg_fail_count) >= TPS_DBFG_MAX_RETRIES) {
		return 0;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	rv = tps_xfer_reg(&config->i2c, REG_BOOT_FLAG,
			  data->boot_flags_buf.raw_value,
			  sizeof(data->boot_flags_buf), I2C_MSG_READ);
	dead_battery = (rv == 0) &&
		       (data->boot_flags_buf.dead_battery_flag != 0);
	k_mutex_unlock(&data->lock);
	if (rv) {
		LOG_WRN("Failed to read Boot Flags (%d)", rv);
		return rv;
	}

	if (!dead_battery) {
		return 0;
	}

	LOG_INF("PDC in dead-battery mode with VIN_3V3 present; sending DBfg");
	rv = run_task_sync(dev, COMMAND_TASK_DBFG, NULL, 0, 0, NULL);
	if (rv) {
		fails = atomic_inc(&data->dbfg_fail_count) + 1;
		if (fails >= TPS_DBFG_MAX_RETRIES) {
			LOG_ERR("Failed to clear Dead Battery Flag (%d); "
				"giving up after %d attempts",
				rv, TPS_DBFG_MAX_RETRIES);
		} else {
			LOG_ERR("Failed to clear Dead Battery Flag (%d)", rv);
		}
		return rv;
	}

	rv = tps_rd_power_path_status(dev, &pps);
	if (rv == 0 && pps.power_source == TPS_POWER_SOURCE_VIN_3V3) {
		atomic_set(&data->dbfg_fail_count, 0);
		LOG_INF("DBfg complete; PDC power_source=%u (VIN_3V3)",
			pps.power_source);
	} else {
		fails = atomic_inc(&data->dbfg_fail_count) + 1;
		LOG_WRN("DBfg did not switch to VIN_3V3 (rv=%d, "
			"power_source=%u, attempt %ld/%d)",
			rv, rv == 0 ? pps.power_source : 0, (long)fails,
			TPS_DBFG_MAX_RETRIES);
	}

	return 0;
}

void tps_health_start(void)
{
#ifdef CONFIG_TPS6699X_INTERRUPTS
	const struct device *dev = DEVICE_DT_GET_ONE(ti_tps6699x);
	struct tps6699x_data *data;
	atomic_val_t prev;

	if (!device_is_ready(dev)) {
		return;
	}

	data = dev->data;
	if (!atomic_cas(&data->health_started, 0, 1)) {
		return;
	}

	do {
		prev = atomic_get(&data->health_pause_cnt);
		if (prev <= 0) {
			return;
		}
	} while (!atomic_cas(&data->health_pause_cnt, prev, prev - 1));

	if (prev == 1) {
		k_work_reschedule(&data->health_work, K_NO_WAIT);
	}
#endif
}

void tps_health_pause(const struct device *dev)
{
#ifdef CONFIG_TPS6699X_INTERRUPTS
	struct tps6699x_data *data;
	struct k_work_sync sync;

	if (!dev || !device_is_ready(dev)) {
		return;
	}

	data = dev->data;
	atomic_inc(&data->health_pause_cnt);
	if (k_current_get() != k_work_queue_thread_get(&k_sys_work_q)) {
		k_work_cancel_delayable_sync(&data->health_work, &sync);
	} else {
		k_work_cancel_delayable(&data->health_work);
	}
#else
	ARG_UNUSED(dev);
#endif
}

void tps_health_resume(const struct device *dev)
{
#ifdef CONFIG_TPS6699X_INTERRUPTS
	struct tps6699x_data *data;
	atomic_val_t prev;

	if (!dev || !device_is_ready(dev)) {
		return;
	}

	data = dev->data;
	do {
		prev = atomic_get(&data->health_pause_cnt);
		if (prev <= 0) {
			return;
		}
	} while (!atomic_cas(&data->health_pause_cnt, prev, prev - 1));

	if (prev == 1) {
		k_work_reschedule(&data->health_work,
				  K_MSEC(TPS_HEALTH_POLL_MS));
	}
#else
	ARG_UNUSED(dev);
#endif
}

void tps_on_host_connected(void)
{
#ifdef CONFIG_TPS6699X_INTERRUPTS
	const struct device *dev = DEVICE_DT_GET_ONE(ti_tps6699x);
	struct tps6699x_data *data;

	if (!device_is_ready(dev)) {
		return;
	}

	data = dev->data;
	atomic_set(&data->dbfg_fail_count, 0);
	if (atomic_get(&data->health_pause_cnt) == 0) {
		k_work_reschedule(&data->health_work, K_NO_WAIT);
	}
#endif
}

int tps_cmd_gaid(const struct device *dev, bool switch_banks)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	union reg_data cmd_data = { 0 };
	union reg_command cmd = { .command = COMMAND_TASK_GAID };
	union gaid_params params = {
		.switch_banks = switch_banks ? GAID_MAGIC_VALUE : 0,
		.copy_banks = 0,
	};
	union reg_mode mode;
	int64_t timeout;
	int ret;

	memcpy(cmd_data.data, &params, sizeof(params));

	/*
	 * GAID immediately cold-resets the TPS6699x MCU, making it unresponsive
	 * on I2C for ~1-1.6s instead of clearing REG_COMMAND_FOR_I2C1 like
	 * normal 4CC tasks. Pause health polling before acquiring the mutex,
	 * write the command directly, wait for boot, poll REG_MODE, and
	 * restore volatile interrupt/port configuration.
	 */
	tps_health_pause(dev);
	sbu_mux_pdc_hold();

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = tps_xfer_reg(&config->i2c, REG_DATA_FOR_CMD1, cmd_data.raw_value,
			   sizeof(params), I2C_MSG_WRITE);
	if (ret == 0) {
		ret = tps_xfer_reg(&config->i2c, REG_COMMAND_FOR_I2C1,
				   cmd.raw_value, sizeof(union reg_command),
				   I2C_MSG_WRITE);
	}
	if (ret) {
		k_mutex_unlock(&data->lock);
		sbu_mux_pdc_resume();
		tps_health_resume(dev);
		LOG_ERR("Cannot issue 'GAID' (%d)", ret);
		return ret;
	}

	k_sleep(TPS_GAID_BOOT_DELAY);

	timeout = k_uptime_get() + TPS_GAID_POLL_TIMEOUT_MS;
	while (1) {
		ret = tps_xfer_reg(&config->i2c, REG_MODE, mode.raw_value,
				   sizeof(union reg_mode), I2C_MSG_READ);
		if (ret == 0 && tps_mode_is_ready(&mode)) {
			break;
		}
		if (k_uptime_get() > timeout) {
			k_mutex_unlock(&data->lock);
			sbu_mux_pdc_resume();
			tps_health_resume(dev);
			LOG_ERR("Timed out waiting for PDC after 'GAID' (%d)",
				ret);
			return ret ? ret : -ETIMEDOUT;
		}
		k_sleep(TPS_GAID_POLL_DELAY);
	}
	k_mutex_unlock(&data->lock);

#ifdef CONFIG_TPS6699X_INTERRUPTS
	(void)tps_reinit_after_reset(dev);
#else
	if (data->forced_debug_accessory_mode != DEBUG_ACCESSORY_AUTO) {
		tps_set_debug_accessory_mode(dev,
					     data->forced_debug_accessory_mode);
	}
#endif

	(void)tps_exit_dead_battery_if_ready(dev);
	tps_health_resume(dev);

	return 0;
}

int tps_discover_identity(const struct device *dev,
			  union reg_rx_identity_sop *rx_id)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	int rv;

	/* Issue the AMDS task to start discovery */
	rv = run_task_sync(dev, COMMAND_TASK_AMDS, NULL, 0, 0, NULL);
	if (rv) {
		return rv;
	}

	/* Read the result from the register */
	k_mutex_lock(&data->lock, K_FOREVER);
	rv = tps_read_reg(&config->i2c, REG_RECEIVED_SOP_IDENTITY_DATA_OBJECT,
			  rx_id->raw_value, sizeof(union reg_rx_identity_sop));
	k_mutex_unlock(&data->lock);

	return rv;
}

int tps_rd_status_port(const struct device *dev, enum tps_port port,
		       union reg_status *buf)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = tps_xfer_reg_port(config, port, REG_STATUS, buf->raw_value,
				sizeof(union reg_status), I2C_MSG_READ);
	k_mutex_unlock(&data->lock);

	return ret;
}

int tps_rd_status(const struct device *dev, union reg_status *buf)
{
	return tps_rd_status_port(dev, TPS_PORT_DUT, buf);
}

int tps_rd_active_pdo(const struct device *dev, enum tps_port port,
		      uint32_t *pdo)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	int ret;
	uint8_t raw[4] = { 0 };

	if (!pdo) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = tps_read_reg_port(config, port, REG_ACTIVE_PDO_CONTRACT, raw,
				sizeof(raw));
	k_mutex_unlock(&data->lock);

	if (ret == 0) {
		*pdo = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) |
		       ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
	}
	return ret;
}

int tps_rd_active_rdo(const struct device *dev, enum tps_port port,
		      uint32_t *rdo)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	int ret;
	uint8_t raw[4] = { 0 };

	if (!rdo) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = tps_read_reg_port(config, port, REG_ACTIVE_RDO_CONTRACT, raw,
				sizeof(raw));
	k_mutex_unlock(&data->lock);

	if (ret == 0) {
		*rdo = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) |
		       ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
	}
	return ret;
}

int tps_rd_port_config(const struct device *dev, union reg_port_config *buf)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = tps_xfer_reg(&config->i2c, REG_PORT_CONFIGURATION, buf->raw_value,
			   sizeof(union reg_port_config), I2C_MSG_READ);
	k_mutex_unlock(&data->lock);

	return ret;
}

int tps_wr_port_config(const struct device *dev, union reg_port_config *buf)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = tps_xfer_reg(&config->i2c, REG_PORT_CONFIGURATION, buf->raw_value,
			   sizeof(union reg_port_config), I2C_MSG_WRITE);
	k_mutex_unlock(&data->lock);

	return ret;
}

void tps_decode_identity(const union reg_rx_identity_sop *rx_id,
			 struct tps_pd_identity *id)
{
	memset(id, 0, sizeof(*id));

	if (rx_id->response_type != 1) { /* Not ACK */
		return;
	}

	if (rx_id->num_valid_vdos > 0) {
		/* ID Header VDO is at index 0 */
		uint32_t id_header = rx_id->vdo[0];

		id->usb_host = (id_header >> 31) & 1;
		id->usb_device = (id_header >> 30) & 1;
		id->vid = id_header & 0xFFFF;
	}

	if (rx_id->num_valid_vdos > 2) {
		/* Product VDO is at index 2 */
		uint32_t product_vdo = rx_id->vdo[2];

		id->pid = (product_vdo >> 16) & 0xFFFF;
	}
}

static int tps_ensure_dut_data_role(const struct device *dev,
				    enum tps_pd_data_role target_role)
{
	union reg_status status;
	int rv;

	rv = tps_rd_status_port(dev, TPS_PORT_DUT, &status);
	if (rv != 0) {
		LOG_ERR("DUT Port: Failed to read status (%d)", rv);
		return rv;
	}

	if (!status.plug_present) {
		LOG_INF("DUT Port: No DUT connected; skipping data role swap");
		return 0;
	}

	if (status.data_role == target_role) {
		return 0;
	}

	LOG_INF("DUT Port: Swapping Maui data role to %s",
		target_role == TPS_PD_DATA_ROLE_UFP ? "UFP (DUT Host)" :
						      "DFP (DUT Device)");

	rv = tps_cmd_data_role_swap(dev, target_role);
	if (rv != 0) {
		LOG_ERR("DUT Port: Data role swap command failed (%d)", rv);
		return rv;
	}

	for (int i = 0; i < TPS_DR_SWAP_POLL_ATTEMPTS; i++) {
		k_msleep(TPS_DR_SWAP_POLL_DELAY_MS);
		rv = tps_rd_status_port(dev, TPS_PORT_DUT, &status);
		if (rv != 0) {
			LOG_ERR("DUT Port: Failed to poll status after DR_Swap (%d)",
				rv);
			return rv;
		}
		if (!status.plug_present || status.data_role == target_role) {
			return 0;
		}
	}

	LOG_WRN("DUT Port: Data role swap to %s timed out/rejected (still %s)",
		target_role == TPS_PD_DATA_ROLE_UFP ? "UFP" : "DFP",
		status.data_role ? "DFP" : "UFP");
	return -ETIMEDOUT;
}

int tps_dut_set_pendrive_mode(const struct device *dev, bool active)
{
	struct tps6699x_data *data;
	enum tps_pd_data_role desired;
	bool was_active;

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}

	data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);
	was_active = data->pendrive_dut_active;
	data->pendrive_dut_active = active;
	desired = data->dut_desired_role;
	k_mutex_unlock(&data->lock);

	if (active) {
		return tps_ensure_dut_data_role(dev, TPS_PD_DATA_ROLE_UFP);
	}

	if (!was_active) {
		return 0;
	}

	return tps_ensure_dut_data_role(dev, desired);
}

#ifdef CONFIG_TPS6699X_INTERRUPTS
static void tps_update_leds(struct tps6699x_data *data)
{
	if (!data->charger_connected) {
		led_set_pattern(LED_AMBER, LED_PATTERN_OFF);
	} else if (data->dut_connected) {
		led_set_pattern(LED_AMBER, LED_PATTERN_BLINK_SLOW);
	} else {
		led_set_pattern(LED_AMBER, LED_PATTERN_SOLID_ON);
	}
}

static void tps_handle_new_contract_dut(struct tps6699x_data *data)
{
	const struct device *dev = data->dev;
	int rv;
	union reg_rx_identity_sop rx_id;
	struct tps_pd_identity id;
	union reg_status status;
	enum tps_pd_data_role desired_role;
	enum bypass_mode_t target_bypass;
	bool force_swap = false;
	bool pendrive_active;

	LOG_INF("DUT Port: Handling New Contract");

	data->dut_connected = true;
	tps_update_leds(data);

	/* Issue the AMDs 4CC command to force discovery */
	rv = tps_discover_identity(dev, &rx_id);
	if (rv) {
		LOG_ERR("Failed to discover identity: %d", rv);
		goto contract_done;
	}

	tps_decode_identity(&rx_id, &id);

	/* Read current status to check data role */
	rv = tps_rd_status_port(dev, TPS_PORT_DUT, &status);
	if (rv) {
		LOG_ERR("Failed to read status: %d", rv);
		goto contract_done;
	}

	/*
	 * For Pixel Phone, Maui should stay as DFP.
	 * For Chromebook, Maui should swap to UFP if possible.
	 * DFP/UFP roles need to be aligned with Mux direction, except while
	 * USB-C pendrive-to-DUT mode overrides Maui to UFP (DUT as USB Host).
	 */
	if (id.usb_host == 1 && id.usb_device == 1) {
		LOG_INF("Detected Android Phone");
		desired_role = TPS_PD_DATA_ROLE_DFP;
		target_bypass = BYPASS_MODE_DIRECT;
		force_swap = true;
	} else if (id.usb_host == 1 && id.usb_device == 0) {
		LOG_INF("Detected Chromebook");
		desired_role = TPS_PD_DATA_ROLE_UFP;
		target_bypass = BYPASS_MODE_H2H;
		force_swap = true;
	} else {
		LOG_INF("Detected Unknown Device (Host=%d, Dev=%d)",
			id.usb_host, id.usb_device);
		desired_role = TPS_PD_DATA_ROLE_UFP;
		target_bypass = BYPASS_MODE_H2H;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	data->dut_desired_role = desired_role;
	pendrive_active = data->pendrive_dut_active;
	k_mutex_unlock(&data->lock);

	if (pendrive_active) {
		if (status.data_role != TPS_PD_DATA_ROLE_UFP) {
			LOG_INF("Pendrive DUT active: swapping to UFP (DUT Host)");
			tps_cmd_data_role_swap(dev, TPS_PD_DATA_ROLE_UFP);
		}
	} else if (force_swap && status.data_role != desired_role) {
		LOG_INF("Swapping to %s for %s",
			desired_role == TPS_PD_DATA_ROLE_DFP ? "DFP" : "UFP",
			desired_role == TPS_PD_DATA_ROLE_DFP ? "Phone" :
							       "Chromebook");
		tps_cmd_data_role_swap(dev, desired_role);
	}

	bypass_set_mode(target_bypass);

contract_done:
	sbu_mux_pdc_resume();
}

static void tps_handle_new_contract_charger(struct tps6699x_data *data)
{
	const struct device *dev = data->dev;
	union reg_status status;
	uint32_t pdo = 0;
	int rv;

	LOG_INF("Charger Port: Handling New Contract");

	data->charger_connected = true;
	tps_update_leds(data);

	rv = tps_rd_status_port(dev, TPS_PORT_CHARGER, &status);
	if (rv == 0) {
		LOG_INF("Charger Port Status: Plug=%d, Role=%s, DataRole=%s",
			status.plug_present,
			status.port_role ? "Source" : "Sink",
			status.data_role ? "DFP" : "UFP");
	}

	rv = tps_rd_active_pdo(dev, TPS_PORT_CHARGER, &pdo);
	if (rv == 0 && pdo != 0) {
		LOG_INF("Charger Port Active PDO: 0x%08x", pdo);
	}
}

static void tps_handle_device_incompatible(struct tps6699x_data *data)
{
	const struct device *dev = data->dev;
	union reg_port_config port_cfg;
	int rv;

	if (data->forced_debug_accessory_mode != DEBUG_ACCESSORY_AUTO) {
		return;
	}

	LOG_INF("Handling Device Incompatible Error");

	/* Read Port Configuration (0x28) */
	rv = tps_rd_port_config(dev, &port_cfg);
	if (rv) {
		LOG_ERR("Failed to read Port Config: %d", rv);
		return;
	}

	if (port_cfg.debug_accessory_ad_enable == 0) {
		return;
	}

	/* Disable Debug Accessory Advertisement by clearing bit 6 */
	port_cfg.debug_accessory_ad_enable = 0;

	/* Write back Port Configuration (0x28) */
	rv = tps_wr_port_config(dev, &port_cfg);
	if (rv) {
		LOG_ERR("Failed to write Port Config: %d", rv);
		return;
	}

	LOG_INF("Debug Accessory Advertisement disabled on Port A");
}

static void tps_re_enable_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct tps6699x_data *data =
		CONTAINER_OF(dwork, struct tps6699x_data, re_enable_work);
	const struct device *dev = data->dev;
	union reg_status status;
	union reg_port_config port_cfg;
	int rv;

	/* Read Status (0x1A) to check plug presence on DUT */
	rv = tps_rd_status_port(dev, TPS_PORT_DUT, &status);
	if (rv) {
		LOG_ERR("Failed to read Status: %d", rv);
		return;
	}

	if (status.plug_present != 0) {
		/* Device re-connected or never disconnected, nothing to do */
		return;
	}

	data->dut_connected = false;
	k_mutex_lock(&data->lock, K_FOREVER);
	data->dut_desired_role = TPS_PD_DATA_ROLE_UFP;
	k_mutex_unlock(&data->lock);
	tps_update_leds(data);

	/* Reset Mux to default Bridge Mode */
	bypass_set_mode(BYPASS_MODE_H2H);

	/* Read Port Configuration (0x28) */
	rv = tps_rd_port_config(dev, &port_cfg);
	if (rv) {
		LOG_ERR("Failed to read Port Config: %d", rv);
		return;
	}

	if (port_cfg.debug_accessory_ad_enable == 1) {
		/* Already enabled, nothing to do */
		return;
	}

	/* Re-enable Debug Accessory Advertisement by setting bit 6 */
	port_cfg.debug_accessory_ad_enable = 1;

	/* Write back Port Configuration (0x28) */
	rv = tps_wr_port_config(dev, &port_cfg);
	if (rv) {
		LOG_ERR("Failed to write Port Config: %d", rv);
		return;
	}

	LOG_INF("Debug Accessory Advertisement re-enabled on Port A");
}

static void tps_handle_plug_insert_or_removal_dut(struct tps6699x_data *data)
{
	const struct device *dev = data->dev;
	union reg_status status;
	int rv;

	rv = tps_rd_status_port(dev, TPS_PORT_DUT, &status);
	if (rv) {
		LOG_ERR("Failed to read DUT Status: %d", rv);
		return;
	}

	LOG_INF("DUT Port: Plug event (plug_present=%d)", status.plug_present);

	data->dut_connected = (status.plug_present != 0);
	tps_update_leds(data);

	bypass_cycle_h2h();

	if (data->forced_debug_accessory_mode != DEBUG_ACCESSORY_AUTO) {
		return;
	}

	/* If plug is not present (disconnection), reset debug accessory
	 * advertisement to default (enabled) */
	if (status.plug_present == 0) {
		LOG_INF("DUT Disconnection detected, scheduling Port A config reset");

		/* Schedule re-enabling after a delay to avoid loops and
		 * debounce. 500ms is chosen to be longer than a typical port
		 * reset duration.
		 */
		k_work_reschedule(&data->re_enable_work, K_MSEC(500));
	} else {
		LOG_INF("DUT Connection detected, canceling any pending Port A config reset");
		/* Cancel any pending re-enable if a device is connected */
		k_work_cancel_delayable(&data->re_enable_work);
	}
}

static void
tps_handle_plug_insert_or_removal_charger(struct tps6699x_data *data)
{
	const struct device *dev = data->dev;
	union reg_status status;
	int rv;

	rv = tps_rd_status_port(dev, TPS_PORT_CHARGER, &status);
	if (rv) {
		LOG_ERR("Failed to read Charger Status: %d", rv);
		return;
	}

	LOG_INF("Charger Port: Plug event (plug_present=%d)",
		status.plug_present);

	data->charger_connected = (status.plug_present != 0);
	tps_update_leds(data);
}

static void tps_irq_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct tps6699x_data *data =
		CONTAINER_OF(dwork, struct tps6699x_data, irq_work);
	const struct device *dev = data->dev;
	const struct tps6699x_config *config = dev->config;
	union reg_interrupt irq_evt1 = { 0 };
	union reg_interrupt irq_evt2 = { 0 };
	int rv1;
	int rv2;
	int clr1 = 0;
	int clr2 = 0;
	int i;
	bool irq1_pending = false;
	bool irq2_pending = false;
	bool patch_loaded = false;

	/* Read pending interrupt events for Port 1 (DUT) at address 0x20 */
	k_mutex_lock(&data->lock, K_FOREVER);
	rv1 = tps_read_reg_port(config, TPS_PORT_DUT,
				REG_INTERRUPT_EVENT_FOR_I2C1,
				irq_evt1.raw_value,
				sizeof(union reg_interrupt));
	k_mutex_unlock(&data->lock);
	if (rv1) {
		LOG_ERR("Read DUT IRQ events failed (%d)", rv1);
	} else {
		for (i = 0; i < sizeof(union reg_interrupt); i++) {
			if (irq_evt1.raw_value[i]) {
				irq1_pending = true;
				break;
			}
		}
	}

	/* Read pending interrupt events for Port 2 (Charger) at address 0x24 */
	k_mutex_lock(&data->lock, K_FOREVER);
	rv2 = tps_read_reg_port(config, TPS_PORT_CHARGER,
				REG_INTERRUPT_EVENT_FOR_I2C1,
				irq_evt2.raw_value,
				sizeof(union reg_interrupt));
	k_mutex_unlock(&data->lock);
	if (rv2) {
		LOG_ERR("Read Charger IRQ events failed (%d)", rv2);
	} else {
		for (i = 0; i < sizeof(union reg_interrupt); i++) {
			if (irq_evt2.raw_value[i]) {
				irq2_pending = true;
				break;
			}
		}
	}

	if (irq1_pending) {
		LOG_INF("DUT IRQ Event: 0x%02x%02x%02x%02x b4=0x%02x b10=0x%02x "
			"(plug=%d, producer=%d, consumer=%d, patch=%d)",
			irq_evt1.raw_value[0], irq_evt1.raw_value[1],
			irq_evt1.raw_value[2], irq_evt1.raw_value[3],
			irq_evt1.raw_value[4], irq_evt1.raw_value[10],
			irq_evt1.plug_insert_or_removal,
			irq_evt1.new_contract_as_producer,
			irq_evt1.new_contract_as_consumer,
			irq_evt1.patch_loaded);

		/* Clear handled interrupts on Port 1 */
		k_mutex_lock(&data->lock, K_FOREVER);
		clr1 = tps_write_reg_port(config, TPS_PORT_DUT,
					  REG_INTERRUPT_CLEAR_FOR_I2C1,
					  irq_evt1.raw_value,
					  sizeof(union reg_interrupt));
		k_mutex_unlock(&data->lock);
		if (clr1) {
			LOG_ERR("Clear DUT IRQ events failed (%d)", clr1);
		}
		if (irq_evt1.patch_loaded) {
			patch_loaded = true;
		}
	}

	if (irq2_pending) {
		LOG_INF("Charger IRQ Event: 0x%02x%02x%02x%02x b4=0x%02x "
			"b10=0x%02x (plug=%d, producer=%d, consumer=%d, patch=%d)",
			irq_evt2.raw_value[0], irq_evt2.raw_value[1],
			irq_evt2.raw_value[2], irq_evt2.raw_value[3],
			irq_evt2.raw_value[4], irq_evt2.raw_value[10],
			irq_evt2.plug_insert_or_removal,
			irq_evt2.new_contract_as_producer,
			irq_evt2.new_contract_as_consumer,
			irq_evt2.patch_loaded);

		/* Clear handled interrupts on Port 2 */
		k_mutex_lock(&data->lock, K_FOREVER);
		clr2 = tps_write_reg_port(config, TPS_PORT_CHARGER,
					  REG_INTERRUPT_CLEAR_FOR_I2C1,
					  irq_evt2.raw_value,
					  sizeof(union reg_interrupt));
		k_mutex_unlock(&data->lock);
		if (clr2) {
			LOG_ERR("Clear Charger IRQ events failed (%d)", clr2);
		}
		if (irq_evt2.patch_loaded) {
			patch_loaded = true;
		}
	}

	if (patch_loaded) {
		/*
		 * Asynchronous PDC reload/reset detected. Defer full state
		 * restoration to health_work so mode readiness and pause state
		 * (GAID/FWUP) are honored cleanly.
		 */
		LOG_WRN("PDC patch_loaded IRQ detected; scheduling recovery");
		atomic_set(&data->reinit_pending, 1);
		if (atomic_get(&data->health_pause_cnt) == 0) {
			k_work_reschedule(&data->health_work, K_NO_WAIT);
		}
	} else {
		if (irq1_pending) {
			/*
			 * Process Port 1 (DUT) Interrupts. Handle plug events
			 * before new_contract so bypass_cycle_h2h() gates DUT
			 * mux OEs before bypass_set_mode() runs and a
			 * simultaneous unplug skips stale contract setup.
			 */
			if (irq_evt1.plug_insert_or_removal) {
				tps_handle_plug_insert_or_removal_dut(data);
			}
			if ((irq_evt1.new_contract_as_producer ||
			     irq_evt1.new_contract_as_consumer) &&
			    (!irq_evt1.plug_insert_or_removal ||
			     data->dut_connected)) {
				tps_handle_new_contract_dut(data);
			}
			if (irq_evt1.device_incompatible_error) {
				tps_handle_device_incompatible(data);
			}
		}

		if (irq2_pending) {
			/* Process Port 2 (Charger) Interrupts */
			if (irq_evt2.new_contract_as_producer ||
			    irq_evt2.new_contract_as_consumer) {
				tps_handle_new_contract_charger(data);
			}
			if (irq_evt2.plug_insert_or_removal) {
				tps_handle_plug_insert_or_removal_charger(data);
			}
		}
	}

	if (rv1 != 0 || rv2 != 0 || clr1 != 0 || clr2 != 0) {
		if (data->irq_err_count < UINT8_MAX) {
			data->irq_err_count++;
		}
		data->irq_burst_count = 0;

		/*
		 * I2C NACK (-ENXIO) often indicates a mid-runtime PDC POR
		 * reset. Ensure health_work checks mode/masks promptly without
		 * pushing back an already-sooner deadline.
		 */
		if (atomic_get(&data->health_pause_cnt) == 0) {
			k_ticks_t rem = k_work_delayable_remaining_get(
				&data->health_work);
			if (!k_work_delayable_is_pending(&data->health_work) ||
			    k_ticks_to_ms_floor64(rem) >
				    TPS_HEALTH_ERR_KICK_MS) {
				k_work_reschedule(
					&data->health_work,
					K_MSEC(TPS_HEALTH_ERR_KICK_MS));
			}
		}

		if (gpio_pin_get_dt(&config->irq_gpio) > 0) {
			uint32_t delay_ms =
				MIN((uint32_t)data->irq_err_count *
					    TPS_IRQ_ERR_BACKOFF_STEP_MS,
				    TPS_IRQ_ERR_BACKOFF_MAX_MS);

			k_work_reschedule(&data->irq_work, K_MSEC(delay_ms));
		}
		return;
	}

	data->irq_err_count = 0;

	/* If IRQ is still asserted, re-schedule with burst cap / backoff */
	if (gpio_pin_get_dt(&config->irq_gpio) > 0) {
		if ((irq1_pending || irq2_pending) &&
		    data->irq_burst_count < TPS_IRQ_MAX_BURST) {
			data->irq_burst_count++;
			LOG_DBG("IRQ still asserted, re-scheduling work");
			k_work_reschedule(&data->irq_work, K_NO_WAIT);
		} else {
			uint32_t delay_ms = (irq1_pending || irq2_pending) ?
						    TPS_IRQ_BURST_YIELD_MS :
						    TPS_IRQ_STUCK_BACKOFF_MS;

			data->irq_burst_count = 0;
			LOG_DBG("IRQ still asserted, yielding %u ms", delay_ms);
			k_work_reschedule(&data->irq_work, K_MSEC(delay_ms));
		}
	} else {
		data->irq_burst_count = 0;
	}
}

static void tps_irq_handler(const struct device *dev, struct gpio_callback *cb,
			    uint32_t pins)
{
	struct tps6699x_data *data =
		CONTAINER_OF(cb, struct tps6699x_data, irq_cb);
	k_work_reschedule(&data->irq_work, K_NO_WAIT);
}
#endif

static int cmd_pdc_sbud_handler(const struct shell *sh, size_t argc,
				char **argv)
{
	const struct device *dev = DEVICE_DT_GET_ONE(ti_tps6699x);
	int rv;
	long val;
	char *endptr;

	if (!device_is_ready(dev)) {
		shell_error(sh, "TPS6699x device not ready");
		return -ENODEV;
	}

	val = strtol(argv[1], &endptr, 0);
	if (*endptr != '\0' || (val != 0 && val != 1)) {
		shell_error(sh, "Invalid argument. Must be 0 or 1.");
		return -EINVAL;
	}

	shell_print(sh, "Sending SBUd command with data: %ld", val);

	rv = tps_cmd_sbud(dev, (uint8_t)val);
	if (rv) {
		shell_error(sh, "SBUd command failed: %d", rv);
		return rv;
	}

	shell_print(sh, "SBUd command successful");
	return 0;
}

static int cmd_pdc_sbdf_handler(const struct shell *sh, size_t argc,
				char **argv)
{
	const struct device *dev = DEVICE_DT_GET_ONE(ti_tps6699x);
	int rv;
	long val;
	char *endptr;

	if (!device_is_ready(dev)) {
		shell_error(sh, "TPS6699x device not ready");
		return -ENODEV;
	}

	val = strtol(argv[1], &endptr, 0);
	if (*endptr != '\0' || (val != 0 && val != 1)) {
		shell_error(sh, "Invalid argument. Must be 0 or 1.");
		return -EINVAL;
	}

	shell_print(sh, "Sending SBDF command with data: %ld", val);

	rv = tps_cmd_sbdf(dev, (uint8_t)val);
	if (rv) {
		shell_error(sh, "SBDF command failed: %d", rv);
		return rv;
	}

	shell_print(sh, "SBDF command successful");
	return 0;
}

static int cmd_pdc_dr_swap_handler(const struct shell *sh, size_t argc,
				   char **argv)
{
	const struct device *dev = DEVICE_DT_GET_ONE(ti_tps6699x);
	int rv;
	enum tps_pd_data_role role;

	if (!device_is_ready(dev)) {
		shell_error(sh, "TPS6699x device not ready");
		return -ENODEV;
	}

	if (strcmp(argv[1], "dfp") == 0) {
		role = TPS_PD_DATA_ROLE_DFP;
	} else if (strcmp(argv[1], "ufp") == 0) {
		role = TPS_PD_DATA_ROLE_UFP;
	} else {
		shell_error(sh, "Invalid argument. Use dfp|ufp");
		return -EINVAL;
	}

	shell_print(sh, "Sending DR_Swap command to become %s", argv[1]);

	rv = tps_cmd_data_role_swap(dev, role);
	if (rv) {
		shell_error(sh, "DR_Swap command failed: %d", rv);
		return rv;
	}

	shell_print(sh, "DR_Swap command successful");
	return 0;
}

static void tps_print_port_status(const struct shell *sh,
				  const struct device *dev, enum tps_port port)
{
	const char *port_name = (port == TPS_PORT_DUT) ? "DUT (Port 1)" :
							 "Charger (Port 2)";
	union reg_status status;
	uint32_t pdo = 0;
	uint32_t rdo = 0;
	int rv;

	shell_print(sh, "=== PDC Status: %s ===", port_name);

	rv = tps_rd_status_port(dev, port, &status);
	if (rv) {
		shell_error(sh, "  Failed to read Status: %d", rv);
		return;
	}

	shell_print(sh, "  Plug Present:     %s",
		    status.plug_present ? "Yes" : "No");

	if (status.plug_present) {
		shell_print(sh, "  Connection State: %d",
			    status.connection_state);
		shell_print(sh, "  Orientation:      %s",
			    status.plug_orientation ? "Flipped (CC2)" :
						      "Normal (CC1)");
		shell_print(sh, "  Power Role:       %s",
			    status.port_role ? "Source" : "Sink");
		shell_print(sh, "  Data Role:        %s",
			    status.data_role ? "DFP (Host)" : "UFP (Device)");
		shell_print(sh, "  EPR Mode Active:  %s",
			    status.epr_mode_is_active ? "Yes" : "No");
	}

	/* Read Active PDO and RDO contracts */
	rv = tps_rd_active_pdo(dev, port, &pdo);
	if (rv == 0 && pdo != 0) {
		tps_rd_active_rdo(dev, port, &rdo);
		uint8_t pdo_type = (pdo >> 30) & 0x03;

		shell_print(sh, "  Active Contract:");
		shell_print(sh, "    Raw PDO:        0x%08x", pdo);
		shell_print(sh, "    Raw RDO:        0x%08x", rdo);

		if (pdo_type == 0) {
			/* Fixed Supply */
			uint32_t voltage_mv = ((pdo >> 10) & 0x3FF) * 50;
			uint32_t max_curr_ma = (pdo & 0x3FF) * 10;
			uint32_t op_curr_ma =
				rdo ? (((rdo >> 10) & 0x3FF) * 10) :
				      max_curr_ma;

			shell_print(sh, "    Type:           Fixed Supply");
			shell_print(sh, "    Voltage:        %d.%03d V",
				    voltage_mv / 1000, voltage_mv % 1000);
			shell_print(sh, "    Max Current:    %d.%02d A",
				    max_curr_ma / 1000,
				    (max_curr_ma % 1000) / 10);
			if (rdo) {
				shell_print(sh, "    Op Current:     %d.%02d A",
					    op_curr_ma / 1000,
					    (op_curr_ma % 1000) / 10);
			}
		} else if (pdo_type == 1) {
			/* Battery Supply */
			uint32_t max_v_mv = ((pdo >> 20) & 0x3FF) * 50;
			uint32_t min_v_mv = ((pdo >> 10) & 0x3FF) * 50;
			uint32_t max_p_mw = (pdo & 0x3FF) * 250;

			shell_print(sh, "    Type:           Battery Supply");
			shell_print(sh,
				    "    Voltage Range:  %d.%03d V - %d.%03d V",
				    min_v_mv / 1000, min_v_mv % 1000,
				    max_v_mv / 1000, max_v_mv % 1000);
			shell_print(sh, "    Max Power:      %d.%02d W",
				    max_p_mw / 1000, (max_p_mw % 1000) / 10);
		} else if (pdo_type == 2) {
			/* Variable Supply */
			uint32_t max_v_mv = ((pdo >> 20) & 0x3FF) * 50;
			uint32_t min_v_mv = ((pdo >> 10) & 0x3FF) * 50;
			uint32_t max_curr_ma = (pdo & 0x3FF) * 10;

			shell_print(sh, "    Type:           Variable Supply");
			shell_print(sh,
				    "    Voltage Range:  %d.%03d V - %d.%03d V",
				    min_v_mv / 1000, min_v_mv % 1000,
				    max_v_mv / 1000, max_v_mv % 1000);
			shell_print(sh, "    Max Current:    %d.%02d A",
				    max_curr_ma / 1000,
				    (max_curr_ma % 1000) / 10);
		} else if (pdo_type == 3) {
			/* APDO / PPS / AVS */
			uint8_t apdo_type = (pdo >> 28) & 0x03;
			if (apdo_type == 0) {
				/* SPR PPS */
				uint32_t min_v_mv = ((pdo >> 8) & 0xFF) * 100;
				uint32_t max_v_mv = ((pdo >> 17) & 0xFF) * 100;
				uint32_t max_curr_ma = (pdo & 0x7F) * 50;

				shell_print(
					sh,
					"    Type:           Augmented (PPS)");
				shell_print(
					sh,
					"    Voltage Range:  %d.%02d V - %d.%02d V",
					min_v_mv / 1000, (min_v_mv % 1000) / 10,
					max_v_mv / 1000,
					(max_v_mv % 1000) / 10);
				shell_print(sh, "    Max Current:    %d.%02d A",
					    max_curr_ma / 1000,
					    (max_curr_ma % 1000) / 10);
				if (rdo) {
					uint32_t op_v_mv =
						((rdo >> 9) & 0xFFF) * 20;
					uint32_t op_curr_ma = (rdo & 0x7F) * 50;
					shell_print(
						sh,
						"    PPS Output:     %d.%03d V, %d.%02d A",
						op_v_mv / 1000, op_v_mv % 1000,
						op_curr_ma / 1000,
						(op_curr_ma % 1000) / 10);
				}
			} else if (apdo_type == 1) {
				/* EPR AVS */
				uint32_t min_v_mv = ((pdo >> 8) & 0xFF) * 100;
				uint32_t max_v_mv = ((pdo >> 17) & 0x1FF) * 100;
				uint32_t pdp_w = pdo & 0xFF;

				shell_print(
					sh,
					"    Type:           Augmented (EPR AVS)");
				shell_print(
					sh,
					"    Voltage Range:  %d.%02d V - %d.%02d V",
					min_v_mv / 1000, (min_v_mv % 1000) / 10,
					max_v_mv / 1000,
					(max_v_mv % 1000) / 10);
				shell_print(sh, "    PDP Power:      %d W",
					    pdp_w);
			} else {
				shell_print(
					sh,
					"    Type:           Augmented (Reserved/Unknown)");
			}
		}
	} else {
		shell_print(sh, "  Active Contract:  None");
	}

	/* Measured VBUS via ADC */
	enum adc_type adc_ch = (port == TPS_PORT_DUT) ?
				       ADC_CH_PPVAR_USB_DUT_VBUS :
				       ADC_CH_PPVAR_USB_CHG_VBUS;
	int vbus_mv = adc_ch_read(adc_ch);
	if (vbus_mv >= 0) {
		shell_print(sh, "  Measured VBUS:    %d.%03d V (%d mV)",
			    vbus_mv / 1000, vbus_mv % 1000, vbus_mv);
	} else {
		shell_print(sh, "  Measured VBUS:    ADC read failed (%d)",
			    vbus_mv);
	}
}

static int cmd_pdc_status_handler(const struct shell *sh, size_t argc,
				  char **argv)
{
	const struct device *dev = DEVICE_DT_GET_ONE(ti_tps6699x);

	if (!device_is_ready(dev)) {
		shell_error(sh, "TPS6699x device not ready");
		return -ENODEV;
	}

	if (argc == 1 || strcmp(argv[1], "all") == 0) {
		tps_print_port_status(sh, dev, TPS_PORT_DUT);
		shell_print(sh, "");
		tps_print_port_status(sh, dev, TPS_PORT_CHARGER);
	} else if (strcmp(argv[1], "dut") == 0) {
		tps_print_port_status(sh, dev, TPS_PORT_DUT);
	} else if (strcmp(argv[1], "charger") == 0 ||
		   strcmp(argv[1], "chg") == 0) {
		tps_print_port_status(sh, dev, TPS_PORT_CHARGER);
	} else {
		shell_error(sh, "Usage: pdc status [dut|charger|all]");
		return -EINVAL;
	}

	return 0;
}

static int cmd_pdc_info_handler(const struct shell *sh, size_t argc,
				char **argv)
{
	int rv;
	const struct device *dev;
	union reg_mode mode;
	union reg_version version;
	union reg_customer_use customer_use;

	dev = DEVICE_DT_GET_ONE(ti_tps6699x);

	if (!device_is_ready(dev)) {
		shell_error(sh, "TPS6699x device not ready");
		return -ENODEV;
	}

	shell_print(sh, "Using TPS6699x device: %s", dev->name);

	rv = tps_rd_mode(dev, &mode);
	if (rv) {
		shell_error(sh, "Failed to read Mode: %d", rv);
		return rv;
	}
	shell_print(sh, "Mode: %c%c%c%c", mode.data[0], mode.data[1],
		    mode.data[2], mode.data[3]);

	rv = tps_rd_version(dev, &version);
	if (rv) {
		shell_error(sh, "Failed to read Version: %d", rv);
		return rv;
	}
	shell_print(sh, "Version: %08x", version.version);

	rv = tps_rd_customer_use(dev, &customer_use);
	if (rv) {
		shell_error(sh, "Failed to read Customer Version: %d", rv);
		return rv;
	}
	shell_print(sh, "App Config Version: %08x",
		    customer_use.app_config_version);
	shell_print(sh, "FW Version: %08x", customer_use.fw_version);

	return 0;
}

static int cmd_pdc_discovery_handler(const struct shell *sh, size_t argc,
				     char **argv)
{
	const struct device *dev = DEVICE_DT_GET_ONE(ti_tps6699x);
	int rv;
	union reg_rx_identity_sop rx_id;
	struct tps_pd_identity id;

	if (!device_is_ready(dev)) {
		shell_error(sh, "TPS6699x device not ready");
		return -ENODEV;
	}

	shell_print(sh, "Starting PD Discovery...");

	rv = tps_discover_identity(dev, &rx_id);
	if (rv) {
		shell_error(sh, "Discovery failed: %d", rv);
		return rv;
	}

	/* 1. Print Raw Data */
	shell_print(sh, "Raw Identity Data:");
	shell_print(sh, "  Response Type: %d", rx_id.response_type);
	shell_print(sh, "  Num VDOs: %d", rx_id.num_valid_vdos);

	for (int i = 0; i < rx_id.num_valid_vdos && i < 6; i++) {
		shell_print(sh, "  VDO%d: 0x%08x", i, rx_id.vdo[i]);
	}

	if (rx_id.response_type != 1) {
		shell_print(sh, "  (No ACK response)");
		return 0;
	}

	/* 2. Print Decoded Values */
	tps_decode_identity(&rx_id, &id);

	shell_print(sh, "Decoded Identity:");
	shell_print(sh, "  USB Host: %d", id.usb_host);
	shell_print(sh, "  USB Dev : %d", id.usb_device);
	shell_print(sh, "  VID     : 0x%04x", id.vid);
	shell_print(sh, "  PID     : 0x%04x", id.pid);

	return 0;
}

static int tps_set_debug_accessory_mode(const struct device *dev,
					enum tps_debug_accessory_mode mode)
{
	const struct tps6699x_config *config = dev->config;
	struct tps6699x_data *data = dev->data;
	union reg_port_config port_cfg;
	int rv;

	k_mutex_lock(&data->lock, K_FOREVER);
	data->forced_debug_accessory_mode = mode;

	rv = tps_xfer_reg(&config->i2c, REG_PORT_CONFIGURATION,
			  port_cfg.raw_value, sizeof(union reg_port_config),
			  I2C_MSG_READ);
	if (rv == 0) {
		port_cfg.debug_accessory_ad_enable =
			(mode != DEBUG_ACCESSORY_OFF) ? 1 : 0;
		rv = tps_xfer_reg(&config->i2c, REG_PORT_CONFIGURATION,
				  port_cfg.raw_value,
				  sizeof(union reg_port_config), I2C_MSG_WRITE);
	}
	k_mutex_unlock(&data->lock);

	return rv;
}

static int cmd_pdc_debug_accessory_handler(const struct shell *sh, size_t argc,
					   char **argv)
{
	const struct device *dev = DEVICE_DT_GET_ONE(ti_tps6699x);
	int rv;

	if (!device_is_ready(dev)) {
		shell_error(sh, "TPS6699x device not ready");
		return -ENODEV;
	}

	if (strcmp(argv[1], "auto") == 0) {
		rv = tps_set_debug_accessory_mode(dev, DEBUG_ACCESSORY_AUTO);
		if (rv) {
			shell_error(sh, "Failed to set debug accessory: %d",
				    rv);
			return rv;
		}
		shell_print(sh, "Debug Accessory set to auto mode");
	} else if (strcmp(argv[1], "on") == 0) {
		rv = tps_set_debug_accessory_mode(dev, DEBUG_ACCESSORY_ON);
		if (rv) {
			shell_error(sh, "Failed to set debug accessory: %d",
				    rv);
			return rv;
		}
		shell_print(sh, "Debug Accessory forced ON");
	} else if (strcmp(argv[1], "off") == 0) {
		rv = tps_set_debug_accessory_mode(dev, DEBUG_ACCESSORY_OFF);
		if (rv) {
			shell_error(sh, "Failed to set debug accessory: %d",
				    rv);
			return rv;
		}
		shell_print(sh, "Debug Accessory forced OFF");
	} else {
		shell_error(sh, "Invalid argument. Use auto|on|off");
		return -EINVAL;
	}

	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_pdc_cmds,
	SHELL_CMD_ARG(sbud, NULL, "Send SBUd command <0|1>",
		      cmd_pdc_sbud_handler, 2, 0),
	SHELL_CMD_ARG(sbdf, NULL, "Send SBDF command <0|1>",
		      cmd_pdc_sbdf_handler, 2, 0),
	SHELL_CMD_ARG(dr_swap, NULL, "Send DR_Swap command <dfp|ufp>",
		      cmd_pdc_dr_swap_handler, 2, 0),
	SHELL_CMD_ARG(status, NULL,
		      "Read and print current status [dut|charger|all]",
		      cmd_pdc_status_handler, 1, 1),
	SHELL_CMD_ARG(info, NULL, "Read and print chip info",
		      cmd_pdc_info_handler, 1, 0),
	SHELL_CMD_ARG(discovery, NULL,
		      "Trigger PD Discovery and print Identity",
		      cmd_pdc_discovery_handler, 1, 0),
	SHELL_CMD_ARG(debug_accessory, NULL,
		      "Toggle Debug Accessory mode <auto|on|off>",
		      cmd_pdc_debug_accessory_handler, 2, 0),
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(pdc, &sub_pdc_cmds, "PDC commands", NULL);

#ifdef CONFIG_TPS6699X_INTERRUPTS
static void tps_build_irq_mask(enum tps_port port, union reg_interrupt *mask)
{
	memset(mask, 0, sizeof(*mask));
	mask->new_contract_as_producer = 1;
	mask->new_contract_as_consumer = 1;
	mask->plug_insert_or_removal = 1;

	if (port == TPS_PORT_DUT) {
		mask->device_incompatible_error = 1;
	}
}

static bool tps_irq_mask_ok(enum tps_port port,
			    const union reg_interrupt *actual)
{
	union reg_interrupt required;

	tps_build_irq_mask(port, &required);
	for (size_t i = 0; i < sizeof(union reg_interrupt); i++) {
		if ((actual->raw_value[i] & required.raw_value[i]) !=
		    required.raw_value[i]) {
			return false;
		}
	}

	return true;
}

static int tps_configure_irq_masks(const struct device *dev)
{
	const struct tps6699x_config *cfg = dev->config;
	struct tps6699x_data *data = dev->data;
	union reg_interrupt patch_clr = { .patch_loaded = 1 };
	union reg_interrupt irq_mask1;
	union reg_interrupt irq_mask2;
	int ret1;
	int ret2;

	tps_build_irq_mask(TPS_PORT_DUT, &irq_mask1);
	tps_build_irq_mask(TPS_PORT_CHARGER, &irq_mask2);

	/*
	 * Clear any stale boot-time patch_loaded event on both ports before
	 * configuring runtime interrupt masks. Note: TPS66994 APP1 firmware
	 * (v20_0325_100W) ignores writes to patch_loaded (bit 80) in 0x16, so
	 * we only write the operational mask bits and rely on periodic mask
	 * verification (plus patch_loaded handling if ever raised).
	 */
	k_mutex_lock(&data->lock, K_FOREVER);
	(void)tps_write_reg_port(cfg, TPS_PORT_DUT,
				 REG_INTERRUPT_CLEAR_FOR_I2C1,
				 patch_clr.raw_value,
				 sizeof(union reg_interrupt));
	(void)tps_write_reg_port(cfg, TPS_PORT_CHARGER,
				 REG_INTERRUPT_CLEAR_FOR_I2C1,
				 patch_clr.raw_value,
				 sizeof(union reg_interrupt));
	ret1 = tps_write_reg_port(cfg, TPS_PORT_DUT,
				  REG_INTERRUPT_MASK_FOR_I2C1,
				  irq_mask1.raw_value,
				  sizeof(union reg_interrupt));
	k_mutex_unlock(&data->lock);

	if (ret1 == 0) {
		LOG_INF("TPS6699X DUT (Port 1) Interrupt Unmasked");
	} else {
		LOG_ERR("Failed to write DUT IRQ mask: %d", ret1);
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret2 = tps_write_reg_port(cfg, TPS_PORT_CHARGER,
				  REG_INTERRUPT_MASK_FOR_I2C1,
				  irq_mask2.raw_value,
				  sizeof(union reg_interrupt));
	k_mutex_unlock(&data->lock);

	if (ret2 == 0) {
		LOG_INF("TPS6699X Charger (Port 2) Interrupt Unmasked");
	} else {
		LOG_ERR("Failed to write Charger IRQ mask: %d", ret2);
	}

	return ret1 ? ret1 : ret2;
}

static int tps_reinit_after_reset(const struct device *dev)
{
	struct tps6699x_data *data = dev->data;
	union reg_status status_dut;
	union reg_status status_chg;
	bool was_dut_connected;
	int mask_rv;

	k_work_cancel_delayable(&data->re_enable_work);
	atomic_set(&data->reinit_pending, 0);
	atomic_set(&data->dbfg_fail_count, 0);
	/*
	 * Reset sbu_mux cached mux_en=0 and hold polling while restoring PDC
	 * state across both GAID and asynchronous POR resets.
	 */
	sbu_mux_pdc_hold();
	mask_rv = tps_configure_irq_masks(dev);

	if (data->forced_debug_accessory_mode != DEBUG_ACCESSORY_AUTO) {
		tps_set_debug_accessory_mode(dev,
					     data->forced_debug_accessory_mode);
	}

	if (tps_rd_status_port(dev, TPS_PORT_CHARGER, &status_chg) == 0) {
		data->charger_connected = (status_chg.plug_present != 0);
	}
	if (tps_rd_status_port(dev, TPS_PORT_DUT, &status_dut) == 0) {
		uint32_t pdo = 0;

		was_dut_connected = data->dut_connected;
		data->dut_connected = (status_dut.plug_present != 0);
		if (data->dut_connected) {
			tps_handle_plug_insert_or_removal_dut(data);
			if (tps_rd_active_pdo(dev, TPS_PORT_DUT, &pdo) == 0 &&
			    pdo != 0) {
				tps_handle_new_contract_dut(data);
			}
		} else {
			if (was_dut_connected) {
				k_mutex_lock(&data->lock, K_FOREVER);
				data->dut_desired_role = TPS_PD_DATA_ROLE_UFP;
				k_mutex_unlock(&data->lock);
				bypass_set_mode(BYPASS_MODE_H2H);
			}
			sbu_mux_pdc_resume();
		}
	}
	tps_update_leds(data);
	k_work_reschedule(&data->irq_work, K_NO_WAIT);

	return mask_rv;
}

static void tps_health_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct tps6699x_data *data =
		CONTAINER_OF(dwork, struct tps6699x_data, health_work);
	const struct device *dev = data->dev;
	const struct tps6699x_config *cfg = dev->config;
	union reg_mode mode;
	union reg_interrupt mask1 = { 0 };
	union reg_interrupt mask2 = { 0 };
	uint32_t next_delay_ms = TPS_HEALTH_POLL_MS;
	int rv1;
	int rv2;

	if (atomic_get(&data->health_pause_cnt) > 0) {
		return;
	}

	rv1 = tps_rd_mode(dev, &mode);
	if (rv1 != 0) {
		if (rv1 != data->last_health_err) {
			LOG_WRN("PDC health: Mode read failed (%d)", rv1);
			data->last_health_err = rv1;
			data->last_health_mode = 0;
		}
		next_delay_ms = TPS_HEALTH_RETRY_MS;
		goto reschedule;
	}

	data->last_health_err = 0;
	uint32_t mode_val = sys_get_le32(mode.data);

	if (mode_val == REG_MODE_F211) {
		data->last_health_mode = mode_val;
		goto reschedule;
	}

	if (!tps_mode_is_operational(&mode)) {
		if (mode_val != data->last_health_mode) {
			LOG_WRN("PDC health: Mode not ready (%c%c%c%c)",
				mode.data[0], mode.data[1], mode.data[2],
				mode.data[3]);
			data->last_health_mode = mode_val;
		}
		next_delay_ms = TPS_HEALTH_RETRY_MS;
		goto reschedule;
	}

	if (data->last_health_mode != 0 &&
	    data->last_health_mode != REG_MODE_F211) {
		LOG_INF("PDC health: Mode operational (%c%c%c%c)", mode.data[0],
			mode.data[1], mode.data[2], mode.data[3]);
	}
	data->last_health_mode = 0;

	k_mutex_lock(&data->lock, K_FOREVER);
	rv1 = tps_read_reg_port(cfg, TPS_PORT_DUT, REG_INTERRUPT_MASK_FOR_I2C1,
				mask1.raw_value, sizeof(union reg_interrupt));
	rv2 = tps_read_reg_port(cfg, TPS_PORT_CHARGER,
				REG_INTERRUPT_MASK_FOR_I2C1, mask2.raw_value,
				sizeof(union reg_interrupt));
	k_mutex_unlock(&data->lock);

	if (rv1 != 0 || rv2 != 0) {
		LOG_WRN("PDC health: Mask read failed (p1=%d, p2=%d)", rv1,
			rv2);
		next_delay_ms = TPS_HEALTH_RETRY_MS;
		goto reschedule;
	}

	bool reinit_req = atomic_get(&data->reinit_pending) != 0;

	if (reinit_req || !tps_irq_mask_ok(TPS_PORT_DUT, &mask1) ||
	    !tps_irq_mask_ok(TPS_PORT_CHARGER, &mask2)) {
		LOG_WRN("PDC reset/mask wipe detected (pending=%d, "
			"p1=%02x%02x, p2=%02x%02x); restoring state",
			reinit_req, mask1.raw_value[0], mask1.raw_value[1],
			mask2.raw_value[0], mask2.raw_value[1]);
		atomic_set(&data->reinit_pending, 0);
		if (tps_reinit_after_reset(dev) != 0) {
			next_delay_ms = TPS_HEALTH_RETRY_MS;
		}
	}

	if (atomic_get(&data->health_pause_cnt) > 0) {
		return;
	}

	(void)tps_exit_dead_battery_if_ready(dev);

	if (gpio_pin_get_dt(&cfg->irq_gpio) > 0 &&
	    !k_work_delayable_is_pending(&data->irq_work)) {
		LOG_WRN("PDC health: IRQ line asserted while idle; kicking handler");
		k_work_schedule(&data->irq_work, K_NO_WAIT);
	}

reschedule:
	if (atomic_get(&data->health_pause_cnt) == 0) {
		k_work_reschedule(&data->health_work, K_MSEC(next_delay_ms));
	}
}

static int tps_init_interrupt(const struct device *dev)
{
	const struct tps6699x_config *cfg = dev->config;
	struct tps6699x_data *data = dev->data;
	int ret;

	/* Initialize IRQ and health works */
	k_work_init_delayable(&data->irq_work, tps_irq_work_handler);
	k_work_init_delayable(&data->health_work, tps_health_work_handler);

	/* Initialize re-enable work */
	k_work_init_delayable(&data->re_enable_work,
			      tps_re_enable_work_handler);

	/* Configure IRQ GPIO */
	if (!gpio_is_ready_dt(&cfg->irq_gpio)) {
		LOG_ERR("IRQ GPIO not ready");
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&cfg->irq_gpio, GPIO_INPUT);
	if (ret < 0) {
		LOG_ERR("Failed to configure IRQ GPIO: %d", ret);
		return ret;
	}

	gpio_init_callback(&data->irq_cb, tps_irq_handler,
			   BIT(cfg->irq_gpio.pin));
	ret = gpio_add_callback(cfg->irq_gpio.port, &data->irq_cb);
	if (ret < 0) {
		LOG_ERR("Failed to add IRQ callback: %d", ret);
		return ret;
	}

	ret = gpio_pin_interrupt_configure_dt(&cfg->irq_gpio,
					      GPIO_INT_EDGE_TO_ACTIVE);
	if (ret < 0) {
		LOG_ERR("Failed to configure IRQ interrupt: %d", ret);
		return ret;
	}

	(void)tps_configure_irq_masks(dev);

	return 0;
}
#endif

static int tps6699x_init(const struct device *dev)
{
	const struct tps6699x_config *cfg = dev->config;
	struct tps6699x_data *data = dev->data;

	data->dev = dev;
	/*
	 * -1 to set auto mode. It means enabled by default
	 * and disabled only if incompatible device connected.
	 * After incompatible device is disconnected mode is back to default.
	 */
	data->forced_debug_accessory_mode = DEBUG_ACCESSORY_AUTO;
	data->dut_connected = false;
	data->charger_connected = false;
	data->dut_desired_role = TPS_PD_DATA_ROLE_UFP;
	data->pendrive_dut_active = false;
	atomic_set(&data->dbfg_fail_count, 0);
#ifdef CONFIG_TPS6699X_INTERRUPTS
	/* Start paused until main() finishes adcs_init() and calls
	 * tps_health_start(). */
	atomic_set(&data->health_pause_cnt, 1);
	atomic_set(&data->health_started, 0);
	atomic_set(&data->reinit_pending, 0);
	data->last_health_mode = 0;
	data->last_health_err = 0;
	data->irq_err_count = 0;
	data->irq_burst_count = 0;
#endif

	if (!i2c_is_ready_dt(&cfg->i2c)) {
		LOG_ERR("I2C bus not ready");
		return -ENODEV;
	}

	k_mutex_init(&data->lock);

#ifdef CONFIG_TPS6699X_INTERRUPTS
	union reg_status status_dut;
	union reg_status status_chg;
	int ret = 0;

	/*
	 * Probe PDC over I2C before enabling GPIO IRQs. Try immediately and
	 * only wait if it does not answer yet: the TPS6699x may still be
	 * booting from SPI flash on a cold boot (MSPM0 reaches POST_KERNEL in
	 * ~1-2 ms), see CONFIG_TPS6699X_PROBE_RETRIES.
	 */
	for (int attempt = 0; attempt < TPS_PROBE_RETRIES; attempt++) {
		ret = tps_rd_status_port(dev, TPS_PORT_DUT, &status_dut);
		if (ret == 0) {
			break;
		}
		if (attempt + 1 < TPS_PROBE_RETRIES) {
			k_msleep(TPS_PROBE_RETRY_DELAY_MS);
		}
	}
	if (ret) {
		LOG_WRN("Failed to read PDC status after %d probes (%d); "
			"PDC not present",
			TPS_PROBE_RETRIES, ret);
		return ret;
	}

	ret = tps_init_interrupt(dev);
	if (ret < 0) {
		return ret;
	}

	/* Check for pre-existing contract / plug on DUT port */
	if (status_dut.plug_present) {
		LOG_INF("Detected previous DUT contract / plug");
		data->dut_connected = true;
		data->dut_desired_role = status_dut.data_role ?
						 TPS_PD_DATA_ROLE_DFP :
						 TPS_PD_DATA_ROLE_UFP;
	}

	/* Check for pre-existing contract / plug on Charger port */
	ret = tps_rd_status_port(dev, TPS_PORT_CHARGER, &status_chg);
	if (ret == 0 && status_chg.plug_present) {
		LOG_INF("Detected previous Charger contract / plug");
		data->charger_connected = true;
	}

	tps_update_leds(data);

	/* If any port is connected or IRQ line is active, schedule workqueue
	 * handling */
	if (data->dut_connected || data->charger_connected ||
	    gpio_pin_get_dt(&cfg->irq_gpio) > 0) {
		LOG_INF("Scheduling initial PDC work handler");
		k_work_reschedule(&data->irq_work, K_NO_WAIT);
	}

	/*
	 * Periodic PDC health monitoring stays paused (health_pause_cnt == 1)
	 * until main() calls tps_health_start() after adcs_init(), so
	 * tps_vin_3v3_present() never reads Host VBUS before ADC channels are
	 * set up (even if an early patch_loaded IRQ fires during boot).
	 */
#endif

#ifdef CONFIG_PDC_DEBUG
	tps_uart_init();
#endif

	LOG_INF("TPS6699X initialized");
	return 0;
}

#ifdef CONFIG_TPS6699X_INTERRUPTS
BUILD_ASSERT(CONFIG_GPIO_INIT_PRIORITY < CONFIG_APPLICATION_INIT_PRIORITY,
	     "GPIO subsystem has to be initialized before this driver");
#endif

DEVICE_DT_INST_DEFINE(0, tps6699x_init, NULL, &tps6699x_data, &tps6699x_config,
		      POST_KERNEL, CONFIG_APPLICATION_INIT_PRIORITY, NULL);
