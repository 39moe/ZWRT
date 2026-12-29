/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_ctl_api.h — Firmware Relative-Path Validation & Control Plane Constants
 */
#ifndef NNP_CTL_API_H
#define NNP_CTL_API_H

#include <linux/types.h>
#include "nnp_flow_table.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NNP_DEFAULT_DEBUGFS_DIR "/sys/kernel/debug/nnp"
#define NNP_ROAM_KEEP_VID       0xffffU
#define NNP_TM_MIN_RATE_KBPS    64U
#define NNP_TM_MAX_RATE_KBPS    10000000U

int nnp_leg_validate_fw_relpath(const char *relpath, bool is_base_image);

#ifdef __cplusplus
}
#endif

#endif /* NNP_CTL_API_H */
