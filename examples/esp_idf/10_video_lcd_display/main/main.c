/*
 * SPDX-FileCopyrightText: 2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "esp_err.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_video_init.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_private/esp_cache_private.h"
#include "esp_timer.h"
#include "driver/ppa.h"
#include "app_video.h"

#include <string.h>
#include <inttypes.h>

#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"

#include "bsp/display.h"
#include "bsp/esp-bsp.h"

#include "lvgl.h"
#include "lv_demos.h"

#include "driver/ledc.h"

#define BACKLIGHT_USE_LEDC        (1)
#define BACKLIGHT_LEDC_GPIO      (GPIO_NUM_30)
#define BACKLIGHT_LEDC_CHANNEL   (LEDC_CHANNEL_1)
#define BACKLIGHT_LEDC_TIMER     (LEDC_TIMER_0)
#define BACKLIGHT_LEDC_FREQ_HZ   (5000)
#define BACKLIGHT_LEDC_RES       (LEDC_TIMER_10_BIT)

#define ALIGN_UP(num, align) (((num) + ((align) - 1)) & ~((align) - 1))

// Camera source is fixed at build time by the sdkconfig defaults:
//   idf.py build
//       -> MIPI CSI camera (OV5647), the original example
//   idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.p4_wifi6_db_uvc" build
//       -> USB UVC camera only (ESP32-P4-WIFI6-DB + 8-DSI-TOUCH-A LCD). CSI stays compiled in (the BSP
//          needs its types) but is never initialized, so there is no switching between the two.
// Delete sdkconfig before changing between them, or the old values stay in effect.
#if CONFIG_ESP_VIDEO_ENABLE_USB_UVC_VIDEO_DEVICE
// USB UVC camera (e.g. NOVOMAX NC-150, YUY2 only): PPA converts YUYV -> RGB565, scales the frame
// to fit the panel keeping its aspect ratio and centers it.
#define APP_CAM_DEV_NAME        ESP_VIDEO_USB_UVC_DEVICE_NAME(0)
#define APP_CAM_PIXEL_FORMAT    V4L2_PIX_FMT_YUYV
// PPA rotation is counter-clockwise. _90 turns the landscape camera image 90 degrees to the left so
// it fills the portrait panel (view with the board turned sideways); _270 turns it to the right;
// _0 keeps it upright on the portrait panel as a smaller image.
#define UVC_PPA_ROTATE_ANGLE    PPA_SRM_ROTATION_ANGLE_90
#else
#define APP_CAM_DEV_NAME        ESP_VIDEO_MIPI_CSI_DEVICE_NAME
#define APP_CAM_PIXEL_FORMAT    APP_VIDEO_FMT
#endif

static void camera_video_frame_operation(
    uint8_t *camera_buf,
    uint8_t camera_buf_index,
    uint32_t camera_buf_hes,
    uint32_t camera_buf_ves,
    size_t camera_buf_len,
    void *user_data);

static const char *TAG = "app_main";

static ppa_client_handle_t ppa_srm_handle = NULL;
static size_t data_cache_line_size = 0;

i2c_master_bus_handle_t i2c_bus_;

static bool dummy_draw_enabled = true;
static bool dummy_mode_delay_flag = false;

static void calc_ppa_input_offset(uint32_t src_w, uint32_t src_h,
                                  uint32_t dst_w, uint32_t dst_h,
                                  uint32_t *offset_x, uint32_t *offset_y)
{
    *offset_x = (src_w > dst_w) ? (src_w - dst_w) / 2 : 0;
    *offset_y = (src_h > dst_h) ? (src_h - dst_h) / 2 : 0;

    if ((*offset_x + dst_w) > src_w)
    {
        *offset_x = 0;
    }
    if ((*offset_y + dst_h) > src_h)
    {
        *offset_y = 0;
    }
}

#if 1//BACKLIGHT_USE_LEDC
static esp_err_t backlight_ledc_init(void)
{
    const ledc_timer_config_t timer_cfg = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = BACKLIGHT_LEDC_RES,
        .timer_num = BACKLIGHT_LEDC_TIMER,
        .freq_hz = BACKLIGHT_LEDC_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer_cfg), "backlight", "LEDC timer init failed");

    const ledc_channel_config_t channel_cfg = {
        .gpio_num = BACKLIGHT_LEDC_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = BACKLIGHT_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = BACKLIGHT_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    return ledc_channel_config(&channel_cfg);
}

static esp_err_t backlight_ledc_set(int brightness_percent)
{
    if (brightness_percent < 0) {
        brightness_percent = 0;
    } else if (brightness_percent > 100) {
        brightness_percent = 100;
    }

    const uint32_t duty = ((1U << 10) - 1U) * (uint32_t)brightness_percent / 100U;
    ESP_RETURN_ON_ERROR(ledc_set_duty(LEDC_LOW_SPEED_MODE, BACKLIGHT_LEDC_CHANNEL, duty),
                        "backlight", "LEDC duty set failed");
    return ledc_update_duty(LEDC_LOW_SPEED_MODE, BACKLIGHT_LEDC_CHANNEL);
}
#endif

void app_main(void)
{
    bsp_display_start();
    backlight_ledc_init();
    backlight_ledc_set(100);
    // bsp_display_backlight_on();

    ESP_ERROR_CHECK(bsp_display_set_dummy_draw(dummy_draw_enabled));

    ppa_client_config_t ppa_srm_config = {
        .oper_type = PPA_OPERATION_SRM,
    };
    ESP_ERROR_CHECK(ppa_register_client(&ppa_srm_config, &ppa_srm_handle));

    ESP_ERROR_CHECK(esp_cache_get_alignment(MALLOC_CAP_SPIRAM, &data_cache_line_size));

    i2c_bus_ = bsp_i2c_get_handle();

    esp_err_t ret = app_video_main(i2c_bus_);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "video main init failed with err=0x%x", ret);
        return;
    }

    int video_cam_fd0 = app_video_open(APP_CAM_DEV_NAME, APP_CAM_PIXEL_FORMAT);
    if (video_cam_fd0 < 0)
    {
        ESP_LOGE(TAG, "video cam open failed");
        return;
    }

    ESP_LOGI(TAG, "Using user defined buffer");
    void *camera_buf[2];
    for (int i = 0; i < 2; i++)
    {
        camera_buf[i] = heap_caps_aligned_calloc(
            data_cache_line_size,
            1,
            app_video_get_buf_size(),
            MALLOC_CAP_SPIRAM);
    }
    ESP_ERROR_CHECK(app_video_set_bufs(video_cam_fd0, 2, (void *)camera_buf));

    ESP_ERROR_CHECK(app_video_register_frame_operation_cb(camera_video_frame_operation));

    ESP_ERROR_CHECK(app_video_stream_task_start(video_cam_fd0, 0, NULL));

}

#if CONFIG_ESP_VIDEO_ENABLE_USB_UVC_VIDEO_DEVICE
static void uvc_frame_to_display(uint8_t *camera_buf, uint32_t cam_w, uint32_t cam_h,
                                 uint32_t display_width, uint32_t display_height)
{
    const bool rotated = (UVC_PPA_ROTATE_ANGLE == PPA_SRM_ROTATION_ANGLE_90 ||
                          UVC_PPA_ROTATE_ANGLE == PPA_SRM_ROTATION_ANGLE_270);
    // Source size as it lands on the panel (after rotation).
    const uint32_t src_w = rotated ? cam_h : cam_w;
    const uint32_t src_h = rotated ? cam_w : cam_h;

    // Fit inside the panel keeping the aspect ratio. Round the scale down to 1/16 steps (the PPA
    // scale fraction granularity) so the output never exceeds the panel.
    float scale = (float)display_width / (float)src_w;
    if ((float)display_height / (float)src_h < scale) {
        scale = (float)display_height / (float)src_h;
    }
    scale = (float)((int)(scale * 16.0f)) / 16.0f;
    if (scale < 1.0f / 16.0f) {
        scale = 1.0f / 16.0f;
    }

    const uint32_t out_w = (uint32_t)(src_w * scale);
    const uint32_t out_h = (uint32_t)(src_h * scale);
    const uint32_t out_x = (display_width - out_w) / 2;
    const uint32_t out_y = (display_height - out_h) / 2;

    void *frame_buffer = bsp_display_get_free_frame_buffer();
    if (frame_buffer == NULL) {
        ESP_LOGW(TAG, "No free display framebuffer available");
        return;
    }

    const size_t frame_buffer_size = (size_t)display_width * display_height * 2; // RGB565
    if (out_w != display_width || out_h != display_height) {
        memset(frame_buffer, 0, frame_buffer_size); // black bars around the image
    }

    ppa_srm_oper_config_t srm_config = {
        .in.buffer = camera_buf,
        .in.pic_w = cam_w,
        .in.pic_h = cam_h,
        .in.block_w = cam_w,
        .in.block_h = cam_h,
        .in.block_offset_x = 0,
        .in.block_offset_y = 0,
        .in.srm_cm = PPA_SRM_COLOR_MODE_YUV422_YUYV,
        .in.yuv_range = PPA_COLOR_RANGE_LIMIT,
        .in.yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601,

        .out.buffer = frame_buffer,
        .out.buffer_size = ALIGN_UP(frame_buffer_size, data_cache_line_size),
        .out.pic_w = display_width,
        .out.pic_h = display_height,
        .out.block_offset_x = out_x,
        .out.block_offset_y = out_y,
        .out.srm_cm = PPA_SRM_COLOR_MODE_RGB565,

        .rotation_angle = UVC_PPA_ROTATE_ANGLE,
        .scale_x = scale,
        .scale_y = scale,
        .mirror_x = 0,
        .mirror_y = 0,
        .rgb_swap = 0,
        .byte_swap = 0,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };

    esp_err_t ret = ppa_do_scale_rotate_mirror(ppa_srm_handle, &srm_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "PPA SRM failed: %s", esp_err_to_name(ret));
        return;
    }

    static bool logged_once = false;
    if (!logged_once) {
        logged_once = true;
        ESP_LOGI(TAG, "UVC %" PRIu32 "x%" PRIu32 " YUYV -> %" PRIu32 "x%" PRIu32 " at (%" PRIu32 ",%" PRIu32 "), scale %.4f",
                 cam_w, cam_h, out_w, out_h, out_x, out_y, scale);
    }

    if (dummy_draw_enabled && !dummy_mode_delay_flag) {
        ret = bsp_display_flush_frame_buffer(frame_buffer);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Display framebuffer flush failed: %s", esp_err_to_name(ret));
        }
    }
}
#endif

static void camera_video_frame_operation(
    uint8_t *camera_buf,
    uint8_t camera_buf_index,
    uint32_t camera_buf_hes,
    uint32_t camera_buf_ves,
    size_t camera_buf_len,
    void *user_data)
{

    (void)camera_buf_index;
    (void)camera_buf_len;
    (void)user_data;

    if (!dummy_draw_enabled || dummy_mode_delay_flag)
    {
        return;
    }

    const uint32_t display_width = BSP_LCD_H_RES;
    const uint32_t display_height = BSP_LCD_V_RES;

    {   // Log the real frame rate once per second (the camera's advertised rate can be higher).
        static int64_t fps_window_start_us = 0;
        static int fps_frames = 0;
        const int64_t now_us = esp_timer_get_time();
        if (fps_window_start_us == 0) {
            fps_window_start_us = now_us;
        }
        fps_frames++;
        if (now_us - fps_window_start_us >= 1000000) {
            ESP_LOGI(TAG, "Camera FPS: %.1f", fps_frames * 1000000.0f / (float)(now_us - fps_window_start_us));
            fps_frames = 0;
            fps_window_start_us = now_us;
        }
    }

#if CONFIG_ESP_VIDEO_ENABLE_USB_UVC_VIDEO_DEVICE
    uvc_frame_to_display(camera_buf, camera_buf_hes, camera_buf_ves, display_width, display_height);
    return;
#endif

    if (display_height == 0)
    {
        ESP_LOGE(TAG, "Display height is zero!");
        return;
    }

    uint32_t in_offset_x = 0;
    uint32_t in_offset_y = 0;
    calc_ppa_input_offset(camera_buf_hes, camera_buf_ves,
                          display_width, display_height,
                          &in_offset_x, &in_offset_y);

    uint32_t in_block_w = (camera_buf_hes > display_width) ? display_width : camera_buf_hes;
    uint32_t in_block_h = (camera_buf_ves > display_height) ? display_height : camera_buf_ves;

    void *frame_buffer = bsp_display_get_free_frame_buffer();
    if (frame_buffer == NULL)
    {
        ESP_LOGW(TAG, "No free display framebuffer available");
        return;
    }

    const size_t color_bytes = APP_VIDEO_FMT == APP_VIDEO_FMT_RGB565 ? 2 : 3;
    const size_t frame_buffer_size = (size_t)display_width * display_height * color_bytes;

    // The camera can be shorter than the display. Clear the complete target so
    // pixels outside the camera image are deterministic before submission.
    if (in_block_w != display_width || in_block_h != display_height)
    {
        memset(frame_buffer, 0, frame_buffer_size);
    }

    ppa_srm_oper_config_t srm_config = {
        .in.buffer = camera_buf,
        .in.pic_w = camera_buf_hes,
        .in.pic_h = camera_buf_ves,
        .in.block_w = in_block_w,
        .in.block_h = in_block_h,
        .in.block_offset_x = in_offset_x,
        .in.block_offset_y = in_offset_y,
        .in.srm_cm = APP_VIDEO_FMT == APP_VIDEO_FMT_RGB565 ? PPA_SRM_COLOR_MODE_RGB565 : PPA_SRM_COLOR_MODE_RGB888,

        .out.buffer = frame_buffer,
        .out.buffer_size = ALIGN_UP(frame_buffer_size, data_cache_line_size),
        .out.pic_w = display_width,
        .out.pic_h = display_height,
        .out.block_offset_x = 0,
        .out.block_offset_y = 0,
        .out.srm_cm = APP_VIDEO_FMT == APP_VIDEO_FMT_RGB565 ? PPA_SRM_COLOR_MODE_RGB565 : PPA_SRM_COLOR_MODE_RGB888,

        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x = 1,
        .scale_y = 1,
        .mirror_x = 0,
        .mirror_y = 0,
        .rgb_swap = 0,
        .byte_swap = 0,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };

    esp_err_t ret = ppa_do_scale_rotate_mirror(ppa_srm_handle, &srm_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "PPA SRM failed: %d", ret);
        return;
    }

    if (dummy_draw_enabled && !dummy_mode_delay_flag)
    {
        ret = bsp_display_flush_frame_buffer(frame_buffer);

        if (ret != ESP_OK)
        {
            ESP_LOGE(TAG, "Display framebuffer flush failed: %s", esp_err_to_name(ret));
        }
    }
}
