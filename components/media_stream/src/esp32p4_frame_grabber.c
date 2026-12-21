/*
 * SPDX-FileCopyrightText: 2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sdkconfig.h"
#include "media_stream_caps.h"

#if MEDIA_STREAM_HAS_ESP_VIDEO_CAPTURE

/* Inside the capability guard: linux/videodev2.h comes from esp_video, which only
 * exists on targets with the V4L2 capture stack */
#include "H264FrameGrabber.h"
#include "linux/videodev2.h"

/* video_capture.h claims its VIDEO_FOURCC_* values equal the V4L2 codes of the same name.
 * It cannot check that itself - it is a public header and must not pull in esp_video - so
 * the check lives here, the one place both are in scope.
 *
 * The I420 one is the load-bearing assert. VIDEO_FOURCC_I420 and V4L2_PIX_FMT_YUV420 being
 * the same value is exactly why the pump below cannot forward the driver's fourcc for a
 * CSI frame: the buffer is O_UYY_E_VYY, not I420, and nothing downstream could tell. If a
 * future esp_video gives the ISP layout a code of its own, this fails and the relabel in
 * video_pump_task() should be revisited rather than the assert relaxed. */
_Static_assert(VIDEO_FOURCC_YUYV == V4L2_PIX_FMT_YUYV,   "VIDEO_FOURCC_YUYV drifted from V4L2");
_Static_assert(VIDEO_FOURCC_H264 == V4L2_PIX_FMT_H264,   "VIDEO_FOURCC_H264 drifted from V4L2");
_Static_assert(VIDEO_FOURCC_I420 == V4L2_PIX_FMT_YUV420, "VIDEO_FOURCC_I420 drifted from V4L2");
_Static_assert(VIDEO_FOURCC_O_UYY_E_VYY != V4L2_PIX_FMT_YUV420,
               "the ISP layout must stay distinguishable from I420");

#if CONFIG_USE_ESP_VIDEO_IF
#define USE_ESP_VIDEO_IF 1
#endif

#if CONFIG_IDF_TARGET_ESP32S3 && !USE_ESP_VIDEO_IF
#error "ESP32-S3 capture needs esp_video (CONFIG_USE_ESP_VIDEO_IF); the legacy camera path is P4-only"
#endif

#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <sys/lock.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"

#include "esp_dma_utils.h"
#include "video_rate_ctrl_priv.h"
#include "esp_video_if_cam_sel.h"   /* MEDIA_STREAM_ENABLE_*_CAM_SENSOR selection */

#if !CONFIG_MEDIA_STREAM_NO_BSP
#include "bsp/esp-bsp.h"
#endif
#if !USE_ESP_VIDEO_IF
/* Old camera API path - only available with local component override */
/* Define camera clock rate constants if not using esp_video_if */
#ifndef OV5647_MIPI_IDI_CLOCK_RATE_720P_50FPS
#define OV5647_MIPI_IDI_CLOCK_RATE_720P_50FPS   (74000000ULL)
#define OV5647_MIPI_CSI_LINE_RATE_720P_50FPS   (OV5647_MIPI_IDI_CLOCK_RATE_720P_50FPS * 4)
#define OV5647_MIPI_IDI_CLOCK_RATE_1080P_22FPS  (98437500ULL)
#define OV5647_MIPI_CSI_LINE_RATE_1080P_22FPS  (OV5647_MIPI_IDI_CLOCK_RATE_1080P_22FPS * 4)
#endif
/* Note: bsp/camera.h is not available in component manager version */
/* This path requires local component override */
#include "bsp/camera.h"
#endif
/* Kept above the #if below, which would otherwise be evaluated before the define
 * exists and leave the debug hook without its driver headers. */
#define H264_ENCODE     1
// #define SDCARD_SAVE     1

#if SDCARD_SAVE
/* Only the SDCARD_SAVE debug hook mounts a card; the sdmmc driver is not a
 * dependency of this component on every target. */
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#endif

#include <stdatomic.h>
#include "video_capture.h"
#include "video_sink_priv.h"
#include "video_raw_bus_priv.h"
#if USE_ESP_VIDEO_IF
#include "esp_video_if.h"
#endif

static const char *TAG = "esp32p4_frame_grabber";

/* Annex-B helpers for camera-supplied H.264 (UVC passthrough).
 *
 * The camera emits SPS/PPS only every few seconds, so a viewer that joins in
 * between has nothing to initialise its decoder with and shows a black frame even
 * though RTP is flowing. Cache the parameter sets and prepend them to every IDR. */
#define H264_PS_MAX 128

static uint8_t s_sps[H264_PS_MAX], s_pps[H264_PS_MAX];
static uint32_t s_sps_len, s_pps_len;

/* Parameter sets describe one specific format/resolution, so they must not outlive it:
 * a stale SPS prepended after a resolution change tells the viewer the wrong geometry. */
/* True while the capture pump sits blocked on its run semaphore holding no capture
 * buffer. esp32p4_frame_grabber_stop() waits for this before returning so that whoever
 * tears the capture buffers down next cannot unmap memory the task is still reading. */
static volatile bool s_task_parked = true;

/* Only one task may dequeue from the camera. Starting and parking the pump and the frames
 * a direct-grab snapshot dequeues each run under this lock, so a session that starts during
 * a grab waits the few frames the grab takes instead of dequeuing alongside it. The grab
 * brings the camera up before it takes the lock, so the session never waits on that. */
static _lock_t s_dequeue_lock;

#if USE_ESP_VIDEO_IF
/* Set by esp32p4_frame_grabber_stop(): did every sink give its frames back? Consulted by
 * deinit before it frees anything a sink callback could still be touching. */
static bool s_drain_clean = true;

/* True while the grabber holds one of esp_video_if's camera holds. init() takes it, and
 * deinit() or a failed init() gives it back. A deinit that leaves the camera up keeps it,
 * so the next init() does not stack a second hold that no deinit would give back. */
static bool s_cam_held;

static esp_err_t cam_hold(void)
{
    if (s_cam_held) {
        return ESP_OK;
    }
    esp_err_t ret = esp_video_if_init();
    s_cam_held = (ret == ESP_OK);
    return ret;
}

static void cam_release(void)
{
    if (s_cam_held) {
        esp_video_if_deinit();
        s_cam_held = false;
    }
}
#endif

/* A UVC camera's YUY2 is repacked for the hardware encoder; the software encoder reads it as
 * it arrives. */
#define UVC_REPACK_FOR_HW_ENC  (MEDIA_STREAM_ENABLE_USB_UVC_CAM_SENSOR && \
                                !CONFIG_MEDIA_STREAM_UVC_PASSTHROUGH_H264 && \
                                !MEDIA_STREAM_HAS_SW_H264_ENC)

#if UVC_REPACK_FOR_HW_ENC
/* YUY2 -> O_UYY_E_VYY, the only raw layout the P4 hardware encoder accepts.
 *
 * Both formats carry one chroma pair per two pixels, so this is a repack rather than a
 * resample: YUY2 stores Y0 U Y1 V, and the encoder wants U,Y0,Y1 on odd lines and
 * V,Y0,Y1 on even lines. Dropping the unused chroma of each line is what turns 4:2:2
 * into the encoder's 4:2:0-equivalent input. */
static void yuy2_to_o_uyy_e_vyy(const uint8_t *src, uint8_t *dst, uint32_t width, uint32_t height)
{
    for (uint32_t y = 0; y < height; y++) {
        const uint8_t *s = src + (size_t) y * width * 2;
        uint8_t *d = dst + (size_t) y * width * 3 / 2;
        const bool odd_line = ((y & 1u) == 0u);   /* line 0 is the first "odd" line */

        for (uint32_t x = 0; x < width; x += 2) {
            const uint8_t y0 = s[0];
            const uint8_t u  = s[1];
            const uint8_t y1 = s[2];
            const uint8_t v  = s[3];
            s += 4;

            *d++ = odd_line ? u : v;
            *d++ = y0;
            *d++ = y1;
        }
    }
}
#endif

#if UVC_REPACK_FOR_HW_ENC
static uint8_t *s_conv_buf;
static size_t s_conv_buf_len;
#endif

/* Camera bring-up can miss a transient window (USB enumeration in particular). */
#define CAMERA_INIT_MAX_ATTEMPTS     3
#define CAMERA_INIT_RETRY_DELAY_MS   500

/* Set while the pipeline waits for a key frame to resync on (see the passthrough sink). */
static volatile bool s_wait_for_idr = true;
static uint32_t s_resync_dropped;

static void h264_forget_parameter_sets(void)
{
    s_sps_len = 0;
    s_pps_len = 0;
}

typedef struct {
    bool has_idr;
    bool has_sps;
    bool has_pps;
} h264_au_info_t;

static void h264_scan_au(const uint8_t *buf, uint32_t len, h264_au_info_t *info)
{
    memset(info, 0, sizeof(*info));

    for (uint32_t i = 0; i + 4 < len; i++) {
        if (buf[i] != 0x00 || buf[i + 1] != 0x00) {
            continue;
        }
        uint32_t sc_len;
        if (buf[i + 2] == 0x01) {
            sc_len = 3;
        } else if (buf[i + 2] == 0x00 && buf[i + 3] == 0x01) {
            sc_len = 4;
        } else {
            continue;
        }
        const uint32_t nal_off = i + sc_len;
        if (nal_off >= len) {
            break;
        }
        const uint8_t nal_type = buf[nal_off] & 0x1f;

        /* Find the next start code so parameter sets can be cached whole. */
        uint32_t next = len;
        for (uint32_t j = nal_off + 1; j + 3 < len; j++) {
            if (buf[j] == 0x00 && buf[j + 1] == 0x00 &&
                    (buf[j + 2] == 0x01 || (buf[j + 2] == 0x00 && buf[j + 3] == 0x01))) {
                next = j;
                break;
            }
        }

        switch (nal_type) {
        case 5:
            info->has_idr = true;
            break;
        case 7: {
            info->has_sps = true;
            const uint32_t nal_len = next - i;
            if (nal_len > H264_PS_MAX) {
                ESP_LOGW(TAG, "SPS of %" PRIu32 " bytes exceeds the %d-byte cache; joining viewers"
                              " will wait for the camera to resend it", nal_len, H264_PS_MAX);
            } else {
                memcpy(s_sps, buf + i, nal_len);
                s_sps_len = nal_len;
                /* profile_idc / level_idc sit right after the NAL header. */
                if (nal_off + 3 < len) {
                    static uint8_t logged_profile, logged_level;
                    if (logged_profile != buf[nal_off + 1] || logged_level != buf[nal_off + 3]) {
                        logged_profile = buf[nal_off + 1];
                        logged_level = buf[nal_off + 3];
                        ESP_LOGW(TAG, "camera H.264 SPS: profile_idc=0x%02x level_idc=0x%02x (profile-level-id %02x%02x%02x)",
                                 logged_profile, logged_level, logged_profile, buf[nal_off + 2], logged_level);
                    }
                }
            }
            break;
        }
        case 8: {
            info->has_pps = true;
            const uint32_t nal_len = next - i;
            if (nal_len > H264_PS_MAX) {
                ESP_LOGW(TAG, "PPS of %" PRIu32 " bytes exceeds the %d-byte cache", nal_len, H264_PS_MAX);
            } else {
                memcpy(s_pps, buf + i, nal_len);
                s_pps_len = nal_len;
            }
            break;
        }
        default:
            break;
        }
        i = nal_off;
    }
}

#if H264_ENCODE
#include "h264_enc.h"
#if MEDIA_STREAM_HAS_SW_H264_ENC
#include "video_frame_convert.h"
#endif
#if MEDIA_STREAM_HAS_HW_H264_ENC
#include "esp_h264_alloc.h"
#include "esp_cache.h"
#endif
#endif

#if SDCARD_SAVE
static FILE* f264 = NULL;
#endif

static volatile int frames_received_cnt = 0;

#ifndef USE_ESP_VIDEO_IF
static esp_h264_out_buf_t h264_out_data;
static uint8_t *jpeg_last_buf;
static uint8_t *jpeg_next_buf;
static uint8_t *camera_next_buf;
static uint8_t *camera_last_buf;

static bool camera_trans_done(void)
{
    jpeg_next_buf = camera_last_buf;

    bsp_camera_set_frame_buffer(camera_next_buf);
    camera_last_buf = camera_next_buf;

    frames_received_cnt++; // Update the frames received count
    return true;
}

