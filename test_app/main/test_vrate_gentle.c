/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Rate controller, gentle ladder: the start rung and the first step down.
 *
 * The gentle ladder (CONFIG_VIDEO_RATE_CTRL_GENTLE) starts at L0 at the full bitrate,
 * keeps the camera frame rate on its first rungs and drops one rung per report.
 */

#include "vrate_gentle_names.h"   /* calls go to the gentle copy, vrate_gentle.c */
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

TEST_CASE("vrate gentle: starts at L0, full bitrate, camera frame rate", "[vrate]")
{
    video_rate_ctrl_handle_t h = start();
    video_rate_ctrl_stats_t st = stats_of();
    TEST_ASSERT_EQUAL(0, st.level);
    TEST_ASSERT_EQUAL(MAX_BPS, st.target_bitrate_bps);
    TEST_ASSERT_EQUAL(CAM_FPS, st.target_fps);
    video_rate_ctrl_destroy(h);
}

TEST_CASE("vrate gentle: a send far over budget drops one rung, frame rate kept", "[vrate]")
{
    video_rate_ctrl_handle_t h = start();
    /* One 1 s send: the average lands at 250 ms, over 3x the 40 ms budget */
    video_rate_ctrl_report_send_ms(h, 1000);
    video_rate_ctrl_stats_t st = stats_of();
    TEST_ASSERT_EQUAL(1, st.level);
    TEST_ASSERT_EQUAL(CAM_FPS, st.target_fps);
    TEST_ASSERT_LESS_THAN(MAX_BPS, st.target_bitrate_bps);

    /* A second one: one more rung, not three */
    video_rate_ctrl_report_send_ms(h, 1000);
    TEST_ASSERT_EQUAL(2, stats_of().level);
    video_rate_ctrl_destroy(h);
}
