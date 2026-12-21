/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * video_rate_ctrl.c again, with the gentle ladder and the names in
 * vrate_gentle_names.h. The plain copy in the CMake sources has the default ladder.
 */

#define CONFIG_VIDEO_RATE_CTRL_GENTLE 1
#include "vrate_gentle_names.h"
#include "video_rate_ctrl.c"