static esp_err_t camera_init(void)
{
    size_t camera_fb_size = 0;
    bsp_camera_config_t camera_cfg = {
        .hor_res = WIDTH,
        .ver_res = HEIGHT,
        .fb_size_ptr = &camera_fb_size,
        .num_fbs = 3,
        .input_data_color_type = ISP_COLOR_RAW8,
        .output_data_color_type = ISP_COLOR_YUV420,
#if WIDTH > 1280
        .clock_rate_hz = OV5647_MIPI_IDI_CLOCK_RATE_1080P_22FPS,
        .csi_lane_rate_mbps = OV5647_MIPI_CSI_LINE_RATE_1080P_22FPS / 1000 / 1000,
#else
        .clock_rate_hz = OV5647_MIPI_IDI_CLOCK_RATE_720P_50FPS,
        .csi_lane_rate_mbps = OV5647_MIPI_CSI_LINE_RATE_720P_50FPS / 1000 / 1000,
#endif
        .flags = {
            .use_external_fb = 0,
        },
    };
    const isp_config_t isp_cfg = ISP_CONFIG_DEFAULT(camera_cfg.hor_res, camera_cfg.ver_res,
                                                    ISP_COLOR_RAW8, ISP_COLOR_YUV420);
    if(bsp_camera_new(&camera_cfg, &isp_cfg, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "camera initialization failed");
        ESP_LOGI(TAG, "Free heap: internal %u (largest block %u), SPIRAM %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        return ESP_FAIL;
    }
    ESP_ERROR_CHECK(bsp_camera_register_trans_done_callback(camera_trans_done));
    ESP_ERROR_CHECK(bsp_camera_get_frame_buffer(3, (void **) &camera_last_buf,
                                                (void **) &camera_next_buf, (void **) &jpeg_last_buf));
    jpeg_next_buf = jpeg_last_buf;

    return ESP_OK;
}

#if H264_ENCODE

// Data read callback to read raw data



static void data_read_callback(void *ctx, esp_h264_buf_t *in_data)
{
    if (jpeg_next_buf != jpeg_last_buf) {
        /* New frame not available */
        camera_next_buf = jpeg_last_buf;
        jpeg_last_buf = jpeg_next_buf;
        in_data->buffer = NULL;
    } else {
        in_data->buffer = jpeg_next_buf;
    }
}

// Data write callback to output encoded frames
static void data_write_callback(void *ctx, esp_h264_out_buf_t *out_data)
{
    h264_out_data.buffer = out_data->buffer;
    h264_out_data.len = out_data->len;
    h264_out_data.type = out_data->type;

    frames_received_cnt++;

#if SDCARD_SAVE
    if (f264) {
        esp_cache_msync(out_data->buffer, (out_data->len + 63) & ~63U, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        int wr_len = fwrite(out_data->buffer, 1, out_data->len, f264);
        if (wr_len != out_data->len) {
            ESP_LOGW(TAG, "expected wr: %" PRIu32 " actual: %d", out_data->len, wr_len);
        }
    }
#endif
}
#endif
#endif

/* Encoder settings. The hardware encoder menu exists only on targets with the
 * hardware encoder; the others keep the fixed values. */
#if MEDIA_STREAM_HAS_HW_H264_ENC
#define ENC_LINK_KBPS CONFIG_MEDIA_STREAM_HW_H264_LINK_KBPS
#define ENC_QP_MIN    CONFIG_MEDIA_STREAM_HW_H264_QP_MIN
#define ENC_QP_MIN_HI CONFIG_MEDIA_STREAM_HW_H264_QP_MIN_ABOVE_720P
#define ENC_QP_MAX    CONFIG_MEDIA_STREAM_HW_H264_QP_MAX
#define ENC_GOP       CONFIG_MEDIA_STREAM_HW_H264_GOP
#else
#define ENC_LINK_KBPS 1024
#define ENC_QP_MIN    32
#define ENC_QP_MIN_HI 35
#define ENC_QP_MAX    51
#define ENC_GOP       15
#endif

/* SoC bring-up below is register- and CSR-level ESP32-P4: the MIPI-CSI DPHY, ISP
 * and H.264 clock gates, plus P4 CSRs 0x7F1/0x7F2. A target reached over USB-UVC
 * has no such peripherals to enable - esp_video and the USB host stack own
 * everything the camera needs there. */
#if CONFIG_IDF_TARGET_ESP32P4
static void init_chip()
{
    asm volatile("li t0, 0x2000\n"
                 "csrrs t0, mstatus, t0\n"); /* FPU_state = 1 (initial) */
    asm volatile("li t0, 0x1\n"
                 "csrrs t0, 0x7F1, t0\n"); /* HWLP_state = 1 (initial) */
    asm volatile("li t0, 0x1\n"
                 "csrrs t0, 0x7F2, t0\n"); /* AIA_state = 1 (initial) */
}

void init_clock(void)
{
#include "soc/hp_sys_clkrst_reg.h"

    uint32_t rd;

    REG_SET_FIELD(HP_SYS_CLKRST_PERI_CLK_CTRL02_REG, HP_SYS_CLKRST_REG_MIPI_DSI_DPHY_CLK_SRC_SEL, 1);
    REG_SET_FIELD(HP_SYS_CLKRST_PERI_CLK_CTRL03_REG, HP_SYS_CLKRST_REG_MIPI_CSI_DPHY_CLK_SRC_SEL, 1);
    REG_CLR_BIT(HP_SYS_CLKRST_PERI_CLK_CTRL03_REG, HP_SYS_CLKRST_REG_MIPI_DSI_DPHY_CFG_CLK_EN);
    REG_SET_BIT(HP_SYS_CLKRST_PERI_CLK_CTRL03_REG, HP_SYS_CLKRST_REG_MIPI_DSI_DPHY_CFG_CLK_EN);
    REG_CLR_BIT(HP_SYS_CLKRST_PERI_CLK_CTRL03_REG, HP_SYS_CLKRST_REG_MIPI_DSI_DPHY_PLL_REFCLK_EN);
    REG_SET_BIT(HP_SYS_CLKRST_PERI_CLK_CTRL03_REG, HP_SYS_CLKRST_REG_MIPI_DSI_DPHY_PLL_REFCLK_EN);
    REG_CLR_BIT(HP_SYS_CLKRST_PERI_CLK_CTRL03_REG, HP_SYS_CLKRST_REG_MIPI_CSI_DPHY_CFG_CLK_EN);
    REG_SET_BIT(HP_SYS_CLKRST_PERI_CLK_CTRL03_REG, HP_SYS_CLKRST_REG_MIPI_CSI_DPHY_CFG_CLK_EN);
    REG_CLR_BIT(HP_SYS_CLKRST_PERI_CLK_CTRL03_REG, HP_SYS_CLKRST_REG_MIPI_DSI_DPHY_PLL_REFCLK_EN);
    REG_SET_BIT(HP_SYS_CLKRST_PERI_CLK_CTRL03_REG, HP_SYS_CLKRST_REG_MIPI_DSI_DPHY_PLL_REFCLK_EN);

    REG_CLR_BIT(HP_SYS_CLKRST_SOC_CLK_CTRL1_REG, HP_SYS_CLKRST_REG_DSI_SYS_CLK_EN);
    REG_SET_BIT(HP_SYS_CLKRST_SOC_CLK_CTRL1_REG, HP_SYS_CLKRST_REG_DSI_SYS_CLK_EN);
    REG_SET_BIT(HP_SYS_CLKRST_HP_RST_EN0_REG, HP_SYS_CLKRST_REG_RST_EN_DSI_BRG);
    REG_CLR_BIT(HP_SYS_CLKRST_HP_RST_EN0_REG, HP_SYS_CLKRST_REG_RST_EN_DSI_BRG);

    REG_CLR_BIT(HP_SYS_CLKRST_SOC_CLK_CTRL1_REG, HP_SYS_CLKRST_REG_CSI_HOST_SYS_CLK_EN);
    REG_SET_BIT(HP_SYS_CLKRST_SOC_CLK_CTRL1_REG, HP_SYS_CLKRST_REG_CSI_HOST_SYS_CLK_EN);
    REG_CLR_BIT(HP_SYS_CLKRST_SOC_CLK_CTRL1_REG, HP_SYS_CLKRST_REG_CSI_BRG_SYS_CLK_EN);
    REG_SET_BIT(HP_SYS_CLKRST_SOC_CLK_CTRL1_REG, HP_SYS_CLKRST_REG_CSI_BRG_SYS_CLK_EN);
    REG_SET_BIT(HP_SYS_CLKRST_HP_RST_EN0_REG, HP_SYS_CLKRST_REG_RST_EN_CSI_HOST);
    REG_CLR_BIT(HP_SYS_CLKRST_HP_RST_EN0_REG, HP_SYS_CLKRST_REG_RST_EN_CSI_HOST);
    REG_SET_BIT(HP_SYS_CLKRST_HP_RST_EN0_REG, HP_SYS_CLKRST_REG_RST_EN_CSI_BRG);
    REG_CLR_BIT(HP_SYS_CLKRST_HP_RST_EN0_REG, HP_SYS_CLKRST_REG_RST_EN_CSI_BRG);

    // REG_SET_FIELD(HP_SYS_CLKRST_PERI_CLK_CTRL03_REG, HP_SYS_CLKRST_REG_MIPI_DSI_DPICLK_DIV_NUM, (480000000 / MIPI_DPI_CLOCK_RATE) - 1);
    REG_SET_FIELD(HP_SYS_CLKRST_PERI_CLK_CTRL03_REG, HP_SYS_CLKRST_REG_MIPI_DSI_DPICLK_SRC_SEL, 1);
    REG_SET_BIT(HP_SYS_CLKRST_PERI_CLK_CTRL03_REG, HP_SYS_CLKRST_REG_MIPI_DSI_DPICLK_EN);

    REG_CLR_BIT(HP_SYS_CLKRST_SOC_CLK_CTRL1_REG, HP_SYS_CLKRST_REG_GDMA_SYS_CLK_EN);
    REG_SET_BIT(HP_SYS_CLKRST_SOC_CLK_CTRL1_REG, HP_SYS_CLKRST_REG_GDMA_SYS_CLK_EN);
    REG_SET_BIT(HP_SYS_CLKRST_HP_RST_EN0_REG, HP_SYS_CLKRST_REG_RST_EN_GDMA);
    REG_CLR_BIT(HP_SYS_CLKRST_HP_RST_EN0_REG, HP_SYS_CLKRST_REG_RST_EN_GDMA);

    REG_SET_FIELD(HP_SYS_CLKRST_PERI_CLK_CTRL26_REG, HP_SYS_CLKRST_REG_ISP_CLK_DIV_NUM, 1 - 1);
    REG_SET_FIELD(HP_SYS_CLKRST_PERI_CLK_CTRL25_REG, HP_SYS_CLKRST_REG_ISP_CLK_SRC_SEL, 1);
    REG_CLR_BIT(HP_SYS_CLKRST_PERI_CLK_CTRL25_REG, HP_SYS_CLKRST_REG_ISP_CLK_EN);
    REG_SET_BIT(HP_SYS_CLKRST_PERI_CLK_CTRL25_REG, HP_SYS_CLKRST_REG_ISP_CLK_EN);
    REG_SET_BIT(HP_SYS_CLKRST_HP_RST_EN0_REG, HP_SYS_CLKRST_REG_RST_EN_ISP);
    REG_CLR_BIT(HP_SYS_CLKRST_HP_RST_EN0_REG, HP_SYS_CLKRST_REG_RST_EN_ISP);

    rd = REG_READ(HP_SYS_CLKRST_REF_CLK_CTRL1_REG);
    REG_WRITE(HP_SYS_CLKRST_REF_CLK_CTRL1_REG, rd | HP_SYS_CLKRST_REG_REF_240M_CLK_EN);

    rd = REG_READ(HP_SYS_CLKRST_REF_CLK_CTRL2_REG);
    REG_WRITE(HP_SYS_CLKRST_REF_CLK_CTRL2_REG, rd | HP_SYS_CLKRST_REG_REF_160M_CLK_EN);

    rd = REG_READ(HP_SYS_CLKRST_HP_RST_EN2_REG);
    REG_WRITE(HP_SYS_CLKRST_HP_RST_EN2_REG, rd & (~HP_SYS_CLKRST_REG_RST_EN_H264));

    rd = REG_READ(HP_SYS_CLKRST_SOC_CLK_CTRL1_REG);
    rd = rd | HP_SYS_CLKRST_REG_H264_SYS_CLK_EN | HP_SYS_CLKRST_REG_GPSPI3_SYS_CLK_EN | HP_SYS_CLKRST_REG_AXI_PDMA_SYS_CLK_EN | HP_SYS_CLKRST_REG_GDMA_SYS_CLK_EN;
    rd = rd | HP_SYS_CLKRST_REG_CSI_HOST_SYS_CLK_EN | HP_SYS_CLKRST_REG_CSI_BRG_SYS_CLK_EN;
    REG_WRITE(HP_SYS_CLKRST_SOC_CLK_CTRL1_REG, rd);
    // H264_DMA
    rd = REG_READ(HP_SYS_CLKRST_PERI_CLK_CTRL26_REG);
    rd |= HP_SYS_CLKRST_REG_H264_CLK_EN;
    rd |= HP_SYS_CLKRST_REG_H264_CLK_SRC_SEL;
    REG_WRITE(HP_SYS_CLKRST_PERI_CLK_CTRL26_REG, rd);
}
#else /* !CONFIG_IDF_TARGET_ESP32P4 */
static inline void init_chip(void) {}
static inline void init_clock(void) {}
#endif

/* init_clock() pulses the CSI host and bridge, ISP and GDMA through reset, so it may only
 * run before the camera first streams. Both the grabber's first init and a cold snapshot
 * need it, and a session can start while a snapshot holds the camera, so the first caller
 * runs it and every later one finds it done. */
static void init_clock_once(void)
{
    static _lock_t s_clock_lock;
    static bool s_clock_ready;

    _lock_acquire(&s_clock_lock);
    if (!s_clock_ready) {
        init_clock();
        s_clock_ready = true;
    }
    _lock_release(&s_clock_lock);
}

void esp32p4_frame_grabber_cleanup(void)
{
#if SDCARD_SAVE
    if (f264) {
        fflush(f264);
        fclose(f264);
    }
#endif
}

/* The pump only dequeues, stamps and publishes; the encode moved to the sink task, which
 * takes CONFIG_VIDEO_ENCODER_TASK_STACK_SIZE. What is left is the snapshot copy and any
 * VIDEO_RAW_MODE_INLINE sink, which run on this stack and are not ours to size - hence
 * configurable rather than trimmed to what the loop itself needs. */
#define PUMP_TASK_STACK_SIZE    CONFIG_VIDEO_CAPTURE_PUMP_TASK_STACK

/* Pump and encoder sink run at the same priority. Equal beats putting the pump above the
 * encoder: FreeRTOS does not preempt between equal-priority tasks, so the pump waits at
 * most a tick behind an in-progress encode - negligible against a 33 ms frame period - and
 * neither task can starve the other on a busy system. */
#define ENC_TASK_PRIO           CONFIG_VIDEO_ENCODER_TASK_PRIORITY

typedef struct {
    TaskHandle_t pump_task_handle;
    StaticTask_t *task_buffer;
    void *task_stack;
    bool encoder_initialized;
    bool running;
    SemaphoreHandle_t run_semaphore;
} esp32p4_encoder_data_t;

static esp32p4_encoder_data_t s_p4_enc_data = {0};

/* -------------------------------------------------------------------------- */
/*  Snapshot interceptor state                                                */
/* -------------------------------------------------------------------------- */

typedef struct {
    volatile bool requested;            /* Set by snapshot API, cleared by the pump */
    SemaphoreHandle_t done;             /* Signaled when raw frame is copied */
    uint8_t *buffer;                    /* Destination buffer (caller-allocated) */
    size_t buffer_size;                 /* Allocated buffer size */
    size_t frame_len;                   /* Length of the offered frame, copied or not */
    bool copied;                        /* The frame fit the buffer and was copied */
    uint16_t width;                     /* Frame width */
    uint16_t height;                    /* Frame height */
} snapshot_intercept_t;

static snapshot_intercept_t s_snapshot = {0};

/* Backoff when the camera hands back no frame. Named for the queue it used to
 * pace; it is now purely a camera-starvation retry interval. */
#define CAMERA_RETRY_WAIT_MS   CONFIG_VIDEO_QUEUE_RECEIVE_WAIT_MS

extern void *get_buffer();
#if MEDIA_STREAM_HAS_HW_H264_ENC
extern esp_err_t esp_h264_hw_enc_set_reset_request();
#endif

/*  The grab loop does not encode inline. It hands the raw frame to the       
 *  registered raw sink (the H.264 encoder, below), which encodes and fans the
 *  result out to every enabled encoded sink with a BORROWED frame.           
 */

static inline video_frame_type_t h264_to_video_frame_type(esp_h264_frame_type_t t)
{
    switch (t) {
        case ESP_H264_FRAME_TYPE_IDR:
        case ESP_H264_FRAME_TYPE_I:
            return VIDEO_FRAME_TYPE_I;
        case ESP_H264_FRAME_TYPE_P:
            return VIDEO_FRAME_TYPE_P;
        default:
            return VIDEO_FRAME_TYPE_OTHER;
    }
}

#if USE_ESP_VIDEO_IF
/*  Triple-buffered encoder output                                            
 *
*  Keep a small pool of pre-allocated buffers and rotate through it.
 *
 *  Under the esp_video_if guard with the sinks that use it: the legacy camera path
 *  publishes the encoder's own output buffer and never touches this pool.
 */

#ifndef CONFIG_VIDEO_ENC_POOL_SLOTS
#define CONFIG_VIDEO_ENC_POOL_SLOTS 3
#endif

typedef struct {
    uint8_t *buf;
    size_t   cap;
} enc_slot_t;

static enc_slot_t s_enc_pool[CONFIG_VIDEO_ENC_POOL_SLOTS];
static uint8_t    s_enc_pool_idx;
static uint32_t   s_enc_pool_grows;

/* Returns the next slot, grown if this frame does not fit. NULL only on OOM. */
static uint8_t *enc_pool_take(size_t len)
{
    enc_slot_t *slot = &s_enc_pool[s_enc_pool_idx];
    s_enc_pool_idx = (uint8_t)((s_enc_pool_idx + 1) % CONFIG_VIDEO_ENC_POOL_SLOTS);

    if (slot->cap < len) {
        /* Growing frees the slot's old buffer. That is safe only because the ENCODED
         * dispatch is synchronous - publish_encoded_frame() returns after every sink has
         * finished with the buffer - so by the time this slot comes round again, nobody is
         * still reading its previous contents. (The RAW fan-out below is asynchronous now;
         * this pool is not part of it.) An asynchronous encoded dispatcher would have to
         * retire the old buffer instead of freeing it here.
         *
         * Single-writer, too: exactly one of the two encoder sinks is ever registered, so
         * only one task calls this. */

        /* Over-allocate by 25% and round to a cache line, so a frame size that
         * creeps upwards does not trigger a realloc on every single frame. */
        size_t want = (len + (len / 4) + 63) & ~((size_t)63);
        uint8_t *nb = heap_caps_aligned_alloc(64, want, MALLOC_CAP_SPIRAM);
        if (!nb) {
            ESP_LOGE(TAG, "enc pool: cannot grow slot to %u bytes", (unsigned) want);
            return NULL;
        }
        if (slot->buf) {
            heap_caps_free(slot->buf);
        }
        slot->buf = nb;
        slot->cap = want;
        s_enc_pool_grows++;
        /* Expected a handful of times at startup. A continuing stream of these
         * means the frame size is not settling - worth looking at. */
        ESP_LOGI(TAG, "enc pool: slot grown to %u bytes (grow #%" PRIu32 ")",
                 (unsigned) want, s_enc_pool_grows);
    }
    return slot->buf;
}

static void enc_pool_free(void)
{
    for (int i = 0; i < CONFIG_VIDEO_ENC_POOL_SLOTS; i++) {
        if (s_enc_pool[i].buf) {
            heap_caps_free(s_enc_pool[i].buf);
            s_enc_pool[i].buf = NULL;
            s_enc_pool[i].cap = 0;
        }
    }
    s_enc_pool_idx = 0;
}

#endif /* USE_ESP_VIDEO_IF - encoder output pool */

/* Last closed window of the two rate meters below, kept so a UI can show what the
 * pipeline is ACHIEVING rather than what the ladder is asking for. Plain atomics, no lock:
 * these are written by the pump and the encoder task and read by whoever is drawing, and a
 * torn pair of one-second averages is not worth serialising those tasks against. */
static _Atomic uint32_t s_live_cap_fps;
static _Atomic uint32_t s_live_enc_fps;
static _Atomic uint32_t s_live_enc_kbps;
static _Atomic uint32_t s_live_enc_max_len;
/* When the encoder's window last closed (ms). Nothing closes it while nothing is encoded,
 * so the reader judges staleness rather than the encoder zeroing values on its way out. */
static _Atomic uint32_t s_live_enc_at_ms;
#define LIVE_STATS_STALE_MS  2000

esp_err_t video_capture_get_live_stats(video_capture_live_stats_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    out->cap_fps = atomic_load(&s_live_cap_fps);
    const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    if (now_ms - atomic_load(&s_live_enc_at_ms) > LIVE_STATS_STALE_MS) {
        /* The encoder is idle (no encoded sink) or stalled: it is producing nothing. */
        out->enc_fps             = 0;
        out->enc_kbps            = 0;
        out->enc_max_frame_bytes = 0;
    } else {
        out->enc_fps             = atomic_load(&s_live_enc_fps);
        out->enc_kbps            = atomic_load(&s_live_enc_kbps);
        out->enc_max_frame_bytes = atomic_load(&s_live_enc_max_len);
    }
    return ESP_OK;
}

/**
 * Publish one encoded frame to every enabled sink and update the fps window.
 * `buffer` is BORROWED for the duration of the dispatch and freed by the caller.
 */
static void publish_encoded_frame(uint8_t *buffer, uint32_t len, esp_h264_frame_type_t type)
{
    video_frame_t frame = {
        .buffer    = buffer,
        .len       = len,
        .timestamp = esp_timer_get_time(),
        .type      = h264_to_video_frame_type(type),
    };

    video_sink_dispatch(&frame);

    static uint64_t enc_fps_window_start_us;
    static uint32_t enc_fps_window_out;
    /* Counted here rather than in video_sink_dispatch(), so the numbers are what the
     * encoder produced, whatever the sinks then did with it. */
    static uint64_t enc_window_bytes;
    static uint32_t enc_window_max_len;
    static uint64_t enc_last_us;
    uint64_t enc_now_us = esp_timer_get_time();
    /* A gap the readers already treat as idle - the encoder sink was off while nothing took
     * the stream - starts a fresh window; otherwise the first reading after it averages over
     * the gap. */
    if (enc_last_us != 0 && enc_now_us - enc_last_us >= LIVE_STATS_STALE_MS * 1000ULL) {
        enc_fps_window_start_us = 0;
        enc_fps_window_out = 0;
        enc_window_bytes = 0;
        enc_window_max_len = 0;
    }
    enc_last_us = enc_now_us;
    enc_fps_window_out++;
    enc_window_bytes += len;
    if (len > enc_window_max_len) {
        enc_window_max_len = len;
    }
    if (enc_fps_window_start_us == 0) {
        enc_fps_window_start_us = enc_now_us;
    } else if (enc_now_us - enc_fps_window_start_us >= 1000000ULL) {
        uint64_t enc_window_us = enc_now_us - enc_fps_window_start_us;
        uint32_t enc_fps = (uint32_t)((uint64_t)enc_fps_window_out * 1000000ULL / enc_window_us);
        uint32_t sink_us = video_sink_take_window_us();
        /* kbps is what the encoder PRODUCED, not what the radio carried: each
         * transport adds its own framing, and with two sinks live the same video
         * leaves the device twice. max= is the largest frame in the window, i.e.
         * the keyframe size - the number that should size
         * CONFIG_MEDIA_STREAM_H264_COMPRESSED_FRAME_MAX_KB rather than a guess. */
        uint32_t kbps = (enc_window_us >= 1000)
                        ? (uint32_t)((enc_window_bytes * 8ULL) / (enc_window_us / 1000)) : 0;
        ESP_LOGI(TAG, "enc_fps: out=%" PRIu32 " kbps=%" PRIu32 " max=%" PRIu32 "K "
                      "(sink_ms=%" PRIu32 "/%" PRIu32 ")",
                 enc_fps, kbps, enc_window_max_len / 1024,
                 sink_us / 1000, (uint32_t)(enc_window_us / 1000));
        atomic_store(&s_live_enc_fps, enc_fps);
        atomic_store(&s_live_enc_kbps, kbps);
        atomic_store(&s_live_enc_max_len, enc_window_max_len);
        atomic_store(&s_live_enc_at_ms, (uint32_t)(enc_now_us / 1000));
        enc_fps_window_start_us = enc_now_us;
        enc_fps_window_out = 0;
        enc_window_bytes = 0;
        enc_window_max_len = 0;
    }
}

#if USE_ESP_VIDEO_IF
/**
 * Encode one raw frame and publish the result to the encoded sinks.
 *
 * Runs on the bus's own sink task. The camera buffer is checked out for the duration, but
 * the pump has already gone back for the next frame - so the encode, and the RTP dispatch
 * underneath it, are off the capture path entirely. That is the whole point of the split:
 * a 15 ms encode used to be 15 ms the camera was not being drained.
 */
/* Pictures skipped before encoding because no sink had room. */
static uint32_t s_unencoded_skips;

static void h264_raw_sink_on_frame(const video_raw_frame_t *raw, void *user)
{
    (void)user;

    /* Drop before encoding, not after. When every sink is full, skip this picture: the
     * next encoded frame still references the last one sent, so no key frame is needed.
     * An encoded frame dropped in a sink breaks that chain and costs a key frame. */
    if (!video_sink_any_can_accept()) {
        s_unencoded_skips++;
        if (s_unencoded_skips == 1 || (s_unencoded_skips & 0x3F) == 0) {
            ESP_LOGW(TAG, "Sinks full, picture skipped before encoding (total %" PRIu32 ")",
                     s_unencoded_skips);
        }
        return;
    }

    /* Congestion control stage 2: apply any pending encoder bitrate change the rate
     * controller asked for. It belongs on this task now - it is a write to the encoder's
     * own hardware, and nothing about it needs to happen before the next DQBUF. */
    const uint32_t new_bitrate = video_rate_ctrl_pull_bitrate_bps();
    if (new_bitrate) {
        h264_enc_set_bitrate(new_bitrate);
    }

    const uint8_t *src     = raw->buffer;
    size_t         src_len = raw->len;

    /* The hardware encoder takes O_UYY_E_VYY and nothing else. The ISP already produces
     * it, so the CSI path passes straight through; a UVC camera hands over YUY2, which is
     * repacked here rather than in the pump - the pump publishes what the camera actually
     * produced, and a format only this consumer needs is this consumer's problem. */
#if UVC_REPACK_FOR_HW_ENC
    if (raw->fourcc == VIDEO_FOURCC_YUYV) {
        const size_t need = (size_t)raw->width * raw->height * 3 / 2;
        if (s_conv_buf_len < need) {
            if (s_conv_buf) {
                heap_caps_free(s_conv_buf);
            }
            s_conv_buf = heap_caps_aligned_calloc(64, 1, need, MALLOC_CAP_SPIRAM);
            s_conv_buf_len = s_conv_buf ? need : 0;
        }
        if (s_conv_buf == NULL) {
            return;
        }
        yuy2_to_o_uyy_e_vyy(raw->buffer, s_conv_buf, raw->width, raw->height);
        src     = s_conv_buf;
        src_len = need;
    }
#endif

    /* Whatever reaches the encoder has to be its input layout by now - natively, via the
     * bus's conversion when this is a converted sink (software encoder), or via the repack
     * above, which is the only thing that moves src off the frame it was handed. Anything
     * else would be read as if it were, giving plausible-looking corrupt video instead of an
     * error. */
    if (src == raw->buffer && raw->fourcc != h264_enc_input_fourcc()) {
        static uint32_t bad_fmt_count;
        bad_fmt_count++;
        if (bad_fmt_count == 1 || (bad_fmt_count & 0x1F) == 0) {
            const uint32_t want = h264_enc_input_fourcc();
            ESP_LOGE(TAG, "encoder sink was handed '%.4s'; it takes '%.4s' only "
                          "(count=%" PRIu32 ")", (const char *)&raw->fourcc,
                          (const char *)&want, bad_fmt_count);
        }
        return;
    }

    /* Borrowed: valid only until the next encode, which is why it is copied into
     * the pool below rather than published directly. */
    esp_h264_out_buf_t enc = {0};
    if (h264_enc_encode_borrow((uint8_t *)src, src_len, raw->timestamp_us, &enc) != ESP_OK) {
        static uint32_t enc_fail_count;
        enc_fail_count++;
        if (enc_fail_count == 1 || (enc_fail_count & 0x1F) == 0) {
            ESP_LOGW(TAG, "h264_enc_encode_borrow() failed (count=%" PRIu32 ")",
                     enc_fail_count);
        }
        return;
    }

    /* Skip empty encoder output: a zero-length frame yields calloc(_, 0), a
     * pathological tiny pointer that NULL-checks pass and free() later corrupts
     * TLSF with (same crash family as the Opus zero-frame bug). */
    if (enc.len == 0) {
        return;
    }

    uint8_t *slot = enc_pool_take(enc.len);
    if (slot == NULL) {
        /* Already logged. Dropping one frame beats stalling the camera. */
        return;
    }
    memcpy(slot, enc.buffer, enc.len);

    publish_encoded_frame(slot, enc.len, enc.type);
    /* Nothing to free: the pool owns the buffer and will reuse this slot two
     * frames from now. */
}

/* Last publish sequence this sink saw, for gap detection below. */
static uint32_t s_pt_last_seq;

/**
 * Repackage one camera-supplied H.264 access unit and publish it.
 *
 * The hardware encoder is not involved: a UVC camera in passthrough mode hands over a
 * compressed access unit, so all this does is cache parameter sets, prepend them where a
 * joining viewer would otherwise have none, and hand the result to the encoded sinks.
 * On its own task for the same reason the encoder is - the RTP dispatch underneath
 * publish_encoded_frame() is the slow part, and it used to run on the capture loop.
 */
static void h264_passthrough_sink_on_frame(const video_raw_frame_t *raw, void *user)
{
    (void)user;

    /* A gap in the publish sequence means the bus dropped an access unit before it reached
     * us - our queue was full because this task was still busy with the previous one. A
     * compressed stream cannot absorb that: every P-frame references its predecessor, so
     * the decoder only makes sense of the stream again at the next IDR. The pump cannot
     * detect this for us; it does not know which frames a given sink missed. */
    if (s_pt_last_seq != 0 && raw->seq != s_pt_last_seq + 1) {
        if (!s_wait_for_idr) {
            ESP_LOGW(TAG, "%" PRIu32 " access unit(s) dropped before this one; waiting for IDR",
                     raw->seq - s_pt_last_seq - 1);
        }
        s_wait_for_idr = true;
    }
    s_pt_last_seq = raw->seq;

    h264_au_info_t au;
    h264_scan_au(raw->buffer, raw->len, &au);

    /* A P-frame that references a frame the viewer never got decodes to garbage, so once
     * anything is dropped we resync on the next IDR. Re-armed per session by
     * esp32p4_frame_grabber_start(), so the first frame handed downstream is an IDR. */
    if (s_wait_for_idr) {
        if (!au.has_idr) {
            s_resync_dropped++;
            if ((s_resync_dropped % 30u) == 1u) {
                ESP_LOGW(TAG, "waiting for IDR to resync, dropped %" PRIu32 " frame(s)",
                         s_resync_dropped);
            }
            return;
        }
        ESP_LOGI(TAG, "resynced on IDR after %" PRIu32 " dropped frame(s)", s_resync_dropped);
        s_resync_dropped = 0;
        s_wait_for_idr = false;
    }

    /* A keyframe without parameter sets is undecodable for a viewer that joined after the
     * camera last sent them, so prepend the cached copies. */
    const bool prepend_ps = (au.has_idr && (!au.has_sps || !au.has_pps) &&
                             s_sps_len && s_pps_len);
    const uint32_t ps_len = prepend_ps ? (s_sps_len + s_pps_len) : 0;
    const size_t   out_len = ps_len + raw->len;

    /* The same rotating pool the encoder path uses, in place of the malloc/free per frame
     * this path used to do. Only ever one of the two sinks is registered (see
     * register_raw_sink()), so the pool still has exactly one writer. */
    uint8_t *slot = enc_pool_take(out_len);
    if (slot == NULL) {
        /* Out of memory: the stream now has a hole, so resync on the next IDR. */
        s_wait_for_idr = true;
        return;
    }
    if (prepend_ps) {
        memcpy(slot, s_sps, s_sps_len);
        memcpy(slot + s_sps_len, s_pps, s_pps_len);
    }
    memcpy(slot + ps_len, raw->buffer, raw->len);

    /* Classify from the bitstream: the RTP packetizer uses this for IDR handling, and
     * marking every frame IDR leaves joining viewers without parameter sets. */
    publish_encoded_frame(slot, out_len,
                          au.has_idr ? ESP_H264_FRAME_TYPE_IDR : ESP_H264_FRAME_TYPE_P);
}

/* The encoder is a raw-frame sink; encoded frames go out through the video_sink registry,
 * which consumers join with video_sink_register().
 *
 * PASSTHROUGH, not INLINE: it runs on a task of its own, so a slow encode no longer holds
 * up the pump and every other sink with it.
 *
 * EXACTLY ONE of the two sinks is registered, chosen by what the camera actually produces.
 * They are alternatives, not a pipeline - a camera delivers either a raw surface for us to
 * encode or a compressed access unit to repackage - and the bus offers every frame to
 * every enabled sink, so registering both would run both on the same buffer. Deciding once
 * here also gives the encoder pool a single writer.
 */
static video_raw_sink_handle_t s_enc_sink;
static uint32_t                s_enc_sink_fourcc;
/* Last fps limit pushed into the sink above. Pump task only; kept so the common case is a
 * compare rather than a call into the bus. */
static uint32_t                s_enc_fps_limit;
/* Whether the pump last left the encoder sink enabled; see the idle gate in the pump. */
static bool                    s_enc_sink_on;

/* Name what the camera is actually producing, for the pump's label and for the choice of
 * encoder sink - both have to agree, so both come through here.
 *
 * V4L2 reports the ISP's semi-packed layout as plain YUV420, which is indistinguishable from
 * I420 over the wire. Only this layer knows which one it really is, so it is named here rather
 * than guessed at downstream.
 *
 * An unrecognised format is REFUSED, not assumed. esp_video_if adopts whatever the driver
 * settled on - S_FMT's result, or G_FMT's when S_FMT was rejected - with no whitelist of its
 * own, so a UVC camera that negotiated NV12 or MJPEG used to be labelled as the ISP layout and
 * then read as semi-packed YUV420 by the encoder and mapped to PPA_SRM_COLOR_MODE_YUV420 by the
 * converter. That produces corrupted video and a corrupted preview with nothing logged.
 *
 * @return false when @p pixfmt is not a format this pipeline can carry.
 */
static bool capture_fourcc(uint32_t pixfmt, uint32_t *out)
{
    switch (pixfmt) {
    case V4L2_PIX_FMT_H264:   *out = VIDEO_FOURCC_H264;   return true;
    case V4L2_PIX_FMT_YUYV:   *out = VIDEO_FOURCC_YUYV;   return true;
    case V4L2_PIX_FMT_UYVY:   *out = VIDEO_FOURCC_UYVY;   return true;
    case V4L2_PIX_FMT_RGB565: *out = VIDEO_FOURCC_RGB565; return true;
    case V4L2_PIX_FMT_RGB24:  *out = VIDEO_FOURCC_RGB24;  return true;
    /* See the static asserts at the top: V4L2 has no separate code for the ISP's layout, so
     * this is the one place the relabel happens. */
#if MEDIA_STREAM_ENABLE_MIPI_CSI_CAM_SENSOR
    /* The ISP's semi-packed layout travels under the plain YUV420 label. Only behind an
     * ISP; a DVP sensor claiming YUV420 is refused rather than misread. */
    case V4L2_PIX_FMT_YUV420: *out = VIDEO_FOURCC_O_UYY_E_VYY; return true;
#endif
    default:                                              return false;
    }
}

/* The snapshot copy, as a sink.
 *
 * PASSTHROUGH, so the copy runs on the sink's own task with the camera buffer checked out
 * rather than on the pump. A full-frame memcpy is 1.3 MiB at 720p and 3 MiB at 1080p; on the
 * pump that was time the camera was not being drained, and it delayed every other sink's copy
 * of that frame. Here the pump publishes and goes straight back for the next one.
 *
 * The cost is a camera buffer, pinned for as long as the memcpy takes, charged against
 * LOAN_CAP. The budget is fully committed in every project in this tree, so this sink is
 * REGISTERED PER REQUEST (see esp32p4_snapshot_intercept_frame) instead of living for the
 * session: it claims its buffer while a snapshot is in flight and gives the slot back
 * afterwards. A permanent reservation for something most projects never call - and
 * webrtc_person_detect does not call it at all - would be the wrong trade.
 *
 * With the budget spent - the encoder sink alone takes all of it at the default
 * CONFIG_MEDIA_STREAM_CAM_BUFFER_COUNT - the request registers INLINE instead. The one copy
 * then runs on the pump, which costs at most a frame of capture time and claims no loan.
 *
 * queue_depth 0: one frame, no staging. There is nothing to pipeline; the request wants the
 * next frame and then it is done.
 */
static video_raw_sink_handle_t s_snapshot_sink;

static void snapshot_sink_on_frame(const video_raw_frame_t *frame, void *user)
{
    (void)user;

    /* Not for a camera-supplied access unit: the snapshot consumers expect a raw surface of
     * w*h*3/2 and would read a compressed buffer as YUV420. Asking the frame rather than the
     * pump's local is the better test - it is the format of the buffer in hand. */
    if (frame->fourcc == VIDEO_FOURCC_H264) {
        return;
    }
    /* Backstop: registration and `requested = true` are separate steps, so a frame can be
     * offered before the request is fully set up. */
    if (!s_snapshot.requested || !s_snapshot.buffer) {
        return;
    }

    /* Never truncate: the JPEG encoder sizes its read from width x height, so a
     * partial frame would have it read past the buffer. The request fails instead. */
    s_snapshot.copied = (frame->len <= s_snapshot.buffer_size);
    if (s_snapshot.copied) {
        memcpy(s_snapshot.buffer, frame->buffer, frame->len);
    }
    s_snapshot.frame_len = frame->len;
    s_snapshot.width     = frame->width;
    s_snapshot.height    = frame->height;
    s_snapshot.requested = false;

    if (s_snapshot.done) {
        xSemaphoreGive(s_snapshot.done);
    }
}

/* Claim the sink for one request: PASSTHROUGH while a camera buffer is free to lend,
 * INLINE when the streaming sinks have claimed them all. */
static esp_err_t snapshot_sink_arm(void)
{
    if (s_snapshot_sink != NULL) {
        return ESP_ERR_INVALID_STATE;       /* A request is already in flight. */
    }

    video_raw_sink_config_t cfg = {
        .name        = "snapshot",
        .mode        = VIDEO_RAW_MODE_PASSTHROUGH,
        .on_frame    = snapshot_sink_on_frame,
        .queue_depth = 0,
        /* Below the pump and the encoder, which both run at CONFIG_VIDEO_ENCODER_TASK_PRIORITY:
         * a multi-megabyte memcpy should not time-slice against the thing that has a frame
         * deadline. The 5 s caller timeout leaves plenty of room to be scheduled late. */
        .task_prio   = 3,
    };

    if (video_raw_bus_loans_unclaimed() < 1) {
        ESP_LOGI(TAG, "Snapshot: every camera buffer is on loan; copying on the capture pump");
        cfg.mode = VIDEO_RAW_MODE_INLINE;
    }
    esp_err_t err = video_raw_sink_register(&cfg, &s_snapshot_sink);
    if (err == ESP_ERR_NO_MEM && cfg.mode == VIDEO_RAW_MODE_PASSTHROUGH) {
        /* Another sink took the last buffer since the check. */
        cfg.mode = VIDEO_RAW_MODE_INLINE;
        err = video_raw_sink_register(&cfg, &s_snapshot_sink);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Snapshot sink registration failed: %s", esp_err_to_name(err));
        s_snapshot_sink = NULL;
        return err;
    }
    video_raw_sink_set_enabled(s_snapshot_sink, true);
    return ESP_OK;
}

/* Unregister waits for the callback to finish and joins the task, so the memcpy is complete
 * and the camera buffer is back with the driver by the time this returns. */
static void snapshot_sink_disarm(void)
{
    if (s_snapshot_sink == NULL) {
        return;
    }
    video_raw_sink_unregister(s_snapshot_sink);
    s_snapshot_sink = NULL;
}

static esp_err_t register_raw_sink(void)
{
    uint32_t capture_pixfmt = 0;
    (void)esp_video_if_get_pixel_format(&capture_pixfmt);

    uint32_t camera_fourcc = 0;
    if (!capture_fourcc(capture_pixfmt, &camera_fourcc)) {
        ESP_LOGE(TAG, "camera negotiated '%.4s', which this pipeline cannot carry",
                 (const char *)&capture_pixfmt);
        return ESP_ERR_NOT_SUPPORTED;
    }
    const bool     passthrough = (camera_fourcc == VIDEO_FOURCC_H264);
    const uint32_t want_fourcc = passthrough ? VIDEO_FOURCC_H264 : h264_enc_input_fourcc();

    /* A camera format the software encoder does not read is converted to its input on the
     * sink's own task, at the camera's resolution. The camera buffer goes back as soon as
     * that pass is done, so the encode itself holds none. Checked here so an unconvertible
     * format fails init instead of disabling the sink on its first frame. */
    bool convert = false;
#if MEDIA_STREAM_HAS_SW_H264_ENC
    convert = !passthrough && camera_fourcc != want_fourcc;
    if (convert && video_frame_convert_check(camera_fourcc, want_fourcc) != ESP_OK) {
        ESP_LOGE(TAG, "the camera delivers '%.4s', which the software encoder cannot take "
                      "or have converted to '%.4s'",
                 (const char *)&camera_fourcc, (const char *)&want_fourcc);
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif
    video_resolution_t cam_res = {0};
    if (convert && (esp_video_if_get_resolution(&cam_res) != ESP_OK ||
                    cam_res.width == 0 || cam_res.height == 0)) {
        ESP_LOGE(TAG, "camera resolution unknown; cannot size the encoder's conversion");
        return ESP_ERR_INVALID_STATE;
    }

    if (s_enc_sink != NULL) {
        if (s_enc_sink_fourcc == want_fourcc) {
            return ESP_OK;               /* Already subscribed to this format; nothing to do. */
        }
        /* Re-init with a different camera behind it - a UVC device replaced by one that
         * negotiated another format. Swap the sink rather than feeding the old one bytes
         * it will misread. */
        ESP_LOGW(TAG, "capture format changed to '%.4s'; re-registering the encoder sink",
                 (const char *)&want_fourcc);
        video_raw_sink_unregister(s_enc_sink);
        s_enc_sink = NULL;
        s_enc_fps_limit = 0;   /* The new sink starts ungated; do not skip the first push. */
    }

    const video_raw_sink_config_t cfg = {
        .name       = passthrough ? "h264-pass" : "h264-enc",
        .mode       = convert ? VIDEO_RAW_MODE_CONVERTED : VIDEO_RAW_MODE_PASSTHROUGH,
        .want_fourcc = convert ? want_fourcc : 0,
        .want_width  = cam_res.width,
        .want_height = cam_res.height,
        .on_frame   = passthrough ? h264_passthrough_sink_on_frame : h264_raw_sink_on_frame,
        .user       = NULL,
        .task_stack = CONFIG_VIDEO_ENCODER_TASK_STACK_SIZE,
        .task_prio  = ENC_TASK_PRIO,
        .task_core  = CONFIG_VIDEO_ENCODER_TASK_CORE < 0 ? VIDEO_RAW_SINK_CORE_ANY
                                                         : VIDEO_RAW_SINK_CORE(CONFIG_VIDEO_ENCODER_TASK_CORE),

        /* Depth 1, so the claim is 2: one queued plus one in hand. That second buffer is
         * what stops the pump stalling behind an encode that runs longer than the frame
         * interval - without it the capture rate would fall to the encode rate and take
         * every other sink's rate down with it. */
        .queue_depth   = 1,

        /* Latest-frame-wins. */
        .overflow  = VIDEO_RAW_OVERFLOW_DROP_OLD,

        /* Starts ungated. The capture loop pushes the rate controller's arbitrated target
         * in with video_raw_sink_set_fps_limit() as the ladder moves, so the gate is
         * dynamic without being re-registered - and stays 0 for the passthrough sink,
         * whose sequence numbers must not be made gappy or its drop detection fires on
         * frames the ladder skipped on purpose. */
        .fps_limit = 0,
    };

    esp_err_t err = video_raw_sink_register(&cfg, &s_enc_sink);
    if (err != ESP_OK) {
        /* Fatal to the caller, not just noisy here. Without this sink the pump publishes every
         * frame to nobody: capture looks healthy, enc_fps reads 0, and nothing in start() or
         * init() said no. The usual cause is a loan budget too small for it - see LOAN_CAP. */
        ESP_LOGE(TAG, "Failed to register raw sink: %s", esp_err_to_name(err));
        s_enc_sink = NULL;
        return err;
    }
    s_enc_sink_fourcc = want_fourcc;
    video_raw_sink_set_enabled(s_enc_sink, true);
    s_enc_sink_on = true;
    return ESP_OK;
}
#endif /* USE_ESP_VIDEO_IF */

#if MEDIA_STREAM_ENABLE_USB_UVC_CAM_SENSOR && CONFIG_MEDIA_STREAM_UVC_PASSTHROUGH_H264
/**
 * Stop and restart the UVC stream, with the raw-sink bus parked around it.
 *
 * The camera only reads its encoder configuration during STREAMON, so every camera-side
 * rate lever below ends up here. Restarting frees the capture buffers and re-negotiates
 * the format.
 *
 * Sinks hold camera buffers on their own tasks, asynchronously, and freeing the buffers underneath
 * one is a use-after-free that would surface as corrupted video rather than a crash. So the bus is
 * halted and drained first, exactly as esp32p4_frame_grabber_stop() does it.
 *
 * @return the result of esp_video_if_restart(), or ESP_ERR_INVALID_STATE when a sink was still
 *         holding a camera frame and the restart was skipped rather than risked. The bus is
 *         resumed either way, so a failed restart leaves the pipeline idle rather than wedged,
 *         and an INVALID_STATE one leaves it streaming exactly as it was.
 */
static esp_err_t uvc_restart_stream(void)
{
    video_raw_bus_halt();
    if (!video_raw_bus_drain()) {
        /* A sink did not give its frame back in time, and on UVC esp_video_if_start() FREES and
         * unmaps every capture buffer - including the one that sink is reading. Abandon the
         * actuation instead: a rate change we skip costs a second of slightly wrong bitrate,
         * where a use-after-free here costs corrupted video or a crash. The caller retries. */
        ESP_LOGW(TAG, "a sink is still holding a camera frame; skipping the UVC restart");
        video_raw_bus_resume();
        return ESP_ERR_INVALID_STATE;
    }

    /* Not stop() + start(): with another consumer holding the camera that pair only moves
     * the hold count down and up again and reports success without a STREAMOFF. */
    esp_err_t err = esp_video_if_restart();
    if (err == ESP_OK) {
        err = register_raw_sink();
    }
    video_raw_bus_resume();
    return err;
}
#endif

/**
 * The capture pump.
 *
 * Dequeue a camera frame, publish it, go back for the next one. Nothing that can take
 * milliseconds belongs here: every microsecond spent in this loop is a microsecond the
 * camera's buffers are not being drained, and the driver only has
 * CONFIG_MEDIA_STREAM_CAM_BUFFER_COUNT of them.
 *
 * Nothing is special-cased here any more, and nothing in the fan-out does real work on this
 * task either: the snapshot copy, the last thing that did, is a PASSTHROUGH sink on its own
 * task now. An inline sink would still run here, inside publish(), and the rule above would
 * apply to it in full - see CONFIG_VIDEO_RAW_SINK_SLOW_WARN_US.
 */
static void video_pump_task(void *arg)
{
    (void)arg;
    ESP_LOGD(TAG, "Capture pump task started (singleton mode - runs continuously)");

    while (1) {
        // Check if capture should be running
        if (!s_p4_enc_data.running) {
            ESP_LOGD(TAG, "Capture pump paused, waiting for start signal...");
            /* Published before blocking: it tells esp32p4_frame_grabber_stop() that no
             * capture buffer is held any more, so the caller may unmap them. */
            s_task_parked = true;
            // Wait for start signal (blocking)
            xSemaphoreTake(s_p4_enc_data.run_semaphore, portMAX_DELAY);
            s_task_parked = false;
            ESP_LOGD(TAG, "Capture pump resumed");
        }

#if USE_ESP_VIDEO_IF
        // Get raw frame
        video_fb_t *raw_frame = esp_video_if_get_frame();
        if (!raw_frame) {
            /* Log rate-limited so we can see if the pump is starved waiting for camera
             * frames (ISP recovery during fast motion). */
            static uint32_t null_frame_count;
            null_frame_count++;
            if (null_frame_count == 1 || (null_frame_count & 0x3F) == 0) {
                ESP_LOGW(TAG, "esp_video_if_get_frame() returned NULL (count=%" PRIu32 ")", null_frame_count);
            }
            vTaskDelay(pdMS_TO_TICKS(CAMERA_RETRY_WAIT_MS));
            continue;
        }

        /* What the camera actually hands us decides how it is labelled, and nothing more:
         * a UVC camera delivering H.264 gives a compressed access unit, not a YUV420
         * surface. Which sink is subscribed was settled at registration; the pump does not
         * branch on the format beyond naming it and skipping the raw-only hooks. */
        uint32_t capture_pixfmt = 0;
        (void)esp_video_if_get_pixel_format(&capture_pixfmt);

        uint32_t fourcc = 0;
        if (!capture_fourcc(capture_pixfmt, &fourcc)) {
            /* Publishing it would hand every sink bytes in a layout none of them expects.
             * Give the buffer straight back instead. */
            static uint32_t bad_fmt_count;
            bad_fmt_count++;
            if (bad_fmt_count == 1 || (bad_fmt_count & 0x3F) == 0) {
                ESP_LOGE(TAG, "camera is producing '%.4s', which this pipeline cannot carry "
                              "(count=%" PRIu32 ")", (const char *)&capture_pixfmt, bad_fmt_count);
            }
            esp_video_if_release_frame(raw_frame);
            vTaskDelay(pdMS_TO_TICKS(CAMERA_RETRY_WAIT_MS));
            continue;
        }
        video_resolution_t cap_res = {0};
        const bool have_res = (esp_video_if_get_resolution(&cap_res) == ESP_OK &&
                               cap_res.width && cap_res.height);

        if (have_res) {
            raw_frame->width  = cap_res.width;
            raw_frame->height = cap_res.height;
        }

        /* Congestion control stage 1: tell the encoder's sink what frame rate the ladder
         * is asking for, and let the BUS drop the difference.
         *
         * This is a per-frame atomic load and, on the rare frame where the target moved, a
         * one-byte store. The gate itself then runs inside the fan-out below, on this task,
         * before the frame is offered to the encoder sink at all - so a frame skipped for
         * congestion never enters a queue, never pins one of the camera's loanable buffers,
         * and never wakes the encoder task. It also lands in that sink's dropped_rate,
         * which is what tells "the ladder asked for fewer" apart from "the encoder fell
         * behind" in sink-stats.
         *
         * The gate deliberately does NOT cover the other sinks: a congested uplink is no
         * reason to starve the preview or the inference model, neither of which sends
         * anything. Nor does it cover the passthrough sink, which has no fps lever - the
         * frames there are already encoded and dropping one corrupts the stream to the next
         * IDR, so its limit stays 0. */
        if (s_enc_sink != NULL && s_enc_sink_fourcc != VIDEO_FOURCC_H264) {
            uint32_t target = video_rate_ctrl_target_fps();
#if MEDIA_STREAM_HAS_SW_H264_ENC
            /* The software encoder's cap holds whether or not a controller is steering;
             * with none, the target is 0 and would otherwise offer it every frame. */
            if (target == 0 || target > CONFIG_MEDIA_STREAM_SW_H264_MAX_FPS) {
                target = CONFIG_MEDIA_STREAM_SW_H264_MAX_FPS;
            }
#endif
            if (target != s_enc_fps_limit) {
                video_raw_sink_set_fps_limit(s_enc_sink, (uint8_t)((target > 255) ? 0 : target));
                s_enc_fps_limit = target;
                /* And the encoder is told the rate it will now be offered, which its bit
                 * budget per frame follows (software encoder only). */
                uint32_t enc_fps = target;
                if (have_res && cap_res.fps != 0 && enc_fps > cap_res.fps) {
                    enc_fps = cap_res.fps;
                }
                (void)h264_enc_set_fps(enc_fps);
            }

            /* Nothing takes the encoded stream right now - the camera is up for a raw
             * consumer alone (a detector, a preview). Encoding would spend the S3's CPU or the
             * P4's encoder on frames every sink drops, so the encoder sink is switched off:
             * the bus then neither offers it frames nor converts them for it. A sink that is
             * enabled waits for a keyframe, so on the way back one is asked for at once,
             * rather than at the end of the GOP or after the PLI cooldown. */
            const bool want_enc = video_sink_any_enabled();
            if (want_enc != s_enc_sink_on) {
                video_raw_sink_set_enabled(s_enc_sink, want_enc);
                s_enc_sink_on = want_enc;
                if (want_enc) {
                    (void)h264_enc_request_idr_now();
                }
            }
        }

        /* Ownership passes to the bus: it fans the frame out to every registered sink and
         * returns the buffer to the driver once the last of them is done with it. The
         * buffer is published AS CAPTURED - any consumer needing a different layout
         * converts for itself. */
        video_raw_bus_publish(raw_frame, fourcc, have_res ? cap_res.fps : 0);

        /* Capture-rate window, deliberately separate from the enc_fps line that
         * publish_encoded_frame() owns. With the encoder on its own task the two numbers
         * can legitimately differ, and which one moved says where to look: cap_fps down
         * means the camera or this loop, cap_fps steady with enc_fps down means the
         * encoder or a sink sitting on buffers. bus_ms is how much of the second the pump
         * spent inside the fan-out - it should be near zero unless a sink chose
         * VIDEO_RAW_OVERFLOW_BLOCK. */
        static uint64_t cap_window_start_us;
        static uint32_t cap_window_frames;
        cap_window_frames++;
        const uint64_t cap_now_us = esp_timer_get_time();
        if (cap_window_start_us == 0) {
            cap_window_start_us = cap_now_us;
        } else if (cap_now_us - cap_window_start_us >= 1000000ULL) {
            const uint64_t cap_window_us = cap_now_us - cap_window_start_us;
            atomic_store(&s_live_cap_fps,
                         (uint32_t)((uint64_t)cap_window_frames * 1000000ULL / cap_window_us));
            ESP_LOGI(TAG, "cap_fps: in=%" PRIu32 " (bus_ms=%" PRIu32 "/%" PRIu32 ")",
                     (uint32_t)((uint64_t)cap_window_frames * 1000000ULL / cap_window_us),
                     video_raw_bus_take_window_us() / 1000,
                     (uint32_t)(cap_window_us / 1000));
            cap_window_start_us = cap_now_us;
            cap_window_frames = 0;
        }
#else
        static int frames_cnt = 0;
        esp_err_t ret = esp_h264_hw_enc_process_one_frame();
        if (ret != ESP_OK) {
            if (ret != ESP_ERR_NOT_FOUND) {
                ESP_LOGE(TAG, "Encoding failed");
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        frames_cnt++;
        if (frames_cnt % 100 == 0) {
            ESP_LOGI(TAG, "frames_received_cnt %d, curr frame len %" PRIu32, frames_received_cnt, h264_out_data.len);
            print_mem_stats(TAG);
            if (frames_cnt % 250 == 0) {
                // Keep setting the bitrate periodically
                esp_h264_hw_enc_set_reset_request();
            }
        }

        /* Skip empty encoder output. esp_h264_hw_enc_process_one_frame() can
         * legitimately return ESP_OK with len=0 (e.g. skipped P-frame slot).
         * Passing such a frame downstream produces calloc(_, 0) ->
         * pathological tiny ptr -> later free() corrupts TLSF (same crash
         * family as the Opus zero-frame bug seen in writeFrame heap fault).
         */
        if (h264_out_data.len == 0) {
            continue;
        }

        /* This path has no separate raw frame to hand to a sink - the camera pushes
         * straight into the encoder - so publish the encoder's own output buffer directly.
         * Sinks borrow it for the duration of the dispatch, which removes the alloc+memcpy
         * this loop used to do on every frame. */
        esp_cache_msync(h264_out_data.buffer, (h264_out_data.len + 63) & ~63, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        publish_encoded_frame(h264_out_data.buffer, h264_out_data.len, h264_out_data.type);
#endif
    }

    ESP_LOGE(TAG, "Capture pump task unexpectedly exited!");
}

esp_err_t esp32p4_frame_grabber_init(void)
{
    // Singleton pattern: pump task remains, but check if esp_video_if needs reinitialization
    if (s_p4_enc_data.encoder_initialized) {
        ESP_LOGD(TAG, "ESP32P4 frame grabber already initialized (singleton)");
#if USE_ESP_VIDEO_IF
        /* On UVC, esp_video_if_init() reaches esp_video_if_start(), which FREES and unmaps the
         * previous session's capture buffers. If the last teardown left a sink holding one, that
         * free is a use-after-free. Give it one more chance to come back, then refuse. */
        if (!s_drain_clean) {
            s_drain_clean = video_raw_bus_drain();
            if (!s_drain_clean) {
                ESP_LOGE(TAG, "a sink is still holding a camera frame; refusing to re-init the "
                              "capture interface over buffers it may be reading");
                return ESP_ERR_INVALID_STATE;
            }
        }
        // Reinitialize esp_video_if if it was deinitialized (for power/security reasons)
        esp_err_t ret = cam_hold();
        if (ret != ESP_OK) {
            /* Must be reported, not just logged: the caller starts the pump next, and
               that task would immediately DQBUF a camera that is not there. */
            ESP_LOGE(TAG, "Failed to reinitialize video interface: %s", esp_err_to_name(ret));
            return ret;
        }
        /* The camera behind us may not be the one from last time - a UVC device can be
         * replaced by one that negotiates a different format - and which encoder sink is
         * correct follows from that. No-op when the format is unchanged. */
        ret = register_raw_sink();
        if (ret != ESP_OK) {
            cam_release();
            return ret;
        }
#endif
        return ESP_OK;
    }

    init_chip();
    init_clock_once();

#if H264_ENCODE
    /* Set once the encoder is up, so a failure after that takes it down again. */
    bool encoder_up = false;
#endif

    // Create semaphore for start/stop control
    s_p4_enc_data.run_semaphore = xSemaphoreCreateBinary();
    if (!s_p4_enc_data.run_semaphore) {
        ESP_LOGE(TAG, "Failed to create run semaphore");
        goto cleanup;
    }
#if USE_ESP_VIDEO_IF
    /* Retry: a USB camera may not have finished enumerating when the first session
     * starts (the UVC device waits ~10 s for it, then open() returns ENODEV). Failing
     * outright here kills the whole session for what is often a transient miss. */
    esp_err_t ret = ESP_FAIL;
    for (int attempt = 1; attempt <= CAMERA_INIT_MAX_ATTEMPTS; attempt++) {
        ret = cam_hold();
        if (ret == ESP_OK) {
            if (attempt > 1) {
                ESP_LOGW(TAG, "video interface initialized on attempt %d", attempt);
            }
            break;
        }
        ESP_LOGW(TAG, "video interface init attempt %d/%d failed: %s",
                 attempt, CAMERA_INIT_MAX_ATTEMPTS, esp_err_to_name(ret));
        if (attempt < CAMERA_INIT_MAX_ATTEMPTS) {
            vTaskDelay(pdMS_TO_TICKS(CAMERA_INIT_RETRY_DELAY_MS));
        }
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize video interface after %d attempts",
                 CAMERA_INIT_MAX_ATTEMPTS);
        goto cleanup;
    }
    ESP_LOGD(TAG, "video interface initialized");
#else
    if (camera_init() != ESP_OK) {
        ESP_LOGE(TAG, "Camera initialization failed");
        goto cleanup;
    }
#endif
    vTaskDelay(pdMS_TO_TICKS(10));
#if SDCARD_SAVE
    sdmmc_card_t *sdcard = bsp_sdcard_mount();
    if (sdcard == NULL) {
        ESP_LOGE(TAG, "sdcard initialization failed!");
        goto cleanup;
    }

    printf("Filesystem mounted\n");
    // Card has been initialized, print its properties
    sdmmc_card_print_info(stdout, sdcard);

    char h264_name[100] = "/sdcard/encoded_file.h264"; // CONFIG_BSP_SD_MOUNT_POINT
    // sprintf(h264_name, "/eMMC/res_%d_%d.264", 1920, 1080);
    printf("h264_name %s \n", h264_name);

    f264 = fopen(h264_name, "wb+");
    if (f264 == NULL) {
        printf("H264 file create failed\n");
        esp32p4_frame_grabber_cleanup();
        goto cleanup;
    }
#endif

#if H264_ENCODE
    h264_enc_user_cfg_t cfg = {
        .enc_cfg = DEFAULT_ENCODER_CFG()
    };
    /* The encoder runs below the camera's rate (software encoder cap); see the rate ladder. */
    bool fps_capped = false;

    /* Get the ACTUAL camera resolution (which may differ from desired due to fallback) */
#if USE_ESP_VIDEO_IF
    video_resolution_t actual_resolution = {0};
    if (esp_video_if_get_resolution(&actual_resolution) == ESP_OK &&
        actual_resolution.width != 0 && actual_resolution.height != 0) {
        cfg.enc_cfg.res.width = actual_resolution.width;
        cfg.enc_cfg.res.height = actual_resolution.height;
        if (actual_resolution.fps != 0) {
            cfg.enc_cfg.fps = actual_resolution.fps;
        }
        ESP_LOGI(TAG, "Configuring encoder with actual camera resolution: %dx%d@%d",
                 cfg.enc_cfg.res.width, cfg.enc_cfg.res.height, cfg.enc_cfg.fps);
    }

    /* Encoder bitrate ceiling = rate-controller max, derived as
     *     max = LINK_BASE * (height / REF_HEIGHT)
     * LINK_BASE is the link's sustainable budget (~1 Mbps on a contended 2.4 GHz
     * C6 uplink; would be ~2 Mbps on 5 GHz once band detection lands). The
     * height ratio scales it by resolution: 720p -> 1.0x, 1080p -> 1.5x. This
     * reproduces the 1M/1.5M (2.4G) and 2M/3M (5G) tiers from one base + a
     * ratio, and degrades sanely for smaller resolutions. The controller sheds
     * down to a flat ~256 Kbps survival floor; QP bounds cap per-frame quality. */
    #define LINK_BASE_BITRATE_BPS   (ENC_LINK_KBPS * 1024)
    #define REF_HEIGHT              720
    cfg.enc_cfg.rc.bitrate = (uint32_t)(((uint64_t)LINK_BASE_BITRATE_BPS *
                                         cfg.enc_cfg.res.height) / REF_HEIGHT);
#if MEDIA_STREAM_HAS_HW_H264_ENC
    /* The encoder clamps every later change to the cap. A start above it would make the
     * top rungs of the rate control's ladder all land on the cap. */
    if (cfg.enc_cfg.rc.bitrate > CONFIG_MEDIA_STREAM_HW_H264_MAX_KBPS * 1024u) {
        ESP_LOGW(TAG, "Start bitrate %" PRIu32 " kbit/s is above the cap; using %d kbit/s",
                 (uint32_t) (cfg.enc_cfg.rc.bitrate / 1024), CONFIG_MEDIA_STREAM_HW_H264_MAX_KBPS);
        cfg.enc_cfg.rc.bitrate = CONFIG_MEDIA_STREAM_HW_H264_MAX_KBPS * 1024u;
    }
#endif
    /* qp_max raised to 46 so high-motion frames compress harder and stay
     * within the 2.4 GHz C6 uplink budget. At the old ceilings (40 / 42)
     * full-frame motion produced 20-32 KB frames that took 200-305 ms to
     * send, collapsing send_v_fps to 3-6. Higher qp_max trades transient
     * motion blur for stable fps; static scenes are unaffected (qp_min
     * unchanged, so quality stays high when there's bitrate headroom). */
    cfg.enc_cfg.rc.qp_min = (cfg.enc_cfg.res.height > 720) ? ENC_QP_MIN_HI : ENC_QP_MIN;
    cfg.enc_cfg.rc.qp_max = ENC_QP_MAX;
    /* GOP trades steady-state bitrate against packet-loss recovery latency:
     * a shorter interval means the decoder resyncs at the next periodic IDR
     * soon after any loss, but keyframes are the largest frames so more of
     * them costs bandwidth. On the flaky 2.4GHz uplink, bounded recovery wins
     * over a leaner steady state. 15 = IDR every ~0.6s at 25fps / ~1s at 15fps. */
    cfg.enc_cfg.gop = ENC_GOP;

#if MEDIA_STREAM_HAS_SW_H264_ENC
    /* The software encoder runs well below the sensor's rate (about 11 fps at QVGA on an
     * S3), so its configured rate is capped to what it can hold; the pump's fps gate then
     * drops the rest before they are queued. It needs a QP range to act on bitrate at all,
     * and without a forced-IDR API its GOP is what bounds recovery from a lost frame. */
    if (cfg.enc_cfg.fps > CONFIG_MEDIA_STREAM_SW_H264_MAX_FPS) {
        cfg.enc_cfg.fps = CONFIG_MEDIA_STREAM_SW_H264_MAX_FPS;
        fps_capped = true;
    }
    cfg.enc_cfg.gop       = CONFIG_MEDIA_STREAM_SW_H264_GOP;
    cfg.enc_cfg.rc.qp_min = CONFIG_MEDIA_STREAM_SW_H264_QP_MIN;
    cfg.enc_cfg.rc.qp_max = CONFIG_MEDIA_STREAM_SW_H264_QP_MAX;

    /* Encode the camera's own layout when the encoder reads it, and I420 otherwise; the
     * encoder sink converts to it (register_raw_sink()). */
    uint32_t cam_pixfmt = 0, cam_fourcc = 0;
    (void)esp_video_if_get_pixel_format(&cam_pixfmt);
    if (!capture_fourcc(cam_pixfmt, &cam_fourcc)) {
        ESP_LOGE(TAG, "camera negotiated '%.4s', which this pipeline cannot carry",
                 (const char *)&cam_pixfmt);
        goto cleanup;
    }
    cfg.enc_cfg.pic_type = (h264_enc_input_for(cam_fourcc) == VIDEO_FOURCC_YUYV)
                           ? ESP_H264_RAW_FMT_YUYV : ESP_H264_RAW_FMT_I420;
#endif
#else
    cfg.read_cb = &data_read_callback,
    cfg.write_cb = &data_write_callback,
#endif

#if MEDIA_STREAM_ENABLE_USB_UVC_CAM_SENSOR && CONFIG_MEDIA_STREAM_UVC_PASSTHROUGH_H264
    /* The camera encodes for us, so neither the hardware encoder nor the rate
     * controller has anything to do: setting the encoder up would open the H.264
     * hardware and reserve a w*h*1.5 PSRAM output buffer (~3 MB at 1080p) that is never
     * written, and the controller can only throttle by dropping frames, which breaks a
     * compressed stream's reference chain.
     *
     * Consequence worth knowing: the PLI -> force-IDR path lives in that encoder, so a
     * viewer's PLI cannot shorten the wait for a key frame here - recovery is bounded by
     * the camera's own GOP until the driver exposes UVC encoding-unit controls. */
    ESP_LOGI(TAG, "UVC passthrough: hardware encoder and rate control stay idle");
    (void)fps_capped;
#else
    if (h264_enc_setup(&cfg) != ESP_OK) {
        ESP_LOGE(TAG, "H.264 encoder setup failed");
        goto cleanup;
    }
    encoder_up = true;

    /* Congestion-adaptive rate control: fps-first degradation (floor 12),
     * bitrate as stage 2, with recovery. Driven by send-latency reports
     * from kvs_media. */
    video_rate_ctrl_init(cfg.enc_cfg.fps, cfg.enc_cfg.rc.bitrate,
                         cfg.enc_cfg.res.width, cfg.enc_cfg.res.height,
                         /* fps_actuable = */ true, fps_capped);
#endif

    /* TCB stays in INTERNAL — accessed from the scheduler tick ISR.
     * Stack moves to SPIRAM — the pump doesn't run with cache disabled.
     * Requires CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y. */
    s_p4_enc_data.task_buffer = heap_caps_calloc(1, sizeof(StaticTask_t), MALLOC_CAP_INTERNAL);
    s_p4_enc_data.task_stack = heap_caps_calloc(1, PUMP_TASK_STACK_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_p4_enc_data.task_buffer || !s_p4_enc_data.task_stack) {
        ESP_LOGE(TAG, "Failed to allocate task buffers");
        goto cleanup;
    }

    s_p4_enc_data.running = false;  // Start in stopped state

#if USE_ESP_VIDEO_IF
    /* Wire the encoder in as a raw sink before the pump can run. After esp_video_if_init(),
     * because which of the two sinks it registers depends on the negotiated format. Fatal:
     * without it the pump would publish every frame to nobody. */
    if (register_raw_sink() != ESP_OK) {
        goto cleanup;
    }
#endif

    s_p4_enc_data.pump_task_handle = xTaskCreateStatic(video_pump_task, "video_pump", PUMP_TASK_STACK_SIZE,
                                                       NULL, ENC_TASK_PRIO, s_p4_enc_data.task_stack, s_p4_enc_data.task_buffer);

    if (s_p4_enc_data.pump_task_handle == NULL) {
        ESP_LOGE(TAG, "failed to create capture pump task!");
        goto cleanup;
    }
#endif

    s_p4_enc_data.encoder_initialized = true;

    ESP_LOGD(TAG, "ESP32P4 frame grabber initialized as singleton (stopped, use start() to begin)");
    return ESP_OK;

cleanup:
    // Conditional cleanup based on what was allocated
#if H264_ENCODE
    if (encoder_up) {
        h264_enc_destroy();
    }
#endif
    if (s_p4_enc_data.task_buffer != NULL) {
        heap_caps_free(s_p4_enc_data.task_buffer);
        s_p4_enc_data.task_buffer = NULL;
    }
    if (s_p4_enc_data.task_stack != NULL) {
        heap_caps_free(s_p4_enc_data.task_stack);
        s_p4_enc_data.task_stack = NULL;
    }
    if (s_p4_enc_data.run_semaphore != NULL) {
        vSemaphoreDelete(s_p4_enc_data.run_semaphore);
        s_p4_enc_data.run_semaphore = NULL;
    }
#if USE_ESP_VIDEO_IF
    cam_release();
#endif
    ESP_LOGE(TAG, "ESP32P4 frame grabber initialization failed");
    return ESP_FAIL;
}

esp_err_t esp32p4_frame_grabber_start(void)
{
    if (!s_p4_enc_data.encoder_initialized) {
        ESP_LOGE(TAG, "ESP32P4 frame grabber not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    /* Each session starts from a key frame, and the previous session's parameter sets
     * may describe a different format. */
    s_wait_for_idr = true;
    s_resync_dropped = 0;
    h264_forget_parameter_sets();
#if USE_ESP_VIDEO_IF
    /* The bus's sequence counter is free-running, so it keeps climbing across a stop. Clear
     * the sink's memory of it or the first frame of this session reads as a gap of however
     * many frames the last session ended on, and reports a hole that is really just the
     * gap between sessions. */
    s_pt_last_seq = 0;
#endif

    if (s_p4_enc_data.running) {
        ESP_LOGD(TAG, "ESP32P4 frame grabber already running");
        return ESP_OK;
    }

#if USE_ESP_VIDEO_IF && MEDIA_STREAM_ENABLE_USB_UVC_CAM_SENSOR && CONFIG_MEDIA_STREAM_UVC_PASSTHROUGH_H264
    /* A passthrough build never sets up the encoder, but the format fallback list can
     * still land on a raw format. Refuse here rather than crash on the first frame. */
    uint32_t pixfmt = 0;
    if (esp_video_if_get_pixel_format(&pixfmt) != ESP_OK || pixfmt != V4L2_PIX_FMT_H264) {
        ESP_LOGE(TAG, "UVC passthrough needs H.264 but the camera negotiated 0x%08" PRIx32
                 "; disable MEDIA_STREAM_UVC_PASSTHROUGH_H264 to encode locally", pixfmt);
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif

#if USE_ESP_VIDEO_IF
    /* A camera this grabber kept holding across the stop may have stopped delivering
     * meanwhile, and a session started on it would get nothing. Restarting is safe here
     * the way uvc_restart_stream() makes it safe: the pump is parked, the bus still halted
     * from stop(), and every sink gave its frames back. */
    _lock_acquire(&s_dequeue_lock);
    if (s_cam_held && s_drain_clean && s_task_parked && esp_video_if_is_stalled()) {
        ESP_LOGW(TAG, "camera stopped delivering while held; restarting it");
        esp_err_t err = esp_video_if_restart();
        if (err == ESP_OK) {
            err = register_raw_sink();
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "camera restart failed: %s", esp_err_to_name(err));
        }
    }
    _lock_release(&s_dequeue_lock);

    /* Clears the halt a previous stop() left in place, so blocking sinks wait normally
     * again instead of failing fast. */
    video_raw_bus_resume();
#endif

    _lock_acquire(&s_dequeue_lock);
    s_p4_enc_data.running = true;
    xSemaphoreGive(s_p4_enc_data.run_semaphore);  // Signal the pump to start
    _lock_release(&s_dequeue_lock);
    ESP_LOGD(TAG, "ESP32P4 frame grabber started");

    return ESP_OK;
}

esp_err_t esp32p4_frame_grabber_stop(void)
{
    if (!s_p4_enc_data.encoder_initialized) {
        ESP_LOGE(TAG, "ESP32P4 frame grabber not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    if (!s_p4_enc_data.running) {
        ESP_LOGD(TAG, "ESP32P4 frame grabber already stopped");
        return ESP_OK;
    }

    /* Held until the pump has parked: a direct-grab snapshot that saw running == false any
     * sooner would dequeue alongside the pump's last DQBUF. */
    _lock_acquire(&s_dequeue_lock);
    s_p4_enc_data.running = false;

#if USE_ESP_VIDEO_IF
    /* Before the park wait, not after: a pump blocked inside a VIDEO_RAW_OVERFLOW_BLOCK
     * sink never parks on its own, so waiting first would mean waiting behind the very
     * sink being shut down. */
    video_raw_bus_halt();
#endif

    /* Wait for the task to park for longer that one DQBUF. Without this, stop() can return
     * while the task is still mid-DQBUF or holding a raw frame, and a caller that then releases
     * the capture buffers (the UVC re-init path does) unmaps memory still in use. */
#if USE_ESP_VIDEO_IF
    const int park_timeout_ms = CONFIG_ESP_VIDEO_IF_DQBUF_TIMEOUT_MS > 0
                                ? CONFIG_ESP_VIDEO_IF_DQBUF_TIMEOUT_MS + 500 : 1000;
#else
    const int park_timeout_ms = 1000;
#endif
    for (int waited = 0; !s_task_parked && waited < park_timeout_ms; waited += 10) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!s_task_parked) {
        /* A direct grab checks s_task_parked too, so it still cannot dequeue alongside it. */
        ESP_LOGW(TAG, "capture pump did not park within %d ms; capture buffers stay mapped",
                 park_timeout_ms);
    }
    _lock_release(&s_dequeue_lock);

#if USE_ESP_VIDEO_IF
    /* Parking the pump only guarantees no NEW frame is published. Sinks may still hold
     * buffers from before, and the caller is entitled to unmap them once this returns, so
     * every reference has to be accounted for first.
     *
     * Remembered rather than just logged: a sink still holding a frame is also a sink
     * possibly still inside its callback, and the encoder's callback writes into the
     * output pool that deinit wants to free. */
    s_drain_clean = video_raw_bus_drain();
#endif

    ESP_LOGD(TAG, "ESP32P4 frame grabber stopped");

    return ESP_OK;
}

esp_err_t esp32p4_frame_grabber_deinit(void)
{
    if (!s_p4_enc_data.encoder_initialized) {
        ESP_LOGD(TAG, "ESP32P4 frame grabber not initialized, nothing to deinitialize");
        return ESP_OK;
    }

    // Stop encoding first
    esp32p4_frame_grabber_stop();

    /* Release the encoder output pool. It is rebuilt on demand by the first frame after
     * the next start().
     *
     * Only once the drain came back clean. The encode runs on a sink task now, not on the
     * pump, so "the pump has parked" no longer implies "nobody is in the callback" - and a
     * dispatch stalled on a congested uplink can outlast the drain's bounded wait. Leaking
     * three buffers in a case the bus has already logged as an error beats freeing memory
     * a running memcpy is writing into. */
#if USE_ESP_VIDEO_IF
    if (!s_drain_clean) {
        /* One more chance before anything is freed: the stall that outlasted stop()'s bounded
         * wait has usually cleared by now. */
        s_drain_clean = video_raw_bus_drain();
    }
    if (s_drain_clean) {
        enc_pool_free();
#if UVC_REPACK_FOR_HW_ENC
        /* The YUY2 repack buffer goes with it: the repack runs in the same callback. */
        if (s_conv_buf) {
            heap_caps_free(s_conv_buf);
            s_conv_buf = NULL;
            s_conv_buf_len = 0;
        }
#endif
    } else {
        ESP_LOGW(TAG, "a sink was still holding a frame at drain; keeping the encoder pool");
    }
#endif

    // Singleton pattern: pump task remains running but paused
    ESP_LOGD(TAG, "ESP32P4 frame grabber is singleton - task remains paused until start() is called");

#if USE_ESP_VIDEO_IF
    /* esp_video_if_deinit() requeues the capture buffers and, on the next start(), frees them.
     * Both reach memory a sink that outlasted the drain may still be reading, so the interface
     * is left up instead. The next init() drains again before it re-inits. */
    if (!s_drain_clean) {
        ESP_LOGE(TAG, "a sink is still holding a camera frame; leaving the capture interface up "
                      "rather than reclaiming buffers it may be reading");
        return ESP_ERR_INVALID_STATE;
    }
    cam_release();
#endif
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/*  Snapshot interceptor API                                                  */
/* -------------------------------------------------------------------------- */

bool esp32p4_is_encoder_running(void)
{
    return s_p4_enc_data.running;
}

bool esp32p4_is_encoder_initialized(void)
{
    return s_p4_enc_data.encoder_initialized;
}

esp_err_t video_capture_request_keyframe(void)
{
#if MEDIA_STREAM_ENABLE_USB_UVC_CAM_SENSOR && CONFIG_MEDIA_STREAM_UVC_PASSTHROUGH_H264
    /* The camera encodes and owns the GOP; the HW encoder never runs, so an IDR
     * request would be accepted and silently ignored. */
    return ESP_ERR_NOT_SUPPORTED;
#else
    if (!s_p4_enc_data.encoder_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    return h264_enc_request_idr();
#endif
}

#if USE_ESP_VIDEO_IF
/* One intercept request at a time: s_snapshot and the snapshot sink describe a single
 * request, and a second one filling them in would have the first request's frame copied
 * into its buffer. A second caller waits for the first to finish. */
static _lock_t s_snapshot_lock;

static esp_err_t intercept_frame_locked(uint8_t *buf, size_t buf_size,
                                        size_t *len, uint16_t *width,
                                        uint16_t *height,
                                        uint32_t timeout_ms);

/**
 * Intercept the next raw frame from the capture pump.
 * The caller provides a pre-allocated buffer. The pump copies the next
 * raw frame into it and signals completion via a semaphore.
 *
 * @param buf[out]        Pointer to store the raw frame buffer (caller-allocated, SPIRAM)
 * @param len[out]        Pointer to store the actual frame length
 * @param width[out]      Pointer to store frame width
 * @param height[out]     Pointer to store frame height
 * @param timeout_ms      Maximum wait time in milliseconds
 * @return ESP_OK on success, ESP_ERR_TIMEOUT on timeout
 */
esp_err_t esp32p4_snapshot_intercept_frame(uint8_t *buf, size_t buf_size,
                                           size_t *len, uint16_t *width,
                                           uint16_t *height,
                                           uint32_t timeout_ms)
{
    if (!buf || !len || !width || !height || buf_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    _lock_acquire(&s_snapshot_lock);
    const esp_err_t ret = intercept_frame_locked(buf, buf_size, len, width, height, timeout_ms);
    _lock_release(&s_snapshot_lock);
    return ret;
}

static esp_err_t intercept_frame_locked(uint8_t *buf, size_t buf_size,
                                        size_t *len, uint16_t *width,
                                        uint16_t *height,
                                        uint32_t timeout_ms)
{
    if (!s_p4_enc_data.running) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Create the done semaphore if not yet created */
    if (!s_snapshot.done) {
        s_snapshot.done = xSemaphoreCreateBinary();
        if (!s_snapshot.done) {
            return ESP_ERR_NO_MEM;
        }
    }

    /* Prepare the request before the sink exists, so the callback cannot see a half-built one.
     * `requested` is raised last for the same reason. */
    s_snapshot.buffer = buf;
    s_snapshot.buffer_size = buf_size;
    s_snapshot.frame_len = 0;
    s_snapshot.copied = false;
    s_snapshot.width = 0;
    s_snapshot.height = 0;

    /* A stale give from a previous timed-out request would otherwise satisfy this one
     * instantly, handing back whatever that request had copied. */
    xSemaphoreTake(s_snapshot.done, 0);

    const esp_err_t arm_err = snapshot_sink_arm();
    if (arm_err != ESP_OK) {
        return arm_err;
    }
    s_snapshot.requested = true;

    /* Wait for the sink to copy a frame */
    const bool copied = (xSemaphoreTake(s_snapshot.done, pdMS_TO_TICKS(timeout_ms)) == pdTRUE);

    /* Clear the flag before tearing the sink down, so a frame already in the callback is a
     * no-op rather than a second copy into a buffer the caller is about to be handed. */
    s_snapshot.requested = false;
    snapshot_sink_disarm();

    if (!copied) {
        ESP_LOGE(TAG, "Snapshot intercept timed out");
        return ESP_ERR_TIMEOUT;
    }
    if (!s_snapshot.copied) {
        ESP_LOGE(TAG, "Snapshot: a %zu byte frame does not fit the %zu byte buffer",
                 s_snapshot.frame_len, buf_size);
        return ESP_ERR_INVALID_SIZE;
    }

    *len = s_snapshot.frame_len;
    *width = s_snapshot.width;
    *height = s_snapshot.height;

    return ESP_OK;
}

/* Copy the next camera frame out whole. A frame larger than the buffer fails the
 * grab rather than being cut short: the JPEG encoder reads width x height from it. */
static esp_err_t copy_one_raw_frame(uint8_t *buf, size_t buf_size, size_t *len,
                                    uint16_t *width, uint16_t *height)
{
    video_fb_t *raw_frame = esp_video_if_get_frame();
    if (!raw_frame) {
        ESP_LOGE(TAG, "Failed to get raw frame for snapshot");
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t ret = ESP_OK;
    if (raw_frame->len > buf_size) {
        ESP_LOGE(TAG, "Snapshot: a %zu byte frame does not fit the %zu byte buffer",
                 raw_frame->len, buf_size);
        ret = ESP_ERR_INVALID_SIZE;
    } else {
        memcpy(buf, raw_frame->buf, raw_frame->len);
        video_resolution_t resolution = {0};
        esp_video_if_get_resolution(&resolution);
        *len = raw_frame->len;
        *width = resolution.width;
        *height = resolution.height;
    }

    esp_video_if_release_frame(raw_frame);
    return ret;
}

/* Whether a direct grab may dequeue. With s_dequeue_lock held. A pump that did not park on
 * the last stop() may still be dequeuing, so it counts as running. */
static bool pump_idle_locked(void)
{
    return !s_p4_enc_data.running && s_task_parked;
}

/* The grab itself. The caller holds the camera and s_dequeue_lock, and has checked
 * pump_idle_locked(). */
static esp_err_t direct_grab_locked(uint8_t *buf, size_t buf_size, size_t *len,
                                    uint16_t *width, uint16_t *height)
{
    /* Discard initial frames after STREAMON to let sensor/ISP settle
     * (exposure, white balance). Without this the first frame is often
     * noisy and produces an abnormally large JPEG. */
    const int warmup_frames = 5;
    for (int i = 0; i < warmup_frames; i++) {
        video_fb_t *discard = esp_video_if_get_frame();
        if (discard) {
            esp_video_if_release_frame(discard);
        }
    }
    ESP_LOGD(TAG, "Discarded %d warmup frames", warmup_frames);

    return copy_one_raw_frame(buf, buf_size, len, width, height);
}

/**
 * Directly grab a raw frame from the camera when the capture pump is NOT running.
 *
 * The camera is held for the duration of the grab and released afterwards. A live stream
 * that starts meanwhile waits for the grab to finish before its pump runs, and
 * esp_video_if's start/stop count keeps the camera on for it; this grab only gives back
 * its own hold.
 *
 * @param buf[out]        Pre-allocated buffer for the raw frame
 * @param buf_size        Size of the buffer
 * @param len[out]        Actual frame length
 * @param width[out]      Frame width
 * @param height[out]     Frame height
 * @param timeout_ms      Maximum wait time
 * @return ESP_OK on success, ESP_ERR_INVALID_SIZE when the frame is larger than the buffer,
 *         ESP_ERR_INVALID_STATE when the pump is running (use esp32p4_snapshot_intercept_frame())
 */
esp_err_t esp32p4_snapshot_direct_grab(uint8_t *buf, size_t buf_size,
                                       size_t *len, uint16_t *width,
                                       uint16_t *height,
                                       uint32_t timeout_ms)
{
    if (!buf || !len || !width || !height || buf_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    /* The caller chose this path before taking the lock; a session may have started since.
     * Checked before the camera comes up, so a running session costs no bring-up. */
    _lock_acquire(&s_dequeue_lock);
    const bool idle = pump_idle_locked();
    _lock_release(&s_dequeue_lock);
    if (!idle) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Brought up outside s_dequeue_lock: a cold bring-up can take seconds (a UVC camera
     * waits for enumeration), and a session starting meanwhile must not wait behind it. */
    if (!s_p4_enc_data.encoder_initialized) {
        init_chip();
        init_clock_once();
    }
    /* Brings the camera up, or joins a stream another consumer already started. */
    esp_err_t ret = esp_video_if_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to init video interface for snapshot: %s", esp_err_to_name(ret));
        return ret;
    }

    /* A session that started while the camera came up joined the same stream, and its
     * pump now owns the dequeue. */
    _lock_acquire(&s_dequeue_lock);
    ret = pump_idle_locked() ? direct_grab_locked(buf, buf_size, len, width, height)
                             : ESP_ERR_INVALID_STATE;
    _lock_release(&s_dequeue_lock);

    /* Give the camera back; it stops only when no other consumer holds it. */
    esp_video_if_stop();

    return ret;
}
#endif /* USE_ESP_VIDEO_IF */

#endif
