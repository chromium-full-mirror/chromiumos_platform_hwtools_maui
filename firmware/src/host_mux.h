/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#ifndef HOST_MUX_H_
#define HOST_MUX_H_

/**
 * @brief Start the host USB mux / hub controller.
 *
 * Must be called after adcs_init(): the controller polls the Host CC and
 * VBUS ADC channels from the first period on.
 *
 * @return 0 on success, -EALREADY if already started.
 */
int host_mux_init(void);

#endif /* HOST_MUX_H_ */
