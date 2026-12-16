/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Names for the second copy of video_rate_ctrl.c that test_app builds with
 * CONFIG_VIDEO_RATE_CTRL_GENTLE, so one binary tests both ladders.
 */

#pragma once

#define video_rate_ctrl_create                       gentle_video_rate_ctrl_create
#define video_rate_ctrl_destroy                      gentle_video_rate_ctrl_destroy
#define video_rate_ctrl_enable                       gentle_video_rate_ctrl_enable
#define video_rate_ctrl_find                         gentle_video_rate_ctrl_find
#define video_rate_ctrl_get_encoder_stats            gentle_video_rate_ctrl_get_encoder_stats
#define video_rate_ctrl_get_stats                    gentle_video_rate_ctrl_get_stats
#define video_rate_ctrl_init                         gentle_video_rate_ctrl_init
#define video_rate_ctrl_pull_bitrate_bps             gentle_video_rate_ctrl_pull_bitrate_bps
#define video_rate_ctrl_pull_fps_pin                 gentle_video_rate_ctrl_pull_fps_pin
#define video_rate_ctrl_report_committed_bitrate_bps gentle_video_rate_ctrl_report_committed_bitrate_bps
#define video_rate_ctrl_report_overflow              gentle_video_rate_ctrl_report_overflow
#define video_rate_ctrl_report_queue                 gentle_video_rate_ctrl_report_queue
#define video_rate_ctrl_report_send_ms               gentle_video_rate_ctrl_report_send_ms
#define video_rate_ctrl_set_actuation_period_ms      gentle_video_rate_ctrl_set_actuation_period_ms
#define video_rate_ctrl_set_bitrate_actuable         gentle_video_rate_ctrl_set_bitrate_actuable
#define video_rate_ctrl_set_fps_pinned               gentle_video_rate_ctrl_set_fps_pinned
#define video_rate_ctrl_set_min_bitrate_bps          gentle_video_rate_ctrl_set_min_bitrate_bps
#define video_rate_ctrl_set_network_ceiling_bps      gentle_video_rate_ctrl_set_network_ceiling_bps
#define video_rate_ctrl_target_fps                   gentle_video_rate_ctrl_target_fps
