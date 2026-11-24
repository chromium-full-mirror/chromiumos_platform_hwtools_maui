/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
#ifndef FIRMWARE_SRC_SBU_MUX_H_
#define FIRMWARE_SRC_SBU_MUX_H_

/**
 * Holds PDC SBU mux polling across a TPS6699x cold reset (GAID) until
 * sbu_mux_pdc_resume() is called or the hold timeout expires.
 */
void sbu_mux_pdc_hold(void);

/**
 * Releases the PDC SBU mux hold and resumes polling.
 */
void sbu_mux_pdc_resume(void);

#endif /* FIRMWARE_SRC_SBU_MUX_H_ */
