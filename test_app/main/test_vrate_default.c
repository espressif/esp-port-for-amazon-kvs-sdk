/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Rate controller, default ladder: the start rung and the first step down.
 *
 * The default ladder starts at L3, at reduced bitrate and frame rate, and drops
 * up to three rungs on one report far over budget.
 */

#include "unity.h"
#include "video_rate_ctrl_priv.h"

#define CAM_FPS 25
#define MAX_BPS (4 * 1000 * 1000)

static video_rate_ctrl_stats_t stats_of(void)
{
    video_rate_ctrl_stats_t st = { 0 };
    size_t n = 0;
    TEST_ASSERT_EQUAL(ESP_OK, video_rate_ctrl_get_stats(&st, 1, &n, NULL, NULL));
    TEST_ASSERT_EQUAL(1, n);
    return st;
}

static video_rate_ctrl_handle_t start(void)
{
    video_rate_ctrl_handle_t h = NULL;
    video_rate_ctrl_init(CAM_FPS, MAX_BPS, 640, 480, true, false);
    TEST_ASSERT_EQUAL(ESP_OK, video_rate_ctrl_create("t", &h));
    video_rate_ctrl_enable(h, true);
    return h;
}

TEST_CASE("vrate default: starts at L3, below the full bitrate and frame rate", "[vrate]")
{
    video_rate_ctrl_handle_t h = start();
    video_rate_ctrl_stats_t st = stats_of();
    TEST_ASSERT_EQUAL(3, st.level);
    TEST_ASSERT_LESS_THAN(MAX_BPS, st.target_bitrate_bps);
    TEST_ASSERT_LESS_THAN(CAM_FPS, st.target_fps);
    video_rate_ctrl_destroy(h);
}

TEST_CASE("vrate default: a send far over budget drops three rungs", "[vrate]")
{
    video_rate_ctrl_handle_t h = start();
    video_rate_ctrl_report_send_ms(h, 1000);
    TEST_ASSERT_EQUAL(6, stats_of().level);
    video_rate_ctrl_destroy(h);
}
