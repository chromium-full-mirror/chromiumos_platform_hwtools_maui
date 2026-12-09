/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#ifndef ZEPHYR_DRIVERS_USBC_TPS6699X_H_
#define ZEPHYR_DRIVERS_USBC_TPS6699X_H_

#include "tps6699x_reg.h"

#include <stdbool.h>

#include <zephyr/device.h>

/**
 * @brief Read Mode
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param buf pointer where data is stored
 *
 * @return 0 on success, else -EIO
 */
int tps_rd_mode(const struct device *dev, union reg_mode *buf);

/**
 * @brief Read or Write Command for I2C1
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param buf pointer where data is stored
 * @param int flag set to I2C_MSG_READ for read and I2C_MSG_WRITE for write
 *
 * @return 0 on success, else -EIO
 */
int tps_rw_command_for_i2c1(const struct device *dev, union reg_command *buf,
			    int flag);

/**
 * @brief Read or Write Data for command 1
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param buf pointer where data is stored
 * @param len number of bytes to read or write
 * @param int flag set to I2C_MSG_READ for read and I2C_MSG_WRITE for write
 *
 * @return 0 on success, else -EIO
 */
int tps_rw_data_for_cmd1(const struct device *dev, union reg_data *buf,
			 size_t len, int flag);

/**
 * @brief Perform bulk transfers to the PDC
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param broadcast_address I2C address to stream data to
 * @param buf Data payload to transmit
 * @param buf_len Number of bytes from `buf` to transmit
 *
 * @return 0 on success, or negative error code
 */
int tps_stream_data(const struct device *dev, const uint8_t broadcast_address,
		    const uint8_t *buf, size_t buf_len);

/**
 * @brief Read Version
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param buf pointer where data is stored
 *
 * @return 0 on success, else -EIO
 */
int tps_rd_version(const struct device *dev, union reg_version *buf);

/**
 * @brief Read Customer Use
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param buf pointer where data is stored
 *
 * @return 0 on success, else -EIO
 */
int tps_rd_customer_use(const struct device *dev, union reg_customer_use *buf);

/**
 * @brief Run a 4CC command synchronously
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param task 4CC task to run
 * @param cmd_data pointer to data to write (optional)
 * @param write_len number of bytes to write
 * @param read_len number of bytes to read (optional)
 * @param user_buf pointer where read data is stored (optional)
 *
 * @return 0 on success, else -EIO or -ETIMEDOUT
 */
int run_task_sync(const struct device *dev, enum command_task task,
		  union reg_data *cmd_data, size_t write_len, size_t read_len,
		  uint8_t *user_buf);

/**
 * @brief Run SBUd command to control SBU MUX EN
 *
 * @param i2c device pointer to i2c device
 * @param conn_status 0 to disable, 1 to enable
 *
 * @return 0 on success, else negative error code
 */
int tps_cmd_sbud(const struct device *dev, uint8_t en);

/**
 * @brief Run SBDF command to control SBU MUX polarity
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param flip 0 to not flip, 1 to flip
 *
 * @return 0 on success, else negative error code
 */
int tps_cmd_sbdf(const struct device *dev, uint8_t flip);

/**
 * @brief PD Data Roles
 */
enum tps_pd_data_role {
	TPS_PD_DATA_ROLE_UFP = 0,
	TPS_PD_DATA_ROLE_DFP = 1,
};

/**
 * @brief Run SWDF or SWUF command to perform a data role swap
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param role Data role to swap to (TPS_PD_DATA_ROLE_UFP or
 * TPS_PD_DATA_ROLE_DFP)
 *
 * @return 0 on success, else negative error code
 */
int tps_cmd_data_role_swap(const struct device *dev,
			   enum tps_pd_data_role role);

/**
 * @brief Run DISC command to simulate port disconnect
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param delay Delay in seconds before automatic reconnect. 0 for no automatic
 * reconnect.
 *
 * @return 0 on success, else negative error code
 */
int tps_cmd_disc(const struct device *dev, uint8_t delay);

/**
 * @brief Run GAID command to perform cold reset
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param switch_banks If true, switch to the other firmware bank
 *
 * @return 0 on success, else negative error code
 */
int tps_cmd_gaid(const struct device *dev, bool switch_banks);

/**
 * @brief Structure to hold decoded identity information
 */
struct tps_pd_identity {
	bool usb_host;
	bool usb_device;
	uint16_t vid;
	uint16_t pid;
};

