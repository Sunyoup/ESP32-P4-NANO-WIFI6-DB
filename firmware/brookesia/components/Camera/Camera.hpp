#pragma once

#include "systems/phone/esp_brookesia_phone_app.hpp"
#include "bsp/esp-bsp.h"
#include "bsp_board_extra.h"
#include "driver/ppa.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_types.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "sdkconfig.h"

#include <vector>

class HumanFaceDetect;
class PedestrianDetect;
class COCODetect;

struct jpeg_decoder_t; // driver/jpeg_decode.h handle type

namespace esp_brookesia::apps
{

    class Camera : public systems::phone::App
    {
    public:
        static Camera *requestInstance(bool use_status_bar = false, bool use_navigation_bar = false);
        ~Camera();

    protected:
        Camera(bool use_status_bar, bool use_navigation_bar);

        bool run(void) override;
        bool back(void) override;
        bool close(void) override;
        bool init(void) override;
        bool deinit(void) override;
        bool pause(void) override;
        bool resume(void) override;

    private:
        static Camera *_instance;

        static constexpr int CAMERA_BUFFER_COUNT = 2;
        static constexpr int PREVIEW_TASK_STACK_SIZE = 8 * 1024;
        static constexpr int PREVIEW_TASK_PRIORITY = 8;
        static constexpr int SWIPE_EXIT_THRESHOLD = 180;
        static constexpr int TAP_MOVE_THRESHOLD = 20;
        static constexpr int DETECT_TASK_STACK_SIZE = 16 * 1024;
        static constexpr int DETECT_TASK_PRIORITY = 5;

        enum class DetectMode {
            None,
            Face,
            Pedestrian,
            Objects,
        };

        enum class TouchGesture {
            None,
            Tap,
            LongPress,
            SwipeExit,
            TwoFingerTap,   // switch between the USB and MIPI cameras
        };

        struct DetectedObject {
            int x1 = 0;
            int y1 = 0;
            int x2 = 0;
            int y2 = 0;
            std::vector<int> keypoints;   // 5 landmarks (x, y pairs), face mode only
            int category = 0;             // class index, Objects mode only
            float score = 0.0f;           // confidence, Objects mode only
        };

        lv_obj_t *_status_label = nullptr;
        lv_display_t *_display = nullptr;
        esp_lcd_panel_handle_t _display_panel = nullptr;
        ppa_client_handle_t _ppa_srm_handle = nullptr;
        esp_lcd_touch_handle_t _touch_handle = nullptr;

        TaskHandle_t _preview_task_handle = nullptr;
        TaskHandle_t _close_wait_task = nullptr;
        int _video_fd = -1;
        bool _video_driver_initialized = false;
        bool _source_usb = false;          // current frames come from a USB UVC camera, not the MIPI sensor
        bool _source_jpeg = false;         // the USB camera sends MJPEG (decoded by the hardware JPEG decoder), not YUYV
        ::jpeg_decoder_t *_jpeg_decoder = nullptr;
        void *_jpeg_out_buffer = nullptr;  // decoded MJPEG frame, the PPA input
        size_t _jpeg_out_size = 0;
        bool _preview_running = false;
        bool _dummy_enabled = false;
        bool _lvgl_paused = false;
        bool _touch_active = false;
        bool _touch_tap_candidate = false;
        bool _touch_multi = false;         // a second finger joined this touch; ignore it until all fingers lift
        int64_t _touch_start_us = 0;
        int _last_lcd_index = 0;           // LCD buffer written by the last frame
        uint32_t _lcd_cleared_mask = 0;    // LCD buffers blanked since the camera source was (re)opened
        uint16_t _touch_start_x = 0;
        uint16_t _touch_start_y = 0;
        uint32_t _camera_width = 0;
        uint32_t _camera_height = 0;
        size_t _camera_buffer_size = 0;
        size_t _camera_buffer_lengths[CAMERA_BUFFER_COUNT] = {};
        size_t _data_cache_line_size = 64;
        void *_camera_buffers[CAMERA_BUFFER_COUNT] = {};
        void *_lcd_buffers[CONFIG_BSP_LCD_DPI_BUFFER_NUMS] = {};

        // AI detection: the preview task copies a finished LCD frame into _detect_input and wakes the
        // detect task, so inference never blocks the preview. Results are drawn back onto the LCD frame.
        volatile DetectMode _detect_mode = DetectMode::None;
        TaskHandle_t _detect_task_handle = nullptr;
        SemaphoreHandle_t _detect_results_mutex = nullptr;
        uint16_t *_detect_input = nullptr;
        volatile bool _detect_idle = true;
        int _detect_w = 0;                 // size of the rotated frame in _detect_input
        int _detect_h = 0;
        volatile bool _detect_running = false;
        std::vector<DetectedObject> _detect_objects;
        HumanFaceDetect *_face_detect = nullptr;
        PedestrianDetect *_pedestrian_detect = nullptr;
        COCODetect *_coco_detect = nullptr;

        bool startPreview();
        void requestStopPreview();
        esp_err_t initVideoDriver();
        esp_err_t openVideoDevice();
        esp_err_t openUsbVideoDevice();
        esp_err_t openMipiVideoDevice();
        esp_err_t switchCameraSource();
        void freeCameraBuffers();
        esp_err_t prepareJpegDecoder(uint32_t width, uint32_t height);
        void releaseJpegDecoder();
        void drawCameraSourceTag(uint16_t *lcd_buf, uint32_t width, uint32_t height);
        esp_err_t setupCameraBuffers();
        esp_err_t startDummyPreview();
        void stopDummyPreview();
        void releaseCameraBuffers();
        TouchGesture pollTouch();
        esp_err_t saveScreenshot(const uint16_t *lcd_buf, uint32_t width, uint32_t height);
        esp_err_t handleFrame();
        void submitFrameForDetect(uint16_t *lcd_buf, uint32_t width, uint32_t height);
        void drawDetectResults(uint16_t *lcd_buf, uint32_t width, uint32_t height);
        void cycleDetectMode();
        void previewTask();
        void detectTask();
        void releaseDetectors();

        static void previewTaskEntry(void *arg);
        static void detectTaskEntry(void *arg);
    };

} // namespace esp_brookesia::apps
