/*
 * SPDX-FileCopyrightText: 2023-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "Camera.hpp"
#include "lvgl.h"
#include "esp_brookesia.hpp"

#include "bsp/touch.h"
#include "esp_lib_utils.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "esp_cache.h"
#include "driver/jpeg_decode.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "linux/videodev2.h"
#include "dl_image_define.hpp"
#include "human_face_detect.hpp"
#include "pedestrian_detect.hpp"
#include "coco_detect.hpp"

#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <errno.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <cmath>
#include <sys/ioctl.h>
#include <unistd.h>

#if CONFIG_ESP_VIDEO_ENABLE_USB_UVC_VIDEO_DEVICE
#include "usb/usb_host.h"

// Run the USB OTG port as a Full/Low-Speed only host. A Full-Speed camera (e.g. ESP32-USB-720) behind a
// High-Speed hub needs the hub's transaction translator (split transactions), which the USB Host Library
// does not support yet ("transaction translator (TT) is not supported"); with a Full-Speed root port the hub
// runs at Full Speed too and no TT is needed. High-Speed cameras are then limited to Full Speed (12 Mbit/s).
#ifndef CAMERA_USB_FSLS_ONLY
#define CAMERA_USB_FSLS_ONLY 1
#endif

// esp_video's ESP_VIDEO_USB_UVC_DEVICE_NAME() declares this array inside a statement expression, which
// inside a C++ namespace would name a namespaced (mangled) symbol. Declare it once here with C linkage.
extern "C" const char *esp_video_usb_uvc_device_name[];
#define CAMERA_UVC_DEVICE_NAME (esp_video_usb_uvc_device_name[0])
#endif

#ifdef ESP_UTILS_LOG_TAG
#undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:Camera"

LV_IMG_DECLARE(img_app_camera);
LV_FONT_DECLARE(lv_font_montserrat_30);

#define ALIGN_UP(num, align) (((num) + ((align) - 1)) & ~((align) - 1))

// RGB565 colors used for the detection overlay
#define DETECT_COLOR_BOX        0xF800  // red
#define DETECT_COLOR_KEYPOINT   0x07E0  // green
#define DETECT_COLOR_FACE_TAG   0x07FF  // cyan
#define DETECT_COLOR_PED_TAG    0xFFE0  // yellow
#define DETECT_COLOR_OBJECT     0xFD20  // orange, boxes and tag for COCO objects

// COCO 80 class names in the standard order (same index as the YOLO11n model's category)
static const char *const COCO_CLASS_NAMES[80] = {
    "person", "bicycle", "car", "motorcycle", "airplane", "bus", "train", "truck", "boat", "traffic light",
    "fire hydrant", "stop sign", "parking meter", "bench", "bird", "cat", "dog", "horse", "sheep", "cow",
    "elephant", "bear", "zebra", "giraffe", "backpack", "umbrella", "handbag", "tie", "suitcase", "frisbee",
    "skis", "snowboard", "sports ball", "kite", "baseball bat", "baseball glove", "skateboard", "surfboard", "tennis racket", "bottle",
    "wine glass", "cup", "fork", "knife", "spoon", "bowl", "banana", "apple", "sandwich", "orange",
    "broccoli", "carrot", "hot dog", "pizza", "donut", "cake", "chair", "couch", "potted plant", "bed",
    "dining table", "toilet", "tv", "laptop", "mouse", "remote", "keyboard", "cell phone", "microwave", "oven",
    "toaster", "sink", "refrigerator", "book", "clock", "vase", "scissors", "teddy bear", "hair drier", "toothbrush",
};
#define DETECT_TAG_SIZE         24

// Holding the preview still this long saves a screenshot to the SD card
#ifndef LABEL_ROTATE_CW
#define LABEL_ROTATE_CW 0   // 0: text runs upward (counter-clockwise), 1: runs downward (clockwise)
#endif

#define LONG_PRESS_US           (1000 * 1000)

// Rotation applied to the detector input. PPA's 90 is counter-clockwise and 270 is clockwise.
// Only 90 and 270 are supported, because the coordinate mapping in detectTask() assumes a 90-degree turn.
#ifndef DETECT_PPA_ROTATE_ANGLE
#define DETECT_PPA_ROTATE_ANGLE PPA_SRM_ROTATION_ANGLE_270
#endif

#if CONFIG_BSP_LCD_COLOR_FORMAT_RGB565
#define CAMERA_VIDEO_FMT V4L2_PIX_FMT_RGB565
#define CAMERA_PPA_COLOR_MODE PPA_SRM_COLOR_MODE_RGB565
#define CAMERA_BYTES_PER_PIXEL 2
#elif CONFIG_BSP_LCD_COLOR_FORMAT_RGB888
#define CAMERA_VIDEO_FMT V4L2_PIX_FMT_RGB24
#define CAMERA_PPA_COLOR_MODE PPA_SRM_COLOR_MODE_RGB888
#define CAMERA_BYTES_PER_PIXEL 3
#else
#error "Unsupported BSP LCD color format"
#endif

// The OV5647 800x1280 sensor mode squeezes an off-center 2110x1448 window into a portrait frame, so on a
// portrait LCD the preview looks shifted and distorted. Prefer a landscape sensor mode (undistorted, centered)
// and let PPA crop + rotate it to the panel orientation instead.
#ifdef CONFIG_CAMERA_OV5647_MIPI_RAW10_1280X960_BINNING_45FPS
#define CAMERA_PREFERRED_CAPTURE_WIDTH  1280
#define CAMERA_PREFERRED_CAPTURE_HEIGHT 960
#else
#define CAMERA_PREFERRED_CAPTURE_WIDTH  BSP_LCD_H_RES
#define CAMERA_PREFERRED_CAPTURE_HEIGHT BSP_LCD_V_RES
#endif

// PPA rotation (counter-clockwise) and mirroring applied when the capture orientation differs from the panel's.
// Adjust these if the preview appears rotated the wrong way or mirrored.
#ifndef CAMERA_PPA_ROTATE_ANGLE
#define CAMERA_PPA_ROTATE_ANGLE PPA_SRM_ROTATION_ANGLE_90
#endif
#ifndef CAMERA_PPA_MIRROR_X
#define CAMERA_PPA_MIRROR_X 0
#endif
#ifndef CAMERA_PPA_MIRROR_Y
#define CAMERA_PPA_MIRROR_Y 0
#endif

// Fine tuning for lens/sensor misalignment (e.g. wide-angle modules whose optical axis is off-center).
// The shift is in source-frame pixels (before rotation) and moves the crop window; the zoom (>= 1.0)
// shrinks the crop window around its center so there is room to shift along both axes.
#ifndef CAMERA_CROP_ZOOM
#define CAMERA_CROP_ZOOM 1.0f
#endif
#ifndef CAMERA_CROP_SHIFT_X
#define CAMERA_CROP_SHIFT_X 100
#endif
#ifndef CAMERA_CROP_SHIFT_Y
#define CAMERA_CROP_SHIFT_Y 0
#endif

#ifdef CONFIG_CAMERA_OV5647_MIPI_RAW8_800x1280_50FPS
#define CAMERA_FALLBACK_CAPTURE_WIDTH  800
#define CAMERA_FALLBACK_CAPTURE_HEIGHT 1280
#else
#define CAMERA_FALLBACK_CAPTURE_WIDTH  BSP_LCD_H_RES
#define CAMERA_FALLBACK_CAPTURE_HEIGHT BSP_LCD_V_RES
#endif

namespace esp_brookesia::apps
{
    struct CoverCropConfig {
        uint32_t offset_x;
        uint32_t offset_y;
        uint32_t width;
        uint32_t height;
        float scale_x;
        float scale_y;
    };

    // Apply CAMERA_CROP_ZOOM / CAMERA_CROP_SHIFT_* to a centered cover crop, keeping the window inside the frame.
    static void applyCropAdjust(CoverCropConfig &crop, uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h)
    {
        if (CAMERA_CROP_ZOOM <= 1.0f && CAMERA_CROP_SHIFT_X == 0 && CAMERA_CROP_SHIFT_Y == 0) {
            return;
        }

        const float zoom = CAMERA_CROP_ZOOM > 1.0f ? CAMERA_CROP_ZOOM : 1.0f;
        const uint32_t new_w = std::max<uint32_t>(static_cast<uint32_t>(crop.width / zoom), 1);
        const uint32_t new_h = std::max<uint32_t>(static_cast<uint32_t>(crop.height / zoom), 1);
        int32_t x = static_cast<int32_t>(crop.offset_x) + static_cast<int32_t>((crop.width - new_w) / 2) + CAMERA_CROP_SHIFT_X;
        int32_t y = static_cast<int32_t>(crop.offset_y) + static_cast<int32_t>((crop.height - new_h) / 2) + CAMERA_CROP_SHIFT_Y;
        x = std::clamp<int32_t>(x, 0, static_cast<int32_t>(src_w - new_w));
        y = std::clamp<int32_t>(y, 0, static_cast<int32_t>(src_h - new_h));

        crop.offset_x = x;
        crop.offset_y = y;
        crop.width = new_w;
        crop.height = new_h;
        crop.scale_x = static_cast<float>(dst_w) / static_cast<float>(new_w);
        crop.scale_y = static_cast<float>(dst_h) / static_cast<float>(new_h);
    }

    static CoverCropConfig computeCoverCrop(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h)
    {
        CoverCropConfig crop = {
            .offset_x = 0,
            .offset_y = 0,
            .width = src_w,
            .height = src_h,
            .scale_x = 1.0f,
            .scale_y = 1.0f,
        };

        if (src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0) {
            crop.width = crop.width ? crop.width : 1;
            crop.height = crop.height ? crop.height : 1;
            return crop;
        }

        if (static_cast<uint64_t>(src_w) * dst_h > static_cast<uint64_t>(src_h) * dst_w) {
            crop.width = static_cast<uint32_t>((static_cast<uint64_t>(src_h) * dst_w) / dst_h);
            crop.height = src_h;
        } else {
            crop.width = src_w;
            crop.height = static_cast<uint32_t>((static_cast<uint64_t>(src_w) * dst_h) / dst_w);
        }

        crop.width = crop.width ? crop.width : 1;
        crop.height = crop.height ? crop.height : 1;
        crop.offset_x = (src_w - crop.width) / 2;
        crop.offset_y = (src_h - crop.height) / 2;
        crop.scale_x = static_cast<float>(dst_w) / static_cast<float>(crop.width);
        crop.scale_y = static_cast<float>(dst_h) / static_cast<float>(crop.height);

        return crop;
    }

    // PPA scales in 1/16 steps and truncates the factor, so a cover scale like 800/720 = 1.111 becomes 1.0625
    // and leaves part of the panel unwritten. Round the scale up to the next 1/16 instead and shrink the crop
    // window (around its center) to what that scale maps onto the panel. At most a line or two stays unwritten.
    static void quantizeCropScale(CoverCropConfig &crop, uint32_t dst_w, uint32_t dst_h)
    {
        const float need = std::max(crop.scale_x, crop.scale_y);
        const float scale = std::ceil(need * 16.0f - 0.001f) / 16.0f;
        const uint32_t new_w = std::min<uint32_t>(crop.width, std::max<uint32_t>(static_cast<uint32_t>(dst_w / scale), 1));
        const uint32_t new_h = std::min<uint32_t>(crop.height, std::max<uint32_t>(static_cast<uint32_t>(dst_h / scale), 1));
        crop.offset_x += (crop.width - new_w) / 2;
        crop.offset_y += (crop.height - new_h) / 2;
        crop.width = new_w;
        crop.height = new_h;
        crop.scale_x = scale;
        crop.scale_y = scale;
    }

    // Draw helpers for the RGB565 LCD frame. They take the frame size explicitly, so the overlay follows the panel.
    static inline void putPixel(uint16_t *buf, int w, int h, int x, int y, uint16_t color)
    {
        if (x >= 0 && x < w && y >= 0 && y < h) {
            buf[y * w + x] = color;
        }
    }

    static void drawBox(uint16_t *buf, int w, int h, int x1, int y1, int x2, int y2, uint16_t color, int thickness)
    {
        for (int t = 0; t < thickness; ++t) {
            for (int x = x1; x <= x2; ++x) {
                putPixel(buf, w, h, x, y1 + t, color);
                putPixel(buf, w, h, x, y2 - t, color);
            }
            for (int y = y1; y <= y2; ++y) {
                putPixel(buf, w, h, x1 + t, y, color);
                putPixel(buf, w, h, x2 - t, y, color);
            }
        }
    }

    static void fillSquare(uint16_t *buf, int w, int h, int x, int y, int size, uint16_t color)
    {
        for (int dy = 0; dy < size; ++dy) {
            for (int dx = 0; dx < size; ++dx) {
                putPixel(buf, w, h, x + dx, y + dy, color);
            }
        }
    }

    static void fillDot(uint16_t *buf, int w, int h, int cx, int cy, int radius, uint16_t color)
    {
        for (int dy = -radius; dy <= radius; ++dy) {
            for (int dx = -radius; dx <= radius; ++dx) {
                putPixel(buf, w, h, cx + dx, cy + dy, color);
            }
        }
    }

    // Draw a label next to a box, rotated 90 degrees so it reads with the portrait screen.
    // The label sits on the left side of the box (right side if there is no room), starting at the box bottom.
    // White text on a black box, alpha blended from the 4 bpp montserrat_30 glyphs.
    static void drawLabel(uint16_t *buf, int w, int h, int bx1, int by1, int bx2, int by2, const char *text)
    {
        (void)by1;
        const lv_font_t *font = &lv_font_montserrat_30;
        const int label_h = font->line_height + 2;   // screen width of the rotated label

        // Text length in pixels, which is the screen height of the rotated label
        int label_w = 4;
        for (const char *p = text; *p; ++p) {
            lv_font_glyph_dsc_t g = {};
            if (lv_font_get_glyph_dsc(font, &g, static_cast<uint8_t>(*p), 0)) {
                label_w += g.adv_w;
            }
        }

        int lx0 = bx1 - label_h - 2;
        if (lx0 < 0) {
            lx0 = bx2 + 2;
        }
        int ly0 = by2 - label_w;
        lx0 = std::clamp(lx0, 0, std::max(0, w - label_h));
        ly0 = std::clamp(ly0, 0, std::max(0, h - label_w));

        // Label-local coordinates: lx runs along the text, ly is across it. Map them to the screen.
        auto toScreen = [lx0, ly0, label_w, label_h](int lx, int ly, int &sx, int &sy) {
#if LABEL_ROTATE_CW
            sx = lx0 + (label_h - 1 - ly);
            sy = ly0 + lx;
#else
            sx = lx0 + ly;
            sy = ly0 + (label_w - 1 - lx);
#endif
        };

        // Black background
        for (int lx = 0; lx < label_w; ++lx) {
            for (int ly = 0; ly < label_h; ++ly) {
                int sx, sy;
                toScreen(lx, ly, sx, sy);
                putPixel(buf, w, h, sx, sy, 0x0000);
            }
        }

        int pen_x = 2;
        const int top = font->line_height - font->base_line;   // glyph top relative to the label top, before ofs_y
        for (const char *p = text; *p; ++p) {
            lv_font_glyph_dsc_t g = {};
            if (!lv_font_get_glyph_dsc(font, &g, static_cast<uint8_t>(*p), 0)) {
                continue;
            }

            // Ask for the raw font bitmap (packed A4 as stored in the font). The normal path would expand it
            // to A8 in a draw buffer. lv_font_get_glyph_bitmap() resets req_raw_bitmap, so call the font directly.
            g.req_raw_bitmap = 1;
            const uint8_t *bmp = static_cast<const uint8_t *>(font->get_glyph_bitmap(&g, nullptr));
            if (bmp == nullptr || g.format != LV_FONT_GLYPH_FORMAT_A4) {
                pen_x += g.adv_w;
                continue;
            }

            // With stride 0 the pixels run on across lines (no byte padding per line), so the index is y * box_w + x.
            // With a stride, each line starts at stride bytes.
            for (int gy = 0; gy < g.box_h; ++gy) {
                for (int gx = 0; gx < g.box_w; ++gx) {
                    const int n = g.stride ? gy * g.stride * 2 + gx : gy * g.box_w + gx;
                    const uint8_t byte = bmp[n >> 1];
                    const uint8_t nibble = (n & 1) ? (byte & 0x0F) : (byte >> 4);
                    if (nibble == 0) {
                        continue;
                    }
                    const int lx = pen_x + g.ofs_x + gx;
                    const int ly = top - (g.ofs_y + g.box_h) + gy;
                    if (lx < 0 || lx >= label_w || ly < 0 || ly >= label_h) {
                        continue;
                    }
                    int sx, sy;
                    toScreen(lx, ly, sx, sy);
                    if (sx < 0 || sx >= w || sy < 0 || sy >= h) {
                        continue;
                    }
                    // White over black: out = white * alpha
                    const uint32_t alpha = nibble * 255 / 15;
                    buf[sy * w + sx] = static_cast<uint16_t>(((alpha >> 3) << 11) | ((alpha >> 2) << 5) | (alpha >> 3));
                }
            }
            pen_x += g.adv_w;
        }
    }

    Camera *Camera::_instance = nullptr;

    Camera *Camera::requestInstance(bool use_status_bar, bool use_navigation_bar)
    {
        if (_instance == nullptr)
        {
            _instance = new Camera(use_status_bar, use_navigation_bar);
        }
        return _instance;
    }

    Camera::Camera(bool use_status_bar, bool use_navigation_bar) : App("Camera", &img_app_camera, true, use_status_bar, use_navigation_bar)
    {
    }

    Camera::~Camera()
    {
        close();

        if (_detect_task_handle) {
            vTaskDelete(_detect_task_handle);
            _detect_task_handle = nullptr;
        }
        if (_detect_input) {
            heap_caps_free(_detect_input);
            _detect_input = nullptr;
        }
        if (_detect_results_mutex) {
            vSemaphoreDelete(_detect_results_mutex);
            _detect_results_mutex = nullptr;
        }
    }

    bool Camera::run(void)
    {
        ESP_UTILS_LOGD("Run");

        bsp_display_lock(-1);
        lv_obj_clean(lv_scr_act());
        lv_obj_set_style_bg_color(lv_scr_act(), lv_color_black(), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(lv_scr_act(), LV_OPA_COVER, LV_PART_MAIN);
        _status_label = lv_label_create(lv_scr_act());
        lv_label_set_text(_status_label, "Camera");
        lv_obj_set_width(_status_label, BSP_LCD_H_RES);
        lv_obj_set_style_text_align(_status_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_font(_status_label, &lv_font_montserrat_30, LV_PART_MAIN);
        lv_obj_set_style_text_color(_status_label, lv_color_white(), LV_PART_MAIN);
        lv_obj_align(_status_label, LV_ALIGN_CENTER, 0, 0);
        bsp_display_unlock();

        if (!startPreview()) {
            bsp_display_lock(-1);
            if (_status_label) {
                lv_label_set_text(_status_label, "camera error");
            }
            bsp_display_unlock();
        }

        return true;
    }

    bool Camera::back(void)
    {
        ESP_UTILS_LOGD("Back");
        requestStopPreview();
        ESP_UTILS_CHECK_FALSE_RETURN(notifyCoreClosed(), false, "Notify core closed failed");
        return true;
    }

    bool Camera::close()
    {
        ESP_UTILS_LOGD("Close");
        requestStopPreview();

        bsp_display_lock(-1);
        if (_status_label) {
            lv_obj_del(_status_label);
            _status_label = nullptr;
        }
        bsp_display_unlock();
        return true;
    }

    bool Camera::init()
    {
        ESP_UTILS_LOGD("Init");
        return true;
    }

    bool Camera::deinit()
    {
        ESP_UTILS_LOGD("Deinit");
        return true;
    }

    bool Camera::pause()
    {
        ESP_UTILS_LOGD("Pause");
        requestStopPreview();
        return true;
    }

    bool Camera::resume()
    {
        ESP_UTILS_LOGD("Resume");
        return true;
    }

    bool Camera::startPreview()
    {
        if (_preview_task_handle) {
            return true;
        }

        // The detect task lives for the whole app lifetime; it only runs inference while detection is enabled.
        if (_detect_results_mutex == nullptr) {
            _detect_results_mutex = xSemaphoreCreateMutex();
            if (_detect_results_mutex == nullptr) {
                ESP_LOGE(ESP_UTILS_LOG_TAG, "Create detect mutex failed");
                return false;
            }
        }
        if (_detect_task_handle == nullptr) {
            BaseType_t detect_ret = xTaskCreatePinnedToCore(
                detectTaskEntry,
                "camera_detect",
                DETECT_TASK_STACK_SIZE,
                this,
                DETECT_TASK_PRIORITY,
                &_detect_task_handle,
                1);
            if (detect_ret != pdPASS) {
                _detect_task_handle = nullptr;
                ESP_LOGE(ESP_UTILS_LOG_TAG, "Create camera detect task failed");
                return false;
            }
        }
        _detect_running = true;

        _preview_running = true;
        BaseType_t ret = xTaskCreatePinnedToCore(
            previewTaskEntry,
            "camera_preview",
            PREVIEW_TASK_STACK_SIZE,
            this,
            PREVIEW_TASK_PRIORITY,
            &_preview_task_handle,
            0);

        if (ret != pdPASS) {
            _preview_running = false;
            _preview_task_handle = nullptr;
            ESP_LOGE(ESP_UTILS_LOG_TAG, "Create camera preview task failed");
            return false;
        }

        return true;
    }

    void Camera::requestStopPreview()
    {
        if (!_preview_task_handle) {
            stopDummyPreview();
            releaseCameraBuffers();
            return;
        }

        if (xTaskGetCurrentTaskHandle() == _preview_task_handle) {
            _preview_running = false;
            return;
        }

        _preview_running = false;
        _close_wait_task = xTaskGetCurrentTaskHandle();
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1500));
        _close_wait_task = nullptr;
    }

    esp_err_t Camera::initVideoDriver()
    {
        if (_video_driver_initialized) {
            return ESP_OK;
        }

        esp_video_init_csi_config_t csi_config[] = {
            {
                .sccb_config = {
                    .init_sccb = false,
                    .i2c_handle = bsp_i2c_get_handle(),
                    .freq = CONFIG_BSP_I2C_CLK_SPEED_HZ,
                },
                .reset_pin = GPIO_NUM_NC,
                .pwdn_pin = GPIO_NUM_NC,
            },
        };

#if CONFIG_ESP_VIDEO_ENABLE_USB_UVC_VIDEO_DEVICE
        // USB UVC camera on the USB OTG port. The app installs the USB Host Library itself (esp_video cannot pass
        // fsls_only), see CAMERA_USB_FSLS_ONLY. A missing MIPI sensor is not an error for esp_video_init, so both
        // sources can be set up together.
        static bool usb_host_installed = false;
        if (!usb_host_installed) {
            usb_host_config_t host_config = {};
            host_config.skip_phy_setup = false;
            host_config.intr_flags = ESP_INTR_FLAG_LEVEL1;
            host_config.peripheral_map = 0;
            host_config.fsls_only = CAMERA_USB_FSLS_ONLY;
            esp_err_t usb_ret = usb_host_install(&host_config);
            if (usb_ret == ESP_ERR_NOT_SUPPORTED && host_config.fsls_only) {
                ESP_LOGW(ESP_UTILS_LOG_TAG, "USB Full-Speed only mode not supported, using High-Speed");
                host_config.fsls_only = false;
                usb_ret = usb_host_install(&host_config);
            }
            ESP_RETURN_ON_ERROR(usb_ret, ESP_UTILS_LOG_TAG, "USB Host install failed");
            // The library needs its event loop running for the lifetime of the host (devices, hubs, reconnects)
            BaseType_t created = xTaskCreatePinnedToCore([](void *) {
                while (true) {
                    uint32_t event_flags = 0;
                    usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
                }
            }, "usb_lib", 4096, nullptr, 11, nullptr, tskNO_AFFINITY);
            ESP_RETURN_ON_FALSE(created == pdTRUE, ESP_ERR_NO_MEM, ESP_UTILS_LOG_TAG, "USB Host task create failed");
            usb_host_installed = true;
            ESP_LOGI(ESP_UTILS_LOG_TAG, "USB Host installed (%s)", host_config.fsls_only ? "Full-Speed only" : "High-Speed");
        }

        static const esp_video_init_usb_uvc_config_t usb_uvc_config = {
            .uvc = {
                .uvc_dev_num = 1,
                .task_stack = 4096,
                .task_priority = 10,
                .task_affinity = -1,
            },
            .usb = {
                .init_usb_host_lib = false,    // installed above
                .peripheral_map = 0,
                .task_stack = 4096,
                .task_priority = 11,
                .task_affinity = -1,
            },
        };
#endif

        esp_video_init_config_t cam_config = {
            .csi = csi_config,
#if CONFIG_ESP_VIDEO_ENABLE_USB_UVC_VIDEO_DEVICE
            .usb_uvc = &usb_uvc_config,
#endif
        };

        esp_err_t ret = esp_video_init(&cam_config);
        if (ret == ESP_OK || ret == ESP_ERR_INVALID_STATE) {
            _video_driver_initialized = true;
            return ESP_OK;
        }

        ESP_LOGE(ESP_UTILS_LOG_TAG, "esp_video_init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    // Hardware JPEG decoder for MJPEG USB cameras. Kept until the app closes, so switching sources does not
    // reallocate it; the output buffer only grows.
    esp_err_t Camera::prepareJpegDecoder(uint32_t width, uint32_t height)
    {
        if (_jpeg_decoder == nullptr) {
            jpeg_decode_engine_cfg_t engine_cfg = {};
            engine_cfg.intr_priority = 0;
            engine_cfg.timeout_ms = 100;
            ESP_RETURN_ON_ERROR(jpeg_new_decoder_engine(&engine_cfg, &_jpeg_decoder), ESP_UTILS_LOG_TAG,
                                "Create JPEG decoder failed");
        }

        // YUV420/422 JPEGs decode in 16x16 blocks, so the output can be padded up to a multiple of 16
        const size_t need = ALIGN_UP(width, 16) * ALIGN_UP(height, 16) * CAMERA_BYTES_PER_PIXEL;
        if (_jpeg_out_buffer && _jpeg_out_size >= need) {
            return ESP_OK;
        }
        if (_jpeg_out_buffer) {
            heap_caps_free(_jpeg_out_buffer);
            _jpeg_out_buffer = nullptr;
            _jpeg_out_size = 0;
        }
        jpeg_decode_memory_alloc_cfg_t mem_cfg = {};
        mem_cfg.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER;
        _jpeg_out_buffer = jpeg_alloc_decoder_mem(need, &mem_cfg, &_jpeg_out_size);
        ESP_RETURN_ON_FALSE(_jpeg_out_buffer, ESP_ERR_NO_MEM, ESP_UTILS_LOG_TAG, "Allocate JPEG output buffer failed");
        return ESP_OK;
    }

    void Camera::releaseJpegDecoder()
    {
        if (_jpeg_decoder) {
            jpeg_del_decoder_engine(_jpeg_decoder);
            _jpeg_decoder = nullptr;
        }
        if (_jpeg_out_buffer) {
            heap_caps_free(_jpeg_out_buffer);
            _jpeg_out_buffer = nullptr;
        }
        _jpeg_out_size = 0;
        _source_jpeg = false;
    }

    esp_err_t Camera::openUsbVideoDevice()
    {
#if CONFIG_ESP_VIDEO_ENABLE_USB_UVC_VIDEO_DEVICE
        // Blocks up to CONFIG_USB_UVC_INIT_TIMEOUT_MS when no USB camera is attached.
        int fd = open(CAMERA_UVC_DEVICE_NAME, O_RDONLY);
        if (fd < 0) {
            ESP_LOGI(ESP_UTILS_LOG_TAG, "No USB camera, using the MIPI camera");
            return ESP_ERR_NOT_FOUND;
        }

        struct v4l2_format format = {};
        format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(fd, VIDIOC_G_FMT, &format) != 0) {
            ESP_LOGE(ESP_UTILS_LOG_TAG, "USB camera VIDIOC_G_FMT failed");
            ::close(fd);
            return ESP_FAIL;
        }

        // UVC cameras send packed YUV422 (YUYV), which PPA converts directly, or MJPEG, which the hardware
        // JPEG decoder turns into RGB565 first. The driver accepts only a format/size pair the camera lists,
        // so pick the largest size (up to 1280x720), preferring YUYV. Log everything it offers.
        uint32_t best_w = 0;
        uint32_t best_h = 0;
        uint32_t jpeg_w = 0;
        uint32_t jpeg_h = 0;
        for (uint32_t fi = 0; fi < 16; fi++) {
            struct v4l2_fmtdesc desc = {};
            desc.index = fi;
            desc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            if (ioctl(fd, VIDIOC_ENUM_FMT, &desc) != 0) {
                break;
            }
            const uint32_t pf = desc.pixelformat;
            for (uint32_t si = 0; si < 32; si++) {
                struct v4l2_frmsizeenum size = {};
                size.index = si;
                size.pixel_format = pf;
                if (ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &size) != 0) {
                    break;
                }
                if (size.type != V4L2_FRMSIZE_TYPE_DISCRETE) {
                    continue;
                }
                const uint32_t w = size.discrete.width;
                const uint32_t h = size.discrete.height;
                ESP_LOGI(ESP_UTILS_LOG_TAG, "USB camera offers %c%c%c%c %" PRIu32 "x%" PRIu32,
                         (char)(pf & 0xFF), (char)((pf >> 8) & 0xFF), (char)((pf >> 16) & 0xFF), (char)((pf >> 24) & 0xFF), w, h);
                if (w > 1280 || h > 720) {
                    continue;
                }
                if (pf == V4L2_PIX_FMT_YUYV && w * h > best_w * best_h) {
                    best_w = w;
                    best_h = h;
                } else if (pf == V4L2_PIX_FMT_JPEG && w * h > jpeg_w * jpeg_h) {
                    jpeg_w = w;
                    jpeg_h = h;
                }
            }
        }

        const bool use_jpeg = (best_w == 0);
        if (use_jpeg) {
            best_w = jpeg_w;
            best_h = jpeg_h;
        }
        if (best_w == 0) {
            ESP_LOGW(ESP_UTILS_LOG_TAG, "USB camera offers neither YUYV nor MJPEG, using the MIPI camera");
            ::close(fd);
            return ESP_ERR_NOT_SUPPORTED;
        }
        const char *fmt_name = use_jpeg ? "MJPEG" : "YUYV";

        if (use_jpeg && prepareJpegDecoder(best_w, best_h) != ESP_OK) {
            ::close(fd);
            return ESP_ERR_NO_MEM;
        }

        memset(&format, 0, sizeof(format));
        format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        format.fmt.pix.width = best_w;
        format.fmt.pix.height = best_h;
        format.fmt.pix.pixelformat = use_jpeg ? V4L2_PIX_FMT_JPEG : V4L2_PIX_FMT_YUYV;
        if (ioctl(fd, VIDIOC_S_FMT, &format) != 0) {
            ESP_LOGW(ESP_UTILS_LOG_TAG, "USB camera %s %" PRIu32 "x%" PRIu32 " failed, using the MIPI camera", fmt_name, best_w, best_h);
            ::close(fd);
            return ESP_FAIL;
        }
        format.fmt.pix.width = best_w;
        format.fmt.pix.height = best_h;
        _source_jpeg = use_jpeg;

        _video_fd = fd;
        _source_usb = true;
        _camera_width = format.fmt.pix.width;
        _camera_height = format.fmt.pix.height;
        // YUYV: 2 bytes per pixel. MJPEG frames are far smaller; the driver sizes its buffers at 1 byte per pixel.
        _camera_buffer_size = _camera_width * _camera_height * (use_jpeg ? 1 : 2);
        ESP_LOGI(ESP_UTILS_LOG_TAG, "USB camera format: %" PRIu32 "x%" PRIu32 " %s", _camera_width, _camera_height, fmt_name);
        return ESP_OK;
#else
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }

    esp_err_t Camera::openVideoDevice()
    {
        if (_video_fd >= 0) {
            return ESP_OK;
        }

        // Prefer a USB camera when one is plugged in; otherwise use the MIPI sensor.
        if (openUsbVideoDevice() == ESP_OK) {
            return ESP_OK;
        }
        return openMipiVideoDevice();
    }

    esp_err_t Camera::openMipiVideoDevice()
    {
        _source_usb = false;
        _source_jpeg = false;

        _video_fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
        if (_video_fd < 0) {
            ESP_LOGE(ESP_UTILS_LOG_TAG, "Open %s failed", ESP_VIDEO_MIPI_CSI_DEVICE_NAME);
            return ESP_FAIL;
        }

        struct v4l2_capability capability = {};
        if (ioctl(_video_fd, VIDIOC_QUERYCAP, &capability) != 0) {
            ESP_LOGE(ESP_UTILS_LOG_TAG, "VIDIOC_QUERYCAP failed");
            ::close(_video_fd);
            _video_fd = -1;
            return ESP_FAIL;
        }

        struct v4l2_format format = {};
        auto set_capture_format = [&](uint32_t width, uint32_t height) -> bool {
            memset(&format, 0, sizeof(format));
            format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            format.fmt.pix.width = width;
            format.fmt.pix.height = height;
            format.fmt.pix.pixelformat = CAMERA_VIDEO_FMT;

            return ioctl(_video_fd, VIDIOC_S_FMT, &format) == 0;
        };

        // Prefer the panel size when the sensor supports it. Some camera modes are
        // fixed by Kconfig, so fall back to the known native capture mode and adapt
        // the preview to the LCD with PPA.
        if (!set_capture_format(CAMERA_PREFERRED_CAPTURE_WIDTH, CAMERA_PREFERRED_CAPTURE_HEIGHT)) {
            ESP_LOGW(
                ESP_UTILS_LOG_TAG,
                "VIDIOC_S_FMT %" PRIu32 "x%" PRIu32 " failed, trying fallback %" PRIu32 "x%" PRIu32,
                static_cast<uint32_t>(CAMERA_PREFERRED_CAPTURE_WIDTH),
                static_cast<uint32_t>(CAMERA_PREFERRED_CAPTURE_HEIGHT),
                static_cast<uint32_t>(CAMERA_FALLBACK_CAPTURE_WIDTH),
                static_cast<uint32_t>(CAMERA_FALLBACK_CAPTURE_HEIGHT)
            );
            if (!set_capture_format(CAMERA_FALLBACK_CAPTURE_WIDTH, CAMERA_FALLBACK_CAPTURE_HEIGHT)) {
                ESP_LOGE(
                    ESP_UTILS_LOG_TAG,
                    "VIDIOC_S_FMT fallback %" PRIu32 "x%" PRIu32 " failed",
                    static_cast<uint32_t>(CAMERA_FALLBACK_CAPTURE_WIDTH),
                    static_cast<uint32_t>(CAMERA_FALLBACK_CAPTURE_HEIGHT)
                );
                ::close(_video_fd);
                _video_fd = -1;
                return ESP_FAIL;
            }
        }

        memset(&format, 0, sizeof(format));
        format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(_video_fd, VIDIOC_G_FMT, &format) != 0) {
            ESP_LOGE(ESP_UTILS_LOG_TAG, "VIDIOC_G_FMT failed");
            ::close(_video_fd);
            _video_fd = -1;
            return ESP_FAIL;
        }

        _camera_width = format.fmt.pix.width;
        _camera_height = format.fmt.pix.height;
        _camera_buffer_size = _camera_width * _camera_height * CAMERA_BYTES_PER_PIXEL;
        ESP_LOGI(ESP_UTILS_LOG_TAG, "Camera format: %" PRIu32 "x%" PRIu32, _camera_width, _camera_height);

        return ESP_OK;
    }

    esp_err_t Camera::setupCameraBuffers()
    {
        _lcd_cleared_mask = 0;
#ifdef CONFIG_CACHE_L2_CACHE_LINE_SIZE
        _data_cache_line_size = CONFIG_CACHE_L2_CACHE_LINE_SIZE;
#else
        _data_cache_line_size = 64;
#endif

        // Frame copy for the detector, sized like one LCD frame. Allocated once and kept, because the
        // detect task may still be reading it when the preview stops.
        if (_detect_input == nullptr) {
            size_t detect_bytes = ALIGN_UP(BSP_LCD_H_RES * BSP_LCD_V_RES * CAMERA_BYTES_PER_PIXEL, _data_cache_line_size);
            _detect_input = static_cast<uint16_t *>(heap_caps_aligned_calloc(_data_cache_line_size, 1, detect_bytes, MALLOC_CAP_SPIRAM));
            ESP_RETURN_ON_FALSE(_detect_input, ESP_ERR_NO_MEM, ESP_UTILS_LOG_TAG, "Allocate detect frame buffer failed");
        }

        struct v4l2_requestbuffers req = {};
        req.count = CAMERA_BUFFER_COUNT;
        req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        req.memory = V4L2_MEMORY_USERPTR;

        if (ioctl(_video_fd, VIDIOC_REQBUFS, &req) != 0) {
            ESP_LOGE(ESP_UTILS_LOG_TAG, "VIDIOC_REQBUFS failed");
            return ESP_FAIL;
        }

        for (int i = 0; i < CAMERA_BUFFER_COUNT; i++) {
            struct v4l2_buffer buf = {};
            buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            buf.memory = V4L2_MEMORY_USERPTR;
            buf.index = i;

            if (ioctl(_video_fd, VIDIOC_QUERYBUF, &buf) != 0) {
                ESP_LOGE(ESP_UTILS_LOG_TAG, "VIDIOC_QUERYBUF %d failed", i);
                return ESP_FAIL;
            }

            size_t alloc_size = buf.length ? buf.length : _camera_buffer_size;
            _camera_buffer_lengths[i] = alloc_size;
            _camera_buffers[i] = heap_caps_aligned_calloc(_data_cache_line_size, 1, alloc_size, MALLOC_CAP_SPIRAM);
            if (!_camera_buffers[i]) {
                ESP_LOGE(ESP_UTILS_LOG_TAG, "Camera buffer %d allocation failed", i);
                return ESP_ERR_NO_MEM;
            }

            buf.m.userptr = (unsigned long)_camera_buffers[i];
            buf.length = alloc_size;

            if (ioctl(_video_fd, VIDIOC_QBUF, &buf) != 0) {
                ESP_LOGE(ESP_UTILS_LOG_TAG, "VIDIOC_QBUF %d failed", i);
                return ESP_FAIL;
            }
        }

        return ESP_OK;
    }

    esp_err_t Camera::startDummyPreview()
    {
        _display = lv_display_get_default();
        ESP_RETURN_ON_FALSE(_display != nullptr, ESP_ERR_INVALID_STATE, ESP_UTILS_LOG_TAG, "LVGL display is not ready");

        _display_panel = bsp_display_get_panel_handle();
        ESP_RETURN_ON_FALSE(_display_panel != nullptr, ESP_ERR_INVALID_STATE, ESP_UTILS_LOG_TAG, "LCD panel is not ready");

#if CONFIG_BSP_LCD_DPI_BUFFER_NUMS >= 3
        ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_get_frame_buffer(_display_panel, CONFIG_BSP_LCD_DPI_BUFFER_NUMS, &_lcd_buffers[0], &_lcd_buffers[1], &_lcd_buffers[2]), ESP_UTILS_LOG_TAG, "Get LCD frame buffers failed");
#elif CONFIG_BSP_LCD_DPI_BUFFER_NUMS == 2
        ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_get_frame_buffer(_display_panel, CONFIG_BSP_LCD_DPI_BUFFER_NUMS, &_lcd_buffers[0], &_lcd_buffers[1]), ESP_UTILS_LOG_TAG, "Get LCD frame buffers failed");
#else
#error "Camera preview needs at least two LCD frame buffers"
#endif

        if (_ppa_srm_handle == nullptr) {
            ppa_client_config_t ppa_srm_config = {
                .oper_type = PPA_OPERATION_SRM,
            };
            ESP_RETURN_ON_ERROR(ppa_register_client(&ppa_srm_config, &_ppa_srm_handle), ESP_UTILS_LOG_TAG, "Register PPA SRM failed");
        }

        bsp_touch_config_t touch_cfg = {
            .flags = {
                .swap_xy = 0,
                .mirror_x = 0,
                .mirror_y = 0,
            },
        };
        ESP_RETURN_ON_ERROR(bsp_touch_new(&touch_cfg, &_touch_handle), ESP_UTILS_LOG_TAG, "Create touch handle failed");

        ESP_RETURN_ON_ERROR(esp_lv_adapter_set_dummy_draw(_display, true), ESP_UTILS_LOG_TAG, "Enable dummy draw failed");
        _dummy_enabled = true;

        ESP_RETURN_ON_ERROR(esp_lv_adapter_pause(-1), ESP_UTILS_LOG_TAG, "Pause LVGL failed");
        _lvgl_paused = true;

        return ESP_OK;
    }

    void Camera::stopDummyPreview()
    {
        if (_lvgl_paused) {
            esp_lv_adapter_resume();
            _lvgl_paused = false;
        }

        if (_dummy_enabled && _display) {
            esp_lv_adapter_set_dummy_draw(_display, false);
            _dummy_enabled = false;
        }

        if (_touch_handle) {
            esp_lcd_touch_del(_touch_handle);
            _touch_handle = nullptr;
        }

        _touch_active = false;
    }

    void Camera::freeCameraBuffers()
    {
        for (int i = 0; i < CAMERA_BUFFER_COUNT; i++) {
            if (_camera_buffers[i]) {
                heap_caps_free(_camera_buffers[i]);
                _camera_buffers[i] = nullptr;
            }
            _camera_buffer_lengths[i] = 0;
        }
    }

    void Camera::releaseCameraBuffers()
    {
        freeCameraBuffers();

        if (_video_fd >= 0) {
            ::close(_video_fd);
            _video_fd = -1;
        }
        releaseJpegDecoder();
    }

    Camera::TouchGesture Camera::pollTouch()
    {
        if (!_touch_handle) {
            return TouchGesture::None;
        }

        esp_lcd_touch_read_data(_touch_handle);

        esp_lcd_touch_point_data_t points[2] = {};
        uint8_t point_num = 0;
        esp_err_t ret = esp_lcd_touch_get_data(_touch_handle, points, &point_num, 2);

        if (ret != ESP_OK || point_num == 0) {
            // Finger lifted: a short touch without much movement counts as a tap
            TouchGesture gesture = (_touch_active && _touch_tap_candidate && !_touch_multi) ? TouchGesture::Tap : TouchGesture::None;
            _touch_active = false;
            _touch_multi = false;
            return gesture;
        }

        if (_touch_multi) {
            // Already handled as a two-finger tap. Point slots shift when one finger lifts first, which
            // would otherwise look like a big jump (a swipe-exit), so ignore everything until release.
            return TouchGesture::None;
        }

        if (point_num >= 2) {
            // Fingers rarely land in the same scan, so this also fires when a second finger joins a touch
            _touch_active = true;
            _touch_multi = true;
            _touch_tap_candidate = false;
            return TouchGesture::TwoFingerTap;
        }

        if (!_touch_active) {
            _touch_active = true;
            _touch_tap_candidate = true;
            _touch_start_x = points[0].x;
            _touch_start_y = points[0].y;
            _touch_start_us = esp_timer_get_time();
            return TouchGesture::None;
        }

        int dx = abs((int)points[0].x - (int)_touch_start_x);
        int dy = abs((int)points[0].y - (int)_touch_start_y);
        if (dx > SWIPE_EXIT_THRESHOLD || dy > SWIPE_EXIT_THRESHOLD) {
            _touch_tap_candidate = false;
            return TouchGesture::SwipeExit;
        }
        if (dx > TAP_MOVE_THRESHOLD || dy > TAP_MOVE_THRESHOLD) {
            _touch_tap_candidate = false;
        }
        // Held still for a while: long press (no tap on release)
        if (_touch_tap_candidate && esp_timer_get_time() - _touch_start_us >= LONG_PRESS_US) {
            _touch_tap_candidate = false;
            return TouchGesture::LongPress;
        }
        return TouchGesture::None;
    }

    // Write the LCD frame as a 24-bit BMP to /sdcard/Screenshots/shot_NNN.bmp (the SD card is mounted at /sdcard)
    esp_err_t Camera::saveScreenshot(const uint16_t *lcd_buf, uint32_t width, uint32_t height)
    {
        const char *dir = "/sdcard/Screenshots";
        if (mkdir(dir, 0777) != 0 && errno != EEXIST) {
            ESP_LOGE(ESP_UTILS_LOG_TAG, "Create %s failed (errno %d)", dir, errno);
            return ESP_FAIL;
        }

        char path[48] = {};
        int index = 0;
        for (; index < 1000; ++index) {
            snprintf(path, sizeof(path), "%s/shot_%03d.bmp", dir, index);
            FILE *check = fopen(path, "rb");
            if (check == nullptr) {
                break;
            }
            fclose(check);
        }
        ESP_RETURN_ON_FALSE(index < 1000, ESP_ERR_NOT_FOUND, ESP_UTILS_LOG_TAG, "No free screenshot name");

        FILE *f = fopen(path, "wb");
        ESP_RETURN_ON_FALSE(f != nullptr, ESP_FAIL, ESP_UTILS_LOG_TAG, "Open %s failed", path);

        const uint32_t row_size = (width * 3 + 3) & ~3u;
        const uint32_t data_size = row_size * height;
        uint8_t header[54] = {};
        auto put32 = [](uint8_t *p, uint32_t v) {
            p[0] = v & 0xFF;
            p[1] = (v >> 8) & 0xFF;
            p[2] = (v >> 16) & 0xFF;
            p[3] = (v >> 24) & 0xFF;
        };
        header[0] = 'B';
        header[1] = 'M';
        put32(&header[2], 54 + data_size);
        put32(&header[10], 54);
        put32(&header[14], 40);
        put32(&header[18], width);
        put32(&header[22], height);       // positive height: rows stored bottom-up
        header[26] = 1;                   // planes
        header[28] = 24;                  // bits per pixel
        put32(&header[34], data_size);
        fwrite(header, 1, sizeof(header), f);

        uint8_t *row = static_cast<uint8_t *>(calloc(row_size, 1));
        if (row == nullptr) {
            fclose(f);
            return ESP_ERR_NO_MEM;
        }
        for (int y = static_cast<int>(height) - 1; y >= 0; --y) {
            const uint16_t *src = lcd_buf + y * width;
            for (uint32_t x = 0; x < width; ++x) {
                const uint16_t px = src[x];
                // RGB565 -> BGR888 (BMP order)
                row[x * 3 + 0] = static_cast<uint8_t>(((px & 0x1F) * 255) / 31);
                row[x * 3 + 1] = static_cast<uint8_t>((((px >> 5) & 0x3F) * 255) / 63);
                row[x * 3 + 2] = static_cast<uint8_t>((((px >> 11) & 0x1F) * 255) / 31);
            }
            fwrite(row, 1, row_size, f);
        }
        free(row);
        fclose(f);

        ESP_LOGI(ESP_UTILS_LOG_TAG, "Screenshot saved: %s (%" PRIu32 "x%" PRIu32 ")", path, width, height);
        return ESP_OK;
    }

    // Normal -> Face -> Pedestrian -> Objects -> Normal
    void Camera::cycleDetectMode()
    {
        DetectMode next = DetectMode::None;
        if (_detect_mode == DetectMode::None) {
            next = DetectMode::Face;
        } else if (_detect_mode == DetectMode::Face) {
            next = DetectMode::Pedestrian;
        } else if (_detect_mode == DetectMode::Pedestrian) {
            next = DetectMode::Objects;
        }
        _detect_mode = next;

        xSemaphoreTake(_detect_results_mutex, portMAX_DELAY);
        _detect_objects.clear();
        xSemaphoreGive(_detect_results_mutex);

        const char *names[] = {"Normal", "Face detect", "Pedestrian detect", "Object detect"};
        ESP_LOGI(ESP_UTILS_LOG_TAG, "Mode: %s", names[static_cast<int>(next)]);
    }

    // Rotate the finished LCD frame for the detector (PPA, counter-clockwise by default), so an upright
    // face or pedestrian in portrait view is upright in the detector input. Runs on the preview task;
    // skipped while the detector is busy.
    void Camera::submitFrameForDetect(uint16_t *lcd_buf, uint32_t width, uint32_t height)
    {
        if (!_detect_idle || _detect_mode == DetectMode::None || _detect_input == nullptr || _ppa_srm_handle == nullptr) {
            return;
        }

        // The rotated frame is height x width, and it has the same size as the LCD frame
        const int det_w = static_cast<int>(height);
        const int det_h = static_cast<int>(width);
        size_t bytes = ALIGN_UP(det_w * det_h * CAMERA_BYTES_PER_PIXEL, _data_cache_line_size);

        _detect_w = det_w;
        _detect_h = det_h;

        ppa_srm_oper_config_t srm_config = {};
        srm_config.in.buffer = lcd_buf;
        srm_config.in.pic_w = width;
        srm_config.in.pic_h = height;
        srm_config.in.block_w = width;
        srm_config.in.block_h = height;
        srm_config.in.block_offset_x = 0;
        srm_config.in.block_offset_y = 0;
        srm_config.in.srm_cm = CAMERA_PPA_COLOR_MODE;

        srm_config.out.buffer = _detect_input;
        srm_config.out.buffer_size = bytes;
        srm_config.out.pic_w = det_w;
        srm_config.out.pic_h = det_h;
        srm_config.out.block_offset_x = 0;
        srm_config.out.block_offset_y = 0;
        srm_config.out.srm_cm = CAMERA_PPA_COLOR_MODE;

        srm_config.rotation_angle = DETECT_PPA_ROTATE_ANGLE;
        srm_config.scale_x = 1.0f;
        srm_config.scale_y = 1.0f;
        srm_config.mirror_x = 0;
        srm_config.mirror_y = 0;
        srm_config.rgb_swap = 0;
        srm_config.byte_swap = 0;
        srm_config.mode = PPA_TRANS_MODE_BLOCKING;

        if (ppa_do_scale_rotate_mirror(_ppa_srm_handle, &srm_config) != ESP_OK) {
            return;
        }

        _detect_idle = false;
        xTaskNotifyGive(_detect_task_handle);
    }

    // Draw the mode tag and the latest results onto the LCD frame before it is blitted.
    // "USB" or "CSI" in the bottom-left corner of the portrait panel, rotated like the object labels, so it
    // reads in the top-left corner when the board is turned to view the (rotated) preview.
    void Camera::drawCameraSourceTag(uint16_t *lcd_buf, uint32_t width, uint32_t height)
    {
        const int w = static_cast<int>(width);
        const int h = static_cast<int>(height);
        const int margin = 8;
        const int label_h = lv_font_montserrat_30.line_height + 2;
        // drawLabel() places the label left of a box (x = box_x1 - label_h - 2) and ending at its bottom edge,
        // so describe a box whose left/bottom edges put the label at the corner.
        drawLabel(lcd_buf, w, h, margin + label_h + 2, 0, 0, h - margin, _source_usb ? "USB" : "CSI");
    }

    void Camera::drawDetectResults(uint16_t *lcd_buf, uint32_t width, uint32_t height)
    {
        const int w = static_cast<int>(width);
        const int h = static_cast<int>(height);

        if (_detect_mode == DetectMode::None) {
            return;
        }

        uint16_t tag_color = DETECT_COLOR_PED_TAG;
        uint16_t box_color = DETECT_COLOR_BOX;
        if (_detect_mode == DetectMode::Face) {
            tag_color = DETECT_COLOR_FACE_TAG;
        } else if (_detect_mode == DetectMode::Objects) {
            tag_color = DETECT_COLOR_OBJECT;
            box_color = DETECT_COLOR_OBJECT;
        }
        fillSquare(lcd_buf, w, h, 8, 8, DETECT_TAG_SIZE, tag_color);

        xSemaphoreTake(_detect_results_mutex, portMAX_DELAY);
        for (const auto &obj : _detect_objects) {
            drawBox(lcd_buf, w, h, obj.x1, obj.y1, obj.x2, obj.y2, box_color, 3);
            if (_detect_mode == DetectMode::Objects) {
                // "name score%" beside the box, rotated to match the portrait screen, e.g. "person 87%"
                const bool known = obj.category >= 0 && obj.category < 80;
                char text[48];
                snprintf(text, sizeof(text), "%s %d%%", known ? COCO_CLASS_NAMES[obj.category] : "unknown",
                         static_cast<int>(obj.score * 100.0f + 0.5f));
                drawLabel(lcd_buf, w, h, obj.x1, obj.y1, obj.x2, obj.y2, text);
            }
            for (size_t i = 0; i + 1 < obj.keypoints.size(); i += 2) {
                fillDot(lcd_buf, w, h, obj.keypoints[i], obj.keypoints[i + 1], 3, DETECT_COLOR_KEYPOINT);
            }
        }
        xSemaphoreGive(_detect_results_mutex);
    }

    esp_err_t Camera::handleFrame()
    {
        struct v4l2_buffer v4l2_buf = {};
        v4l2_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        v4l2_buf.memory = V4L2_MEMORY_USERPTR;

        if (ioctl(_video_fd, VIDIOC_DQBUF, &v4l2_buf) != 0) {
            ESP_LOGE(ESP_UTILS_LOG_TAG, "VIDIOC_DQBUF failed");
            return ESP_FAIL;
        }

        uint8_t buffer_index = v4l2_buf.index % CONFIG_BSP_LCD_DPI_BUFFER_NUMS;
        _last_lcd_index = buffer_index;
        const uint32_t display_w = BSP_LCD_H_RES;
        const uint32_t display_h = BSP_LCD_V_RES;
        // Rotate by 90 degrees when the camera frame and the panel have different orientations.
        const bool rotate = (_camera_width > _camera_height) != (display_w > display_h);
        const uint32_t fit_w = rotate ? display_h : display_w;
        const uint32_t fit_h = rotate ? display_w : display_h;
        CoverCropConfig crop = computeCoverCrop(_camera_width, _camera_height, fit_w, fit_h);
        if (!_source_usb) {
            // The zoom/shift values are tuned for the OV5647 module's lens, not for USB cameras.
            applyCropAdjust(crop, _camera_width, _camera_height, fit_w, fit_h);
        }
        quantizeCropScale(crop, fit_w, fit_h);

        void *ppa_in = _camera_buffers[v4l2_buf.index];
        uint32_t ppa_in_w = _camera_width;
        uint32_t ppa_in_h = _camera_height;
        if (_source_jpeg) {
            // MJPEG frame -> RGB565 with the hardware decoder; PPA then rotates and scales the decoded frame.
            // A broken frame (USB packet loss) is dropped instead of stopping the preview.
            jpeg_decode_cfg_t decode_cfg = {};
            decode_cfg.output_format = (CAMERA_BYTES_PER_PIXEL == 2) ? JPEG_DECODE_OUT_FORMAT_RGB565 : JPEG_DECODE_OUT_FORMAT_RGB888;
            decode_cfg.rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR;
            decode_cfg.conv_std = JPEG_YUV_RGB_CONV_STD_BT601;
            uint32_t decoded = 0;
            esp_err_t dec_ret = ESP_ERR_INVALID_SIZE;
            if (v4l2_buf.bytesused > 0) {
                dec_ret = jpeg_decoder_process(_jpeg_decoder, &decode_cfg, static_cast<const uint8_t *>(ppa_in), v4l2_buf.bytesused,
                                               static_cast<uint8_t *>(_jpeg_out_buffer), _jpeg_out_size, &decoded);
            }
            if (dec_ret != ESP_OK) {
                ESP_LOGD(ESP_UTILS_LOG_TAG, "MJPEG frame dropped (%s, %" PRIu32 " bytes)", esp_err_to_name(dec_ret), v4l2_buf.bytesused);
                v4l2_buf.m.userptr = (unsigned long)_camera_buffers[v4l2_buf.index];
                v4l2_buf.length = _camera_buffer_lengths[v4l2_buf.index];
                return ioctl(_video_fd, VIDIOC_QBUF, &v4l2_buf) == 0 ? ESP_OK : ESP_FAIL;
            }
            ppa_in = _jpeg_out_buffer;
            // The decoder writes 16-pixel padded lines for subsampled JPEGs (no-op for 1280x720, 640x480, ...)
            ppa_in_w = ALIGN_UP(_camera_width, 16);
            ppa_in_h = ALIGN_UP(_camera_height, 16);
        }

        ppa_srm_oper_config_t srm_config = {};
        srm_config.in.buffer = ppa_in;
        srm_config.in.pic_w = ppa_in_w;
        srm_config.in.pic_h = ppa_in_h;
        srm_config.in.block_w = crop.width;
        srm_config.in.block_h = crop.height;
        srm_config.in.block_offset_x = crop.offset_x;
        srm_config.in.block_offset_y = crop.offset_y;
        srm_config.in.srm_cm = CAMERA_PPA_COLOR_MODE;
        if (_source_usb && !_source_jpeg) {
            srm_config.in.srm_cm = PPA_SRM_COLOR_MODE_YUV422_YUYV;
            srm_config.in.yuv_range = PPA_COLOR_RANGE_LIMIT;
            srm_config.in.yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601;
            // YUV422 input needs an even block width and x offset
            srm_config.in.block_w &= ~1u;
            srm_config.in.block_offset_x &= ~1u;
        }

        if (!(_lcd_cleared_mask & (1u << buffer_index))) {
            // Blank each LCD buffer once per camera source, so lines the scaled frame does not reach stay black
            // instead of showing an older picture (which flickers as the buffers rotate).
            const size_t lcd_bytes = ALIGN_UP(display_w * display_h * CAMERA_BYTES_PER_PIXEL, _data_cache_line_size);
            memset(_lcd_buffers[buffer_index], 0, lcd_bytes);
            esp_cache_msync(_lcd_buffers[buffer_index], lcd_bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
            _lcd_cleared_mask |= 1u << buffer_index;
        }

        srm_config.out.buffer = _lcd_buffers[buffer_index];
        srm_config.out.buffer_size = ALIGN_UP(display_w * display_h * CAMERA_BYTES_PER_PIXEL, _data_cache_line_size);
        srm_config.out.pic_w = display_w;
        srm_config.out.pic_h = display_h;
        srm_config.out.block_offset_x = 0;
        srm_config.out.block_offset_y = 0;
        srm_config.out.srm_cm = CAMERA_PPA_COLOR_MODE;

        srm_config.rotation_angle = rotate ? CAMERA_PPA_ROTATE_ANGLE : PPA_SRM_ROTATION_ANGLE_0;
        srm_config.scale_x = crop.scale_x;
        srm_config.scale_y = crop.scale_y;
        srm_config.mirror_x = CAMERA_PPA_MIRROR_X;
        srm_config.mirror_y = CAMERA_PPA_MIRROR_Y;
        srm_config.rgb_swap = 0;
        srm_config.byte_swap = 0;
        srm_config.mode = PPA_TRANS_MODE_BLOCKING;

        esp_err_t ret = ppa_do_scale_rotate_mirror(_ppa_srm_handle, &srm_config);
        if (ret == ESP_OK) {
            uint16_t *lcd_buf = static_cast<uint16_t *>(_lcd_buffers[buffer_index]);
            if (_detect_mode != DetectMode::None) {
                // Copy first, so the overlays drawn below are not fed back to the detector
                submitFrameForDetect(lcd_buf, display_w, display_h);
                drawDetectResults(lcd_buf, display_w, display_h);
            }
            drawCameraSourceTag(lcd_buf, display_w, display_h);
            esp_cache_msync(lcd_buf, ALIGN_UP(display_w * display_h * CAMERA_BYTES_PER_PIXEL, _data_cache_line_size), ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        }
        if (ret == ESP_OK && _dummy_enabled) {
            ret = esp_lv_adapter_dummy_draw_blit(
                _display,
                0,
                0,
                display_w,
                display_h,
                _lcd_buffers[buffer_index],
                true);
        }

        v4l2_buf.m.userptr = (unsigned long)_camera_buffers[v4l2_buf.index];
        v4l2_buf.length = _camera_buffer_lengths[v4l2_buf.index];
        if (ioctl(_video_fd, VIDIOC_QBUF, &v4l2_buf) != 0) {
            ESP_LOGE(ESP_UTILS_LOG_TAG, "VIDIOC_QBUF failed");
            return ESP_FAIL;
        }

        return ret;
    }

    // Two-finger tap: switch between the USB UVC camera and the MIPI sensor. Runs on the preview task.
    // If the other camera cannot be opened (not attached), the current one is restarted unchanged.
    esp_err_t Camera::switchCameraSource()
    {
#if CONFIG_ESP_VIDEO_ENABLE_USB_UVC_VIDEO_DEVICE
        const int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(_video_fd, VIDIOC_STREAMOFF, &type);
        freeCameraBuffers();

        const int old_fd = _video_fd;
        const bool old_usb = _source_usb;
        const bool old_jpeg = _source_jpeg;
        const uint32_t old_w = _camera_width;
        const uint32_t old_h = _camera_height;
        const size_t old_size = _camera_buffer_size;

        _video_fd = -1;
        esp_err_t ret = old_usb ? openMipiVideoDevice() : openUsbVideoDevice();
        if (ret == ESP_OK) {
            ::close(old_fd);
            ESP_LOGI(ESP_UTILS_LOG_TAG, "Switched to the %s camera", _source_usb ? "USB" : "MIPI");
        } else {
            ESP_LOGW(ESP_UTILS_LOG_TAG, "%s camera not available, staying on the %s camera",
                     old_usb ? "MIPI" : "USB", old_usb ? "USB" : "MIPI");
            _video_fd = old_fd;
            _source_usb = old_usb;
            _source_jpeg = old_jpeg;
            _camera_width = old_w;
            _camera_height = old_h;
            _camera_buffer_size = old_size;
        }

        ESP_RETURN_ON_ERROR(setupCameraBuffers(), ESP_UTILS_LOG_TAG, "Camera buffer setup after switch failed");
        if (ioctl(_video_fd, VIDIOC_STREAMON, &type) != 0) {
            ESP_LOGE(ESP_UTILS_LOG_TAG, "VIDIOC_STREAMON after switch failed");
            return ESP_FAIL;
        }
        return ESP_OK;
#else
        return ESP_OK; // only one camera source is built in
#endif
    }

    void Camera::previewTask()
    {
        bool request_close = false;
        esp_err_t ret = initVideoDriver();
        if (ret == ESP_OK) {
            ret = openVideoDevice();
        }
        if (ret == ESP_OK) {
            ret = setupCameraBuffers();
        }
        if (ret == ESP_OK) {
            ret = startDummyPreview();
        }

        if (ret == ESP_OK) {
            int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            if (ioctl(_video_fd, VIDIOC_STREAMON, &type) != 0) {
                ESP_LOGE(ESP_UTILS_LOG_TAG, "VIDIOC_STREAMON failed");
                ret = ESP_FAIL;
            }
        }

        while (_preview_running && ret == ESP_OK) {
            ret = handleFrame();
            TouchGesture gesture = pollTouch();
            if (gesture == TouchGesture::SwipeExit) {
                request_close = true;
                _preview_running = false;
            } else if (gesture == TouchGesture::Tap) {
                cycleDetectMode();
            } else if (gesture == TouchGesture::TwoFingerTap) {
                ret = switchCameraSource();
            } else if (gesture == TouchGesture::LongPress) {
                uint16_t *shot = static_cast<uint16_t *>(_lcd_buffers[_last_lcd_index]);
                const size_t shot_bytes = ALIGN_UP(BSP_LCD_H_RES * BSP_LCD_V_RES * CAMERA_BYTES_PER_PIXEL, _data_cache_line_size);
                // The PPA wrote this frame by DMA, so drop stale cache lines before the CPU reads it
                esp_cache_msync(shot, shot_bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
                saveScreenshot(shot, BSP_LCD_H_RES, BSP_LCD_V_RES);
            }
        }

        if (_video_fd >= 0) {
            int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            ioctl(_video_fd, VIDIOC_STREAMOFF, &type);
        }

        stopDummyPreview();
        releaseCameraBuffers();

        // Stop detection; the detect task releases its models when it wakes up
        _detect_mode = DetectMode::None;
        _detect_running = false;
        if (_detect_task_handle) {
            xTaskNotifyGive(_detect_task_handle);
        }

        _preview_running = false;
        _preview_task_handle = nullptr;

        if (_close_wait_task) {
            xTaskNotifyGive(_close_wait_task);
        }

        if (request_close) {
            notifyCoreClosed();
        }

        vTaskDelete(NULL);
    }

    void Camera::previewTaskEntry(void *arg)
    {
        static_cast<Camera *>(arg)->previewTask();
    }

    // Runs inference on frames handed over by the preview task. Blocks on a notification, so it uses no CPU while idle.
    void Camera::detectTask()
    {
        while (true) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

            if (!_detect_running) {
                releaseDetectors();
                _detect_idle = true;
                continue;
            }

            DetectMode mode = _detect_mode;
            if (mode == DetectMode::None || _detect_input == nullptr) {
                _detect_idle = true;
                continue;
            }

            // The preview task wrote this frame on another core, so drop stale cache lines before reading it
            const size_t detect_bytes = ALIGN_UP(_detect_w * _detect_h * CAMERA_BYTES_PER_PIXEL, _data_cache_line_size);
            esp_cache_msync(_detect_input, detect_bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);

            dl::image::img_t img = {};
            img.data = _detect_input;
            img.width = _detect_w;
            img.height = _detect_h;
            img.pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565LE;

            // Map a point from the rotated detector frame back to the portrait panel frame
            auto toPanel = [](int xr, int yr, int &x, int &y) {
                if (DETECT_PPA_ROTATE_ANGLE == PPA_SRM_ROTATION_ANGLE_90) {
                    x = BSP_LCD_H_RES - 1 - yr;
                    y = xr;
                } else {
                    x = yr;
                    y = BSP_LCD_V_RES - 1 - xr;
                }
            };

            std::vector<DetectedObject> objects;
            auto collect = [&objects, &toPanel](const std::list<dl::detect::result_t> &results, bool with_keypoints) {
                for (const auto &res : results) {
                    if (res.box.size() < 4) {
                        continue;
                    }
                    int ax, ay, bx, by;
                    toPanel(res.box[0], res.box[1], ax, ay);
                    toPanel(res.box[2], res.box[3], bx, by);

                    DetectedObject obj;
                    obj.x1 = std::min(ax, bx);
                    obj.y1 = std::min(ay, by);
                    obj.x2 = std::max(ax, bx);
                    obj.y2 = std::max(ay, by);
                    obj.category = res.category;
                    obj.score = res.score;
                    if (with_keypoints && res.keypoint.size() >= 10) {
                        for (size_t i = 0; i < 10; i += 2) {
                            int px, py;
                            toPanel(res.keypoint[i], res.keypoint[i + 1], px, py);
                            obj.keypoints.push_back(px);
                            obj.keypoints.push_back(py);
                        }
                    }
                    objects.push_back(std::move(obj));
                }
            };

            int64_t start_us = esp_timer_get_time();
            if (mode == DetectMode::Face) {
                if (_face_detect == nullptr) {
                    _face_detect = new HumanFaceDetect();
                }
                collect(_face_detect->run(img), true);
            } else if (mode == DetectMode::Pedestrian) {
                if (_pedestrian_detect == nullptr) {
                    _pedestrian_detect = new PedestrianDetect();
                }
                collect(_pedestrian_detect->run(img), false);
            } else {
                if (_coco_detect == nullptr) {
                    _coco_detect = new COCODetect();
                }
                collect(_coco_detect->run(img), false);
            }
            ESP_LOGI(ESP_UTILS_LOG_TAG, "%s detect: %" PRId64 " ms, %d objects",
                     mode == DetectMode::Face ? "Face" : (mode == DetectMode::Pedestrian ? "Pedestrian" : "Object"),
                     (esp_timer_get_time() - start_us) / 1000,
                     static_cast<int>(objects.size()));

            xSemaphoreTake(_detect_results_mutex, portMAX_DELAY);
            _detect_objects = std::move(objects);
            xSemaphoreGive(_detect_results_mutex);

            _detect_idle = true;
        }
    }

    void Camera::detectTaskEntry(void *arg)
    {
        static_cast<Camera *>(arg)->detectTask();
    }

    void Camera::releaseDetectors()
    {
        if (_face_detect) {
            delete _face_detect;
            _face_detect = nullptr;
        }
        if (_pedestrian_detect) {
            delete _pedestrian_detect;
            _pedestrian_detect = nullptr;
        }
        if (_coco_detect) {
            delete _coco_detect;
            _coco_detect = nullptr;
        }

        xSemaphoreTake(_detect_results_mutex, portMAX_DELAY);
        _detect_objects.clear();
        xSemaphoreGive(_detect_results_mutex);
    }

} // namespace esp_brookesia::apps