/**
 * @brief Issue Discovery Identity command and get raw response
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param rx_id Pointer to store the raw identity register content
 *
 * @return 0 on success, else negative error code
 */
int tps_discover_identity(const struct device *dev,
			  union reg_rx_identity_sop *rx_id);

/**
 * @brief TPS6699x PD Ports
 */
enum tps_port {
	TPS_PORT_DUT = 0,
	TPS_PORT_CHARGER = 1,
	TPS_PORT_COUNT = 2,
};

/**
 * @brief Read Status for a specific port
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param port Port to query (TPS_PORT_DUT or TPS_PORT_CHARGER)
 * @param buf pointer where data is stored
 *
 * @return 0 on success, else -EIO
 */
int tps_rd_status_port(const struct device *dev, enum tps_port port,
		       union reg_status *buf);

/**
 * @brief Read Status (Port 1 / DUT)
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param buf pointer where data is stored
 *
 * @return 0 on success, else -EIO
 */
int tps_rd_status(const struct device *dev, union reg_status *buf);

/**
 * @brief Read Active Contract PDO for a specific port
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param port Port to query (TPS_PORT_DUT or TPS_PORT_CHARGER)
 * @param pdo Pointer to store 32-bit active PDO
 *
 * @return 0 on success, else negative error code
 */
int tps_rd_active_pdo(const struct device *dev, enum tps_port port,
		      uint32_t *pdo);

/**
 * @brief Read Active Contract RDO for a specific port
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param port Port to query (TPS_PORT_DUT or TPS_PORT_CHARGER)
 * @param rdo Pointer to store 32-bit active RDO
 *
 * @return 0 on success, else negative error code
 */
int tps_rd_active_rdo(const struct device *dev, enum tps_port port,
		      uint32_t *rdo);

/**
 * @brief Read Port Configuration
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param buf pointer where data is stored
 *
 * @return 0 on success, else -EIO
 */
int tps_rd_port_config(const struct device *dev, union reg_port_config *buf);

/**
 * @brief Write Port Configuration
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param buf pointer where data is stored
 *
 * @return 0 on success, else -EIO
 */
int tps_wr_port_config(const struct device *dev, union reg_port_config *buf);

/**
 * @brief Decode raw identity register into structured data
 *
 * @param rx_id Pointer to the raw identity register content
 * @param id Pointer to the structure to fill with decoded data
 */
void tps_decode_identity(const union reg_rx_identity_sop *rx_id,
			 struct tps_pd_identity *id);

/**
 * @brief Configure DUT PD data role override for USB-C pendrive-to-DUT mode.
 *
 * When @p active is true, checks the live DUT port status and swaps Maui
 * to UFP (making the DUT USB Host) if a DUT is connected as UFP, and keeps
 * Maui in UFP across subsequent PD re-contracts until cleared.
 *
 * When @p active is false, clears the override and restores the DUT's
 * normal desired data role (e.g. swaps Maui back to DFP for an Android
 * Phone so Direct Device Mode / ADB reconnects automatically).
 *
 * @param dev Pointer to the TPS6699x device instance
 * @param active True when routing pendrive to DUT, false otherwise
 *
 * @return 0 on success (or no DUT connected), -ETIMEDOUT if a connected
 *         DUT did not complete the role swap in time, or negative errno.
 */
int tps_dut_set_pendrive_mode(const struct device *dev, bool active);

/**
 * @brief Notify PDC driver that USB Host power (PP5000 / PP3300) is connected.
 *
 * Non-blocking: schedules an immediate check to exit TPS66994 dead-battery
 * mode ('DBfg') so the controller switches from VBUS to VIN_3V3 cleanly.
 */
void tps_on_host_connected(void);

/**
 * @brief Start periodic PDC health monitoring after ADCs are initialized.
 *
 * Releases the initial boot-time health pause so health_work can safely read
 * Host VBUS via adc_ch_read(). Safe no-op if the PDC device is not ready or
 * if already started.
 */
void tps_health_start(void);

/**
 * @brief Pause periodic PDC health monitoring during GAID or FWUP.
 *
 * Refcounted; must be paired with tps_health_resume(). Must not be called
 * while holding the TPS6699x driver mutex.
 */
void tps_health_pause(const struct device *dev);

/**
 * @brief Resume periodic PDC health monitoring after GAID or FWUP.
 */
void tps_health_resume(const struct device *dev);

#endif /* ZEPHYR_DRIVERS_USBC_TPS6699X_H_ */
