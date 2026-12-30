/*
 * JikkaOS Mainline Linux 6.17 Android Camera HAL3 (CAMERA_DEVICE_API_VERSION_3_4)
 * for Qualcomm SM8150 qcom-camss + V4L2/Media-Controller sensors.
 *
 * Drop-in replacement for /vendor/lib64/hw/camera.qcom.so loaded by
 * android.hardware.camera.provider@2.4-impl.so.
 */

#define LOG_TAG "JikkaCamHAL3"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/media.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <mutex>
#include <queue>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#include <android/log.h>
#include <cutils/native_handle.h>
#include <hardware/camera3.h>
#include <hardware/camera_common.h>
#include <hardware/gralloc.h>
#include <hardware/hardware.h>
#include <system/camera_metadata.h>
#include <system/graphics.h>

#include <jpeglib.h>
#include "cros_gralloc_handle.h"

#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#define DRM_FORMAT_NV12     0x3231564e
#define DRM_FORMAT_NV21     0x3132564e
#define DRM_FORMAT_YUV420   0x32315559
#define DRM_FORMAT_YVU420   0x32315659
#define DRM_FORMAT_ABGR8888 0x34324241
#define DRM_FORMAT_XBGR8888 0x34324258
#define DRM_FORMAT_ARGB8888 0x34325241
#define DRM_FORMAT_R8       0x20203852

static uint64_t now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint8_t g_gamma_lut[256];
static void init_gamma_lut() {
    static bool inited = false;
    if (inited) return;
    for (int i = 0; i < 256; i++) {
        float x = i / 255.0f;
        float y = powf(x, 1.0f / 2.2f);
        int v = (int)(y * 255.0f + 0.5f);
        g_gamma_lut[i] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
    }
    inited = true;
}

enum BayerOrder { BAYER_RGGB = 0, BAYER_GRBG = 1, BAYER_GBRG = 2, BAYER_BGGR = 3 };

struct SensorSpec {
    std::string entity_name;
    std::string sensor_dev;
    std::string csiphy_name;
    std::string csiphy_dev;
    std::string csid_name;
    std::string csid_dev;
    std::string vfe_name;
    std::string vfe_dev;
    std::string video_dev;
    uint32_t csiphy_id = 0;
    uint32_t csid_id = 0;
    uint32_t vfe_id = 0;
    int facing = CAMERA_FACING_BACK;
    int orientation = 90;
    uint32_t sensor_w = 1280;
    uint32_t sensor_h = 720;
    uint32_t full_w = 3280;
    uint32_t full_h = 2464;
    uint32_t mbus_code = MEDIA_BUS_FMT_SRGGB10_1X10;
    uint32_t v4l2_pixfmt = V4L2_PIX_FMT_SRGGB10P;
    BayerOrder bayer = BAYER_RGGB;
    float focal_len = 2.2f;
    float aperture = 2.2f;
    camera_metadata_t *static_meta = nullptr;
};

static std::vector<SensorSpec> g_cameras;
static std::mutex g_cam_list_mtx;
static bool g_probed = false;

static int find_dev_by_devnum(uint32_t maj, uint32_t min, std::string &out) {
    const char *prefixes[] = { "/dev/v4l-subdev", "/dev/video" };
    char path[64];
    for (int p = 0; p < 2; p++) {
        for (int i = 0; i < 64; i++) {
            struct stat st;
            snprintf(path, sizeof(path), "%s%d", prefixes[p], i);
            if (stat(path, &st) == 0 && (uint32_t)major(st.st_rdev) == maj &&
                (uint32_t)minor(st.st_rdev) == min) {
                out = path;
                return 0;
            }
        }
    }
    return -1;
}

static camera_metadata_t *build_static_metadata(const SensorSpec &s) {
    camera_metadata_t *m = allocate_camera_metadata(160, 8192);
    if (!m) return nullptr;

    uint8_t facing = (s.facing == CAMERA_FACING_FRONT) ? ANDROID_LENS_FACING_FRONT : ANDROID_LENS_FACING_BACK;
    int32_t orientation = s.orientation;
    uint8_t hw_level = ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED;
    uint8_t flash_avail = ANDROID_FLASH_INFO_AVAILABLE_FALSE;
    uint8_t ts_source = ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME;

    add_camera_metadata_entry(m, ANDROID_LENS_FACING, &facing, 1);
    add_camera_metadata_entry(m, ANDROID_SENSOR_ORIENTATION, &orientation, 1);
    add_camera_metadata_entry(m, ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, &hw_level, 1);
    add_camera_metadata_entry(m, ANDROID_FLASH_INFO_AVAILABLE, &flash_avail, 1);
    add_camera_metadata_entry(m, ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, &ts_source, 1);

    // Capabilities (BACKWARD_COMPATIBLE + RAW for GCam/LMC8.4)
    uint8_t caps[] = {
        ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE,
        ANDROID_REQUEST_AVAILABLE_CAPABILITIES_RAW,
    };
    add_camera_metadata_entry(m, ANDROID_REQUEST_AVAILABLE_CAPABILITIES, caps, 2);

    // D65 Color matrices required by RAW capability & GCam/LMC8.4
    uint8_t ref_illum = ANDROID_SENSOR_REFERENCE_ILLUMINANT1_D65;
    camera_metadata_rational_t identity3x3[9] = {
        {1,1}, {0,1}, {0,1},
        {0,1}, {1,1}, {0,1},
        {0,1}, {0,1}, {1,1},
    };
    add_camera_metadata_entry(m, ANDROID_SENSOR_REFERENCE_ILLUMINANT1, &ref_illum, 1);
    add_camera_metadata_entry(m, ANDROID_SENSOR_COLOR_TRANSFORM1, identity3x3, 9);
    add_camera_metadata_entry(m, ANDROID_SENSOR_CALIBRATION_TRANSFORM1, identity3x3, 9);
    add_camera_metadata_entry(m, ANDROID_SENSOR_FORWARD_MATRIX1, identity3x3, 9);
    float neutral_color[3] = { 1.0f, 1.0f, 1.0f };
    (void)neutral_color;

    // Active array & pixel array
    int32_t active_array[4] = { 0, 0, (int32_t)s.sensor_w, (int32_t)s.sensor_h };
    int32_t pixel_array[2] = { (int32_t)s.sensor_w, (int32_t)s.sensor_h };
    float phys_size[2] = { 4.6f, 3.45f };
    add_camera_metadata_entry(m, ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, active_array, 4);
    add_camera_metadata_entry(m, ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE, active_array, 4);
    add_camera_metadata_entry(m, ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, pixel_array, 2);
    add_camera_metadata_entry(m, ANDROID_SENSOR_INFO_PHYSICAL_SIZE, phys_size, 2);
    int32_t sens_range[2] = { 100, 3200 };
    int32_t max_analog_sens = 1600;
    int64_t exp_range[2] = { 100000LL, 200000000LL };
    int64_t max_frame_dur = 200000000LL;
    int32_t white_level = 1023;
    int32_t black_level[4] = { 64, 64, 64, 64 };
    uint8_t cfa = (s.bayer == BAYER_RGGB) ? ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_RGGB :
                  (s.bayer == BAYER_GRBG) ? ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_GRBG :
                  (s.bayer == BAYER_GBRG) ? ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_GBRG :
                                            ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_BGGR;
    int32_t test_patterns[] = { ANDROID_SENSOR_TEST_PATTERN_MODE_OFF };
    add_camera_metadata_entry(m, ANDROID_SENSOR_INFO_SENSITIVITY_RANGE, sens_range, 2);
    add_camera_metadata_entry(m, ANDROID_SENSOR_MAX_ANALOG_SENSITIVITY, &max_analog_sens, 1);
    add_camera_metadata_entry(m, ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE, exp_range, 2);
    add_camera_metadata_entry(m, ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, &max_frame_dur, 1);
    add_camera_metadata_entry(m, ANDROID_SENSOR_INFO_WHITE_LEVEL, &white_level, 1);
    add_camera_metadata_entry(m, ANDROID_SENSOR_BLACK_LEVEL_PATTERN, black_level, 4);
    add_camera_metadata_entry(m, ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT, &cfa, 1);
    add_camera_metadata_entry(m, ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES, test_patterns, 1);
    int32_t boost_range[2] = { 100, 100 };
    add_camera_metadata_entry(m, ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST_RANGE, boost_range, 2);
    uint8_t shading_modes[] = { ANDROID_SHADING_MODE_OFF };
    uint8_t lsm_modes[] = { ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF };
    uint8_t hp_modes[] = { ANDROID_HOT_PIXEL_MODE_OFF };
    uint8_t hpm_modes[] = { ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF };
    uint8_t tm_modes[] = { ANDROID_TONEMAP_MODE_FAST, ANDROID_TONEMAP_MODE_HIGH_QUALITY };
    int32_t tm_max_pts = 64;
    int32_t lsm_size[2] = { 1, 1 };
    uint8_t ois_data_modes[] = { ANDROID_STATISTICS_OIS_DATA_MODE_OFF };
    uint8_t dist_modes[] = { ANDROID_DISTORTION_CORRECTION_MODE_OFF };
    float lens_dist[5] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    float lens_intr[5] = { 1000.0f, 1000.0f, (float)s.sensor_w / 2.0f, (float)s.sensor_h / 2.0f, 0.0f };
    add_camera_metadata_entry(m, ANDROID_SHADING_AVAILABLE_MODES, shading_modes, 1);
    add_camera_metadata_entry(m, ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES, lsm_modes, 1);
    add_camera_metadata_entry(m, ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES, hp_modes, 1);
    add_camera_metadata_entry(m, ANDROID_STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES, hpm_modes, 1);
    add_camera_metadata_entry(m, ANDROID_TONEMAP_AVAILABLE_TONE_MAP_MODES, tm_modes, 2);
    add_camera_metadata_entry(m, ANDROID_TONEMAP_MAX_CURVE_POINTS, &tm_max_pts, 1);
    add_camera_metadata_entry(m, ANDROID_LENS_INFO_SHADING_MAP_SIZE, lsm_size, 2);
    add_camera_metadata_entry(m, ANDROID_STATISTICS_INFO_AVAILABLE_OIS_DATA_MODES, ois_data_modes, 1);
    add_camera_metadata_entry(m, ANDROID_DISTORTION_CORRECTION_AVAILABLE_MODES, dist_modes, 1);
    add_camera_metadata_entry(m, ANDROID_LENS_DISTORTION, lens_dist, 5);
    add_camera_metadata_entry(m, ANDROID_LENS_INTRINSIC_CALIBRATION, lens_intr, 5);
    int32_t af_avail_modes_dummy = 0; (void)af_avail_modes_dummy;

    int32_t max_out[3] = { 1, 2, 1 }; // raw, proc, stall
    add_camera_metadata_entry(m, ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, max_out, 3);
    int32_t max_in = 0;
    add_camera_metadata_entry(m, ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS, &max_in, 1);
    uint8_t pipeline_depth = 4;
    add_camera_metadata_entry(m, ANDROID_REQUEST_PIPELINE_MAX_DEPTH, &pipeline_depth, 1);
    int32_t partial_cnt = 1;
    add_camera_metadata_entry(m, ANDROID_REQUEST_PARTIAL_RESULT_COUNT, &partial_cnt, 1);
    int32_t sync_max_latency = ANDROID_SYNC_MAX_LATENCY_PER_FRAME_CONTROL;
    add_camera_metadata_entry(m, ANDROID_SYNC_MAX_LATENCY, &sync_max_latency, 1);

    // Supported stream configurations (format, w, h, input/output)
    int32_t w0 = (int32_t)s.sensor_w, h0 = (int32_t)s.sensor_h;
    int32_t stream_cfgs[] = {
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, w0, h0, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 1280, 960, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 1280, 720, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 640, 480, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_PIXEL_FORMAT_YCbCr_420_888, w0, h0, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_PIXEL_FORMAT_YCbCr_420_888, 1280, 960, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_PIXEL_FORMAT_YCbCr_420_888, 1280, 720, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_PIXEL_FORMAT_YCbCr_420_888, 640, 480, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_PIXEL_FORMAT_BLOB, w0, h0, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_PIXEL_FORMAT_BLOB, 1280, 960, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_PIXEL_FORMAT_BLOB, 640, 480, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_PIXEL_FORMAT_RAW16, w0, h0, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
    };
    add_camera_metadata_entry(m, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS,
                              stream_cfgs, sizeof(stream_cfgs) / sizeof(int32_t));

    int64_t min_frame_dur[] = {
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, w0, h0, 33333333LL,
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 1280, 960, 33333333LL,
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 1280, 720, 33333333LL,
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 640, 480, 33333333LL,
        HAL_PIXEL_FORMAT_YCbCr_420_888, w0, h0, 33333333LL,
        HAL_PIXEL_FORMAT_YCbCr_420_888, 1280, 960, 33333333LL,
        HAL_PIXEL_FORMAT_YCbCr_420_888, 1280, 720, 33333333LL,
        HAL_PIXEL_FORMAT_YCbCr_420_888, 640, 480, 33333333LL,
        HAL_PIXEL_FORMAT_BLOB, w0, h0, 33333333LL,
        HAL_PIXEL_FORMAT_BLOB, 1280, 960, 33333333LL,
        HAL_PIXEL_FORMAT_BLOB, 640, 480, 33333333LL,
        HAL_PIXEL_FORMAT_RAW16, w0, h0, 33333333LL,
    };
    add_camera_metadata_entry(m, ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
                              min_frame_dur, sizeof(min_frame_dur) / sizeof(int64_t));

    int64_t stall_dur[] = {
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, w0, h0, 0LL,
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 1280, 960, 0LL,
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 1280, 720, 0LL,
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 640, 480, 0LL,
        HAL_PIXEL_FORMAT_YCbCr_420_888, w0, h0, 0LL,
        HAL_PIXEL_FORMAT_YCbCr_420_888, 1280, 960, 0LL,
        HAL_PIXEL_FORMAT_YCbCr_420_888, 1280, 720, 0LL,
        HAL_PIXEL_FORMAT_YCbCr_420_888, 640, 480, 0LL,
        HAL_PIXEL_FORMAT_BLOB, w0, h0, 50000000LL,
        HAL_PIXEL_FORMAT_BLOB, 1280, 960, 50000000LL,
        HAL_PIXEL_FORMAT_BLOB, 640, 480, 50000000LL,
        HAL_PIXEL_FORMAT_RAW16, w0, h0, 0LL,
    };
    add_camera_metadata_entry(m, ANDROID_SCALER_AVAILABLE_STALL_DURATIONS,
                              stall_dur, sizeof(stall_dur) / sizeof(int64_t));

    float max_zoom = 4.0f;
    add_camera_metadata_entry(m, ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, &max_zoom, 1);
    uint8_t crop_type = ANDROID_SCALER_CROPPING_TYPE_CENTER_ONLY;
    add_camera_metadata_entry(m, ANDROID_SCALER_CROPPING_TYPE, &crop_type, 1);

    // JPEG thumbnail sizes & max size
    int32_t thumb_sizes[] = { 0, 0, 320, 240 };
    add_camera_metadata_entry(m, ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, thumb_sizes, 4);
    int32_t max_jpeg = 4 * 1024 * 1024;
    add_camera_metadata_entry(m, ANDROID_JPEG_MAX_SIZE, &max_jpeg, 1);

    // Lens
    add_camera_metadata_entry(m, ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, &s.focal_len, 1);
    add_camera_metadata_entry(m, ANDROID_LENS_INFO_AVAILABLE_APERTURES, &s.aperture, 1);
    float min_focus = 0.0f, hyperfocal = 0.0f;
    add_camera_metadata_entry(m, ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, &min_focus, 1);
    add_camera_metadata_entry(m, ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, &hyperfocal, 1);
    uint8_t focus_cal = ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED;
    add_camera_metadata_entry(m, ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION, &focus_cal, 1);
    uint8_t ois[] = { ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF };
    add_camera_metadata_entry(m, ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION, ois, 1);
    float filter_densities[] = { 0.0f };
    add_camera_metadata_entry(m, ANDROID_LENS_INFO_AVAILABLE_FILTER_DENSITIES, filter_densities, 1);

    // 3A controls
    uint8_t ae_modes[] = { ANDROID_CONTROL_AE_MODE_OFF, ANDROID_CONTROL_AE_MODE_ON };
    uint8_t awb_modes[] = { ANDROID_CONTROL_AWB_MODE_OFF, ANDROID_CONTROL_AWB_MODE_AUTO };
    uint8_t af_modes[] = { ANDROID_CONTROL_AF_MODE_OFF };
    uint8_t ab_modes[] = { ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO, ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF };
    uint8_t ctrl_modes[] = { ANDROID_CONTROL_MODE_OFF, ANDROID_CONTROL_MODE_AUTO };
    uint8_t scene_modes[] = { ANDROID_CONTROL_SCENE_MODE_DISABLED };
    uint8_t effect_modes[] = { ANDROID_CONTROL_EFFECT_MODE_OFF };
    uint8_t stab_modes[] = { ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF };
    int32_t fps_ranges[] = { 15, 30, 30, 30 };
    int32_t ae_comp_range[] = { -6, 6 };
    camera_metadata_rational_t ae_comp_step = { 1, 3 };
    int32_t max_regions[] = { 0, 0, 0 };
    uint8_t lock_avail = ANDROID_CONTROL_AE_LOCK_AVAILABLE_FALSE;

    add_camera_metadata_entry(m, ANDROID_CONTROL_AE_AVAILABLE_MODES, ae_modes, 2);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AWB_AVAILABLE_MODES, awb_modes, 2);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AF_AVAILABLE_MODES, af_modes, 1);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES, ab_modes, 2);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AVAILABLE_MODES, ctrl_modes, 2);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AVAILABLE_SCENE_MODES, scene_modes, 1);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AVAILABLE_EFFECTS, effect_modes, 1);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES, stab_modes, 1);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, fps_ranges, 4);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AE_COMPENSATION_RANGE, ae_comp_range, 2);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AE_COMPENSATION_STEP, &ae_comp_step, 1);
    add_camera_metadata_entry(m, ANDROID_CONTROL_MAX_REGIONS, max_regions, 3);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AE_LOCK_AVAILABLE, &lock_avail, 1);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AWB_LOCK_AVAILABLE, &lock_avail, 1);

    uint8_t face_modes[] = { ANDROID_STATISTICS_FACE_DETECT_MODE_OFF };
    int32_t max_faces = 0;
    add_camera_metadata_entry(m, ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES, face_modes, 1);
    add_camera_metadata_entry(m, ANDROID_STATISTICS_INFO_MAX_FACE_COUNT, &max_faces, 1);

    uint8_t ab_m[] = { ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF };
    uint8_t nr_m[] = { ANDROID_NOISE_REDUCTION_MODE_OFF };
    uint8_t edge_m[] = { ANDROID_EDGE_MODE_OFF };
    add_camera_metadata_entry(m, ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES, ab_m, 1);
    add_camera_metadata_entry(m, ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES, nr_m, 1);
    add_camera_metadata_entry(m, ANDROID_EDGE_AVAILABLE_EDGE_MODES, edge_m, 1);

    int32_t req_keys[] = {
        ANDROID_CONTROL_MODE, ANDROID_CONTROL_CAPTURE_INTENT,
        ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
        ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, ANDROID_CONTROL_AE_ANTIBANDING_MODE,
        ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AF_MODE,
        ANDROID_FLASH_MODE, ANDROID_JPEG_QUALITY, ANDROID_JPEG_ORIENTATION,
        ANDROID_SCALER_CROP_REGION,
    };
    int32_t res_keys[] = {
        ANDROID_CONTROL_MODE, ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_STATE,
        ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_STATE,
        ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_STATE,
        ANDROID_FLASH_STATE, ANDROID_SENSOR_TIMESTAMP, ANDROID_LENS_STATE,
    };
    int32_t char_keys[] = {
        ANDROID_LENS_FACING, ANDROID_SENSOR_ORIENTATION,
        ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, ANDROID_FLASH_INFO_AVAILABLE,
        ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE,
        ANDROID_SENSOR_INFO_PHYSICAL_SIZE, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS,
        ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, ANDROID_SCALER_AVAILABLE_STALL_DURATIONS,
        ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES,
        ANDROID_JPEG_MAX_SIZE, ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS,
        ANDROID_LENS_INFO_AVAILABLE_APERTURES, ANDROID_CONTROL_AE_AVAILABLE_MODES,
        ANDROID_CONTROL_AWB_AVAILABLE_MODES, ANDROID_CONTROL_AF_AVAILABLE_MODES,
        ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
    };
    add_camera_metadata_entry(m, ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, req_keys, sizeof(req_keys)/4);
    add_camera_metadata_entry(m, ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, res_keys, sizeof(res_keys)/4);
    add_camera_metadata_entry(m, ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, char_keys, sizeof(char_keys)/4);

    sort_camera_metadata(m);
    return m;
}

static void probe_cameras_locked() {
    if (g_probed) return;
    g_probed = true;
    init_gamma_lut();

    int mfd = open("/dev/media0", O_RDWR);
    if (mfd < 0) {
        ALOGW("Cannot open /dev/media0: %s", strerror(errno));
        return;
    }

    std::vector<media_entity_desc> ents;
    uint32_t id = 0;
    while (ents.size() < 64) {
        media_entity_desc e{};
        e.id = id | MEDIA_ENT_ID_FLAG_NEXT;
        if (ioctl(mfd, MEDIA_IOC_ENUM_ENTITIES, &e) < 0) break;
        id = e.id;
        ents.push_back(e);
    }

    auto find_ent = [&](const std::string &name) -> const media_entity_desc * {
        for (const auto &e : ents)
            if (name == e.name) return &e;
        return nullptr;
    };

    int next_vfe = 0;
    for (const auto &e : ents) {
        if (e.type != MEDIA_ENT_T_V4L2_SUBDEV_SENSOR) continue;
        // Find linked csiphy
        media_links_enum le{};
        std::vector<media_link_desc> links(e.links ? e.links : 4);
        std::vector<media_pad_desc> pads(e.pads ? e.pads : 2);
        le.entity = e.id;
        le.pads = pads.data();
        le.links = links.data();
        if (ioctl(mfd, MEDIA_IOC_ENUM_LINKS, &le) < 0) continue;

        const media_entity_desc *csiphy = nullptr;
        for (uint32_t i = 0; i < e.links; i++) {
            for (const auto &cand : ents) {
                if (cand.id == links[i].sink.entity && strncmp(cand.name, "msm_csiphy", 10) == 0) {
                    csiphy = &cand;
                    break;
                }
            }
            if (csiphy) break;
        }
        if (!csiphy) continue;

        int vfe_idx = strstr(e.name, "s5kgw1") ? 0 :
                      strstr(e.name, "imx319") ? 2 : 1;
        (void)next_vfe;
        std::string csid_name = "msm_csid" + std::to_string(vfe_idx);
        std::string vfe_name  = "msm_vfe" + std::to_string(vfe_idx) + "_rdi0";
        std::string vid_name  = "msm_vfe" + std::to_string(vfe_idx) + "_video0";
        const media_entity_desc *csid = find_ent(csid_name);
        const media_entity_desc *vfe  = find_ent(vfe_name);
        const media_entity_desc *vid  = find_ent(vid_name);
        if (!csid || !vfe || !vid) continue;

        SensorSpec sp;
        sp.entity_name = e.name;
        sp.csiphy_name = csiphy->name;
        sp.csid_name   = csid->name;
        sp.vfe_name    = vfe->name;
        sp.csiphy_id   = csiphy->id;
        sp.csid_id     = csid->id;
        sp.vfe_id      = vfe->id;
        find_dev_by_devnum(e.dev.major, e.dev.minor, sp.sensor_dev);
        find_dev_by_devnum(csiphy->dev.major, csiphy->dev.minor, sp.csiphy_dev);
        find_dev_by_devnum(csid->dev.major, csid->dev.minor, sp.csid_dev);
        find_dev_by_devnum(vfe->dev.major, vfe->dev.minor, sp.vfe_dev);
        find_dev_by_devnum(vid->dev.major, vid->dev.minor, sp.video_dev);

        if (strstr(e.name, "s5kgw1")) {
            sp.facing = CAMERA_FACING_BACK;
            sp.orientation = 90;
            sp.sensor_w = 4608; sp.sensor_h = 3456;
            sp.full_w = 4608; sp.full_h = 3456;
            sp.mbus_code = MEDIA_BUS_FMT_SGRBG10_1X10;
            sp.v4l2_pixfmt = V4L2_PIX_FMT_SGRBG10P;
            sp.bayer = BAYER_GBRG; /* 0x0101=0x03 H+V flip turns GRBG -> GBRG */
            sp.focal_len = 4.7f; sp.aperture = 1.8f;
        } else if (strstr(e.name, "imx319")) {
            sp.facing = CAMERA_FACING_BACK;
            sp.orientation = 90;
            sp.sensor_w = 1640; sp.sensor_h = 1232;
            sp.full_w = 3280; sp.full_h = 2464;
            sp.mbus_code = MEDIA_BUS_FMT_SRGGB10_1X10;
            sp.v4l2_pixfmt = V4L2_PIX_FMT_SRGGB10P;
            sp.bayer = BAYER_RGGB;
            sp.focal_len = 2.2f; sp.aperture = 2.2f;
        } else if (strstr(e.name, "s5k3m5sx")) {
            sp.facing = CAMERA_FACING_BACK;
            sp.orientation = 90;
            sp.sensor_w = 2104; sp.sensor_h = 1560;
            sp.full_w = 4208; sp.full_h = 3120;
            sp.mbus_code = MEDIA_BUS_FMT_SGRBG10_1X10;
            sp.v4l2_pixfmt = V4L2_PIX_FMT_SGRBG10P;
            sp.bayer = BAYER_GRBG;
            sp.focal_len = 9.4f; sp.aperture = 2.5f;
        } else if (strstr(e.name, "imx471")) {
            sp.facing = CAMERA_FACING_FRONT;
            sp.orientation = 270;
            sp.sensor_w = 2304; sp.sensor_h = 1728;
            sp.full_w = 4608; sp.full_h = 3456;
            sp.mbus_code = MEDIA_BUS_FMT_SRGGB10_1X10;
            sp.v4l2_pixfmt = V4L2_PIX_FMT_SRGGB10P;
            sp.bayer = BAYER_BGGR; /* 0x0101=0x03 H+V flip turns RGGB -> BGGR */
            sp.focal_len = 3.5f; sp.aperture = 2.0f;
        } else {
            sp.facing = CAMERA_FACING_BACK;
            sp.orientation = 90;
            sp.sensor_w = 1280; sp.sensor_h = 720;
            sp.mbus_code = MEDIA_BUS_FMT_SRGGB10_1X10;
            sp.v4l2_pixfmt = V4L2_PIX_FMT_SRGGB10P;
            sp.bayer = BAYER_RGGB;
        }

        sp.static_meta = build_static_metadata(sp);
        ALOGI("Discovered camera %zu: %s (%s -> %s -> %s -> %s) %ux%u",
              g_cameras.size(), sp.entity_name.c_str(), sp.csiphy_name.c_str(),
              sp.csid_name.c_str(), sp.vfe_name.c_str(), sp.video_dev.c_str(),
              sp.sensor_w, sp.sensor_h);
        g_cameras.push_back(sp);
    }
    close(mfd);

    // Order cameras per Android Camera2 convention:
    // ID 0 = Back 1x Main (s5kgw1), ID 1 = Front (imx471),
    // ID 2 = Back 0.5x Ultrawide (imx319), ID 3 = Back 2x Tele (s5k3m5sx)
    std::stable_sort(g_cameras.begin(), g_cameras.end(), [](const SensorSpec &a, const SensorSpec &b) {
        auto rank = [](const SensorSpec &s) {
            if (s.entity_name.find("s5kgw1") != std::string::npos) return 0;
            if (s.facing == CAMERA_FACING_FRONT) return 1;
            if (s.entity_name.find("imx319") != std::string::npos) return 2;
            if (s.entity_name.find("s5k3m5sx") != std::string::npos) return 3;
            return 4;
        };
        return rank(a) < rank(b);
    });
    for (size_t i = 0; i < g_cameras.size(); i++) {
        ALOGI("Final camera ID %zu: %s (%s) %ux%u", i, g_cameras[i].entity_name.c_str(),
              g_cameras[i].facing == CAMERA_FACING_FRONT ? "FRONT" : "BACK",
              g_cameras[i].sensor_w, g_cameras[i].sensor_h);
    }
}

// True 10-bit MIPI RAW10P -> uint16_t raw10 (0..1023) + 2x2 box-averaged RGB24 debayer + Grey-World AWB + Gamma
static void debayer_raw10p_to_rgb(const uint8_t *raw, uint32_t raw_bpl,
                                  uint32_t w, uint32_t h, BayerOrder order,
                                  std::vector<uint16_t> &raw10,
                                  std::vector<uint8_t> &rgb,
                                  uint32_t &out_w, uint32_t &out_h,
                                  float &g_r, float &g_b, float &avg_luma) {
    // For high-res 16MP (4608x3456), 2x2 box-averaged debayer -> 2304x1728 RGB (4x oversampled, low-noise!)
    bool half = (w >= 4000);
    out_w = half ? (w / 2) : w;
    out_h = half ? (h / 2) : h;
    raw10.resize((size_t)w * h);
    rgb.resize((size_t)out_w * out_h * 3);

    // Unpack ALL 10 bits of every 4 pixels from 5 MIPI RAW10P bytes (preserving LSBs in src[4]!)
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *src = raw + (size_t)y * raw_bpl;
        uint16_t *dst = raw10.data() + (size_t)y * w;
        uint32_t x = 0;
        for (; x + 3 < w; x += 4) {
            uint8_t lsb = src[4];
            dst[x + 0] = ((uint16_t)src[0] << 2) | ((lsb >> 0) & 3);
            dst[x + 1] = ((uint16_t)src[1] << 2) | ((lsb >> 2) & 3);
            dst[x + 2] = ((uint16_t)src[2] << 2) | ((lsb >> 4) & 3);
            dst[x + 3] = ((uint16_t)src[3] << 2) | ((lsb >> 6) & 3);
            src += 5;
        }
    }

    auto bayer_quad = [&](const uint16_t *a, const uint16_t *b, uint32_t x, int &R, int &G, int &B) {
        int p00 = std::max(0, (int)a[x]     - 64);
        int p01 = std::max(0, (int)a[x + 1] - 64);
        int p10 = std::max(0, (int)b[x]     - 64);
        int p11 = std::max(0, (int)b[x + 1] - 64);
        switch (order) {
            case BAYER_RGGB: R = p00; G = (p01 + p10) >> 1; B = p11; break;
            case BAYER_GRBG: G = (p00 + p11) >> 1; R = p01; B = p10; break;
            case BAYER_GBRG: G = (p00 + p11) >> 1; B = p01; R = p10; break;
            default:         B = p00; G = (p01 + p10) >> 1; R = p11; break;
        }
    };

    uint64_t sum_r = 1, sum_g = 1, sum_b = 1;
    uint32_t step = half ? 4 : 2;
    for (uint32_t y = 0; y + (step - 1) < h; y += step) {
        const uint16_t *r0 = raw10.data() + (size_t)y * w;
        const uint16_t *r1 = r0 + w;
        uint32_t oy = half ? (y / 2) : y;
        uint8_t *o0 = rgb.data() + (size_t)oy * out_w * 3;
        uint8_t *o1 = o0 + out_w * 3;
        if (half) {
            const uint16_t *r2 = r1 + w;
            const uint16_t *r3 = r2 + w;
            for (uint32_t x = 0; x + 3 < w; x += 4) {
                int cR0, cG0, cB0, cR1, cG1, cB1, cR2, cG2, cB2, cR3, cG3, cB3;
                bayer_quad(r0, r1, x,     cR0, cG0, cB0);
                bayer_quad(r0, r1, x + 2, cR1, cG1, cB1);
                bayer_quad(r2, r3, x,     cR2, cG2, cB2);
                bayer_quad(r2, r3, x + 2, cR3, cG3, cB3);
                // 4-quad average (2x SNR improvement, zero 4x4 aliasing!) + 10-bit -> 8-bit
                int R = (cR0 + cR1 + cR2 + cR3) >> 4;
                int G = (cG0 + cG1 + cG2 + cG3) >> 4;
                int B = (cB0 + cB1 + cB2 + cB3) >> 4;
                sum_r += R; sum_g += G; sum_b += B;

                int rr = (int)(R * g_r * 1.15f); if (rr > 255) rr = 255;
                int gg = (int)(G * 1.15f);       if (gg > 255) gg = 255;
                int bb = (int)(B * g_b * 1.15f); if (bb > 255) bb = 255;
                uint8_t cr = g_gamma_lut[rr], cg = g_gamma_lut[gg], cb = g_gamma_lut[bb];

                o0[0] = cr; o0[1] = cg; o0[2] = cb;
                o0[3] = cr; o0[4] = cg; o0[5] = cb;
                o1[0] = cr; o1[1] = cg; o1[2] = cb;
                o1[3] = cr; o1[4] = cg; o1[5] = cb;
                o0 += 6; o1 += 6;
            }
        } else {
            for (uint32_t x = 0; x + 1 < w; x += 2) {
                int R, G, B;
                bayer_quad(r0, r1, x, R, G, B);
                R >>= 2; G >>= 2; B >>= 2;
                sum_r += R; sum_g += G; sum_b += B;

                int rr = (int)(R * g_r * 1.15f); if (rr > 255) rr = 255;
                int gg = (int)(G * 1.15f);       if (gg > 255) gg = 255;
                int bb = (int)(B * g_b * 1.15f); if (bb > 255) bb = 255;
                uint8_t cr = g_gamma_lut[rr], cg = g_gamma_lut[gg], cb = g_gamma_lut[bb];

                o0[0] = cr; o0[1] = cg; o0[2] = cb;
                o0[3] = cr; o0[4] = cg; o0[5] = cb;
                o1[0] = cr; o1[1] = cg; o1[2] = cb;
                o1[3] = cr; o1[4] = cg; o1[5] = cb;
                o0 += 6; o1 += 6;
            }
        }
    }

    // Smooth grey-world AWB update
    float target_r = std::clamp((float)sum_g / (float)sum_r, 0.8f, 2.5f);
    float target_b = std::clamp((float)sum_g / (float)sum_b, 0.8f, 2.5f);
    g_r = g_r * 0.85f + target_r * 0.15f;
    g_b = g_b * 0.85f + target_b * 0.15f;
    avg_luma = (float)sum_g / (float)((w / step) * (h / step));
}

static void write_rgb_to_gralloc(const uint8_t *rgb, uint32_t sw, uint32_t sh,
                                 const uint16_t *raw10, uint32_t raw_w, uint32_t raw_h,
                                 const camera3_stream_buffer_t &sb, int jpeg_quality,
                                 int jpeg_orientation, const int32_t crop[4]) {
    if (!sb.buffer || !*sb.buffer) return;
    cros_gralloc_handle_t hnd = reinterpret_cast<cros_gralloc_handle_t>(*sb.buffer);
    int fd = hnd->fds[0];
    if (fd < 0) return;

    struct stat st{};
    size_t st_sz = (fstat(fd, &st) == 0 && st.st_size > 0) ? (size_t)st.st_size : 0;
    size_t map_sz = st_sz ? st_sz : (hnd->total_size ? (size_t)hnd->total_size : (size_t)(hnd->strides[0] * hnd->height * 2));
    if (map_sz == 0) return;

    static bool logged_once = false;
    if (!logged_once) {
        logged_once = true;
        ALOGI("gralloc buf: numFds=%d numInts=%d fd=%d st_sz=%zu total_sz=%llu magic=0x%x w=%u h=%u fmt=0x%x str=%u/%u off=%u/%u",
              hnd->numFds, hnd->numInts, fd, st_sz, (unsigned long long)hnd->total_size,
              hnd->magic, hnd->width, hnd->height, hnd->format,
              hnd->strides[0], hnd->strides[1], hnd->offsets[0], hnd->offsets[1]);
    }

    struct dma_buf_sync sync_start = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
    ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync_start);

    uint8_t *base = (uint8_t *)mmap(nullptr, map_sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        ALOGE("mmap gralloc fd=%d sz=%zu failed: %s", fd, map_sz, strerror(errno));
        return;
    }

    uint32_t dw = sb.stream->width;
    uint32_t dh = sb.stream->height;

    // Map active-array SCALER_CROP_REGION (in raw_w x raw_h coords) into rgb (sw x sh) coords
    uint32_t cx = 0, cy = 0, cw = sw, ch = sh;
    if (crop && crop[2] > 0 && crop[3] > 0 && raw_w > 0 && raw_h > 0) {
        cx = (uint32_t)std::clamp<int64_t>((int64_t)crop[0] * sw / raw_w, 0, sw - 1);
        cy = (uint32_t)std::clamp<int64_t>((int64_t)crop[1] * sh / raw_h, 0, sh - 1);
        cw = (uint32_t)std::clamp<int64_t>((int64_t)crop[2] * sw / raw_w, 1, sw - cx);
        ch = (uint32_t)std::clamp<int64_t>((int64_t)crop[3] * sh / raw_h, 1, sh - cy);
    }

    if (sb.stream->format == HAL_PIXEL_FORMAT_RAW16) {
        uint32_t stride_px = (hnd->strides[0] ? hnd->strides[0] : dw * 2) / 2;
        uint16_t *dst16 = reinterpret_cast<uint16_t *>(base + hnd->offsets[0]);
        for (uint32_t y = 0; y < dh && y < raw_h; y++) {
            const uint16_t *srow = raw10 + (size_t)y * raw_w;
            uint16_t *drow = dst16 + (size_t)y * stride_px;
            memcpy(drow, srow, std::min(dw, raw_w) * sizeof(uint16_t));
        }
    } else if (sb.stream->format == HAL_PIXEL_FORMAT_BLOB) {
        int rot_deg = ((jpeg_orientation % 360) + 360) % 360;
        std::vector<uint8_t> rot_buf;
        const uint8_t *enc_rgb = rgb;
        uint32_t enc_w = sw, enc_h = sh;
        if (rot_deg == 90) {
            enc_w = sh; enc_h = sw;
            rot_buf.resize((size_t)enc_w * enc_h * 3);
            for (uint32_t y = 0; y < sh; y++) {
                for (uint32_t x = 0; x < sw; x++) {
                    const uint8_t *sp = rgb + ((size_t)y * sw + x) * 3;
                    uint8_t *dp = rot_buf.data() + ((size_t)x * enc_w + (sh - 1 - y)) * 3;
                    dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                }
            }
            enc_rgb = rot_buf.data();
        } else if (rot_deg == 270) {
            enc_w = sh; enc_h = sw;
            rot_buf.resize((size_t)enc_w * enc_h * 3);
            for (uint32_t y = 0; y < sh; y++) {
                for (uint32_t x = 0; x < sw; x++) {
                    const uint8_t *sp = rgb + ((size_t)y * sw + x) * 3;
                    uint8_t *dp = rot_buf.data() + ((size_t)(sw - 1 - x) * enc_w + y) * 3;
                    dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                }
            }
            enc_rgb = rot_buf.data();
        } else if (rot_deg == 180) {
            rot_buf.resize((size_t)sw * sh * 3);
            for (uint32_t y = 0; y < sh; y++) {
                for (uint32_t x = 0; x < sw; x++) {
                    const uint8_t *sp = rgb + ((size_t)y * sw + x) * 3;
                    uint8_t *dp = rot_buf.data() + ((size_t)(sh - 1 - y) * sw + (sw - 1 - x)) * 3;
                    dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                }
            }
            enc_rgb = rot_buf.data();
        }
        ALOGI("JPEG encode %ux%u (rot=%d -> %ux%u q=%d)", sw, sh, rot_deg, enc_w, enc_h, jpeg_quality);

        struct jpeg_compress_struct cinfo;
        struct jpeg_error_mgr jerr;
        cinfo.err = jpeg_std_error(&jerr);
        jpeg_create_compress(&cinfo);

        unsigned char *jbuf = nullptr;
        unsigned long jsize = 0;
        jpeg_mem_dest(&cinfo, &jbuf, &jsize);
        cinfo.image_width = enc_w;
        cinfo.image_height = enc_h;
        cinfo.input_components = 3;
        cinfo.in_color_space = JCS_RGB;
        jpeg_set_defaults(&cinfo);
        jpeg_set_quality(&cinfo, jpeg_quality, TRUE);
        jpeg_start_compress(&cinfo, TRUE);
        while (cinfo.next_scanline < cinfo.image_height) {
            JSAMPROW row = (JSAMPROW)(enc_rgb + cinfo.next_scanline * enc_w * 3);
            jpeg_write_scanlines(&cinfo, &row, 1);
        }
        jpeg_finish_compress(&cinfo);
        jpeg_destroy_compress(&cinfo);

        size_t max_payload = map_sz > sizeof(camera3_jpeg_blob_t) ? map_sz - sizeof(camera3_jpeg_blob_t) : 0;
        size_t copy_sz = std::min((size_t)jsize, max_payload);
        if (jbuf && copy_sz > 0) {
            memcpy(base, jbuf, copy_sz);
            camera3_jpeg_blob_t blob;
            blob.jpeg_blob_id = CAMERA3_JPEG_BLOB_ID;
            blob.jpeg_size = (uint32_t)copy_sz;
            memcpy(base + map_sz - sizeof(camera3_jpeg_blob_t), &blob, sizeof(blob));
        }
        free(jbuf);
    } else if (hnd->format == DRM_FORMAT_ABGR8888 || hnd->format == DRM_FORMAT_XBGR8888 ||
               hnd->format == DRM_FORMAT_ARGB8888) {
        uint32_t stride = hnd->strides[0];
        for (uint32_t y = 0; y < dh; y++) {
            uint32_t sy = cy + (y * ch) / dh;
            uint8_t *dst = base + hnd->offsets[0] + y * stride;
            const uint8_t *srow = rgb + sy * sw * 3;
            for (uint32_t x = 0; x < dw; x++) {
                uint32_t sx = cx + (x * cw) / dw;
                const uint8_t *p = srow + sx * 3;
                dst[x * 4 + 0] = p[0];
                dst[x * 4 + 1] = p[1];
                dst[x * 4 + 2] = p[2];
                dst[x * 4 + 3] = 255;
            }
        }
    } else {
        // NV12 / NV21 / YCbCr_420_888
        bool is_nv21 = (hnd->format == DRM_FORMAT_NV21);
        uint32_t y_stride = hnd->strides[0] ? hnd->strides[0] : dw;
        uint32_t uv_stride = hnd->strides[1] ? hnd->strides[1] : y_stride;
        uint8_t *y_plane = base + hnd->offsets[0];
        uint8_t *uv_plane = base + (hnd->offsets[1] ? hnd->offsets[1] : (size_t)y_stride * hnd->height);

        for (uint32_t y = 0; y < dh; y++) {
            uint32_t sy = cy + (y * ch) / dh;
            uint8_t *ydst = y_plane + y * y_stride;
            uint8_t *uvdst = (y % 2 == 0) ? (uv_plane + (y / 2) * uv_stride) : nullptr;
            const uint8_t *srow = rgb + sy * sw * 3;
            for (uint32_t x = 0; x < dw; x++) {
                uint32_t sx = cx + (x * cw) / dw;
                const uint8_t *p = srow + sx * 3;
                int R = p[0], G = p[1], B = p[2];
                int Y = ((66 * R + 129 * G + 25 * B + 128) >> 8) + 16;
                ydst[x] = (uint8_t)std::clamp(Y, 0, 255);
                if (uvdst && (x % 2 == 0)) {
                    int U = ((-38 * R - 74 * G + 112 * B + 128) >> 8) + 128;
                    int V = ((112 * R - 94 * G - 18 * B + 128) >> 8) + 128;
                    uint8_t cu = (uint8_t)std::clamp(U, 0, 255);
                    uint8_t cv = (uint8_t)std::clamp(V, 0, 255);
                    if (is_nv21) { uvdst[x] = cv; uvdst[x + 1] = cu; }
                    else         { uvdst[x] = cu; uvdst[x + 1] = cv; }
                }
            }
        }
    }

    munmap(base, map_sz);
    struct dma_buf_sync sync_end = { DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE };
    ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync_end);
}

struct PendingReq {
    uint32_t frame_number;
    std::vector<camera3_stream_buffer_t> out_bufs;
    int jpeg_quality = 90;
    int jpeg_orientation = 0;
    int32_t crop[4] = { 0, 0, 0, 0 };
};

struct JikkaCamDevice {
    camera3_device_t dev{};
    int cam_id = 0;
    SensorSpec spec;
    const camera3_callback_ops_t *cb = nullptr;

    int vfd = -1;
    void *vbufs[4] = {};
    uint32_t vlens[4] = {};
    uint32_t raw_bpl = 0;
    bool streaming = false;

    std::mutex mtx;
    std::condition_variable cv;
    std::queue<PendingReq> req_q;
    std::thread worker;
    std::atomic<bool> stop_worker{false};

    camera_metadata_t *templates[CAMERA3_TEMPLATE_COUNT] = {};
    float awb_r = 1.4f, awb_b = 1.4f;
    int32_t cur_exp = 1200;
    int32_t cur_gain = 128;
    int last_jpeg_orientation = 0;

    static int set_subdev_fmt(const std::string &path, uint32_t pad, uint32_t w, uint32_t h, uint32_t code) {
        int fd = open(path.c_str(), O_RDWR);
        if (fd < 0) return -1;
        v4l2_subdev_format fmt{};
        fmt.which = V4L2_SUBDEV_FORMAT_ACTIVE;
        fmt.pad = pad;
        fmt.format.width = w;
        fmt.format.height = h;
        fmt.format.code = code;
        fmt.format.field = V4L2_FIELD_NONE;
        int r = ioctl(fd, VIDIOC_SUBDEV_S_FMT, &fmt);
        close(fd);
        return r;
    }

    bool start_v4l2() {
        if (streaming) return true;
        int mfd = open("/dev/media0", O_RDWR);
        if (mfd < 0) { ALOGE("open /dev/media0 failed"); return false; }

        // Clear any stale mutable CSIPHY->CSID or CSID->VFE links (never touch sensor->CSIPHY links!)
        {
            media_entity_desc ent{};
            ent.id = MEDIA_ENT_ID_FLAG_NEXT;
            while (ioctl(mfd, MEDIA_IOC_ENUM_ENTITIES, &ent) == 0) {
                if (ent.links > 0 &&
                    (strncmp(ent.name, "msm_csiphy", 10) == 0 || strncmp(ent.name, "msm_csid", 8) == 0)) {
                    std::vector<media_pad_desc> pads(ent.pads);
                    std::vector<media_link_desc> links(ent.links);
                    media_links_enum le{};
                    le.entity = ent.id;
                    le.pads = pads.data();
                    le.links = links.data();
                    if (ioctl(mfd, MEDIA_IOC_ENUM_LINKS, &le) == 0) {
                        for (uint32_t i = 0; i < ent.links; i++) {
                            if ((links[i].flags & MEDIA_LNK_FL_ENABLED) &&
                                !(links[i].flags & MEDIA_LNK_FL_IMMUTABLE)) {
                                links[i].flags &= ~MEDIA_LNK_FL_ENABLED;
                                ioctl(mfd, MEDIA_IOC_SETUP_LINK, &links[i]);
                            }
                        }
                    }
                }
                ent.id |= MEDIA_ENT_ID_FLAG_NEXT;
            }
        }

        media_link_desc l1{};
        l1.source = { spec.csiphy_id, 1, MEDIA_PAD_FL_SOURCE };
        l1.sink   = { spec.csid_id,   0, MEDIA_PAD_FL_SINK };
        l1.flags  = MEDIA_LNK_FL_ENABLED;
        ioctl(mfd, MEDIA_IOC_SETUP_LINK, &l1);

        media_link_desc l2{};
        l2.source = { spec.csid_id, 1, MEDIA_PAD_FL_SOURCE };
        l2.sink   = { spec.vfe_id,  0, MEDIA_PAD_FL_SINK };
        l2.flags  = MEDIA_LNK_FL_ENABLED;
        ioctl(mfd, MEDIA_IOC_SETUP_LINK, &l2);
        close(mfd);

        uint32_t w = spec.sensor_w, h = spec.sensor_h, c = spec.mbus_code;
        set_subdev_fmt(spec.sensor_dev, 0, w, h, c);
        set_subdev_fmt(spec.csiphy_dev, 0, w, h, c);
        set_subdev_fmt(spec.csiphy_dev, 1, w, h, c);
        set_subdev_fmt(spec.csid_dev,   0, w, h, c);
        set_subdev_fmt(spec.csid_dev,   1, w, h, c);
        set_subdev_fmt(spec.vfe_dev,    0, w, h, c);
        set_subdev_fmt(spec.vfe_dev,    1, w, h, c);

        vfd = open(spec.video_dev.c_str(), O_RDWR);
        if (vfd < 0) { ALOGE("open %s failed: %s", spec.video_dev.c_str(), strerror(errno)); return false; }

        v4l2_format vf{};
        vf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        vf.fmt.pix_mp.width = w;
        vf.fmt.pix_mp.height = h;
        vf.fmt.pix_mp.pixelformat = spec.v4l2_pixfmt;
        vf.fmt.pix_mp.num_planes = 1;
        if (ioctl(vfd, VIDIOC_S_FMT, &vf) < 0) {
            ALOGE("VIDIOC_S_FMT failed: %s", strerror(errno));
            close(vfd); vfd = -1; return false;
        }
        raw_bpl = vf.fmt.pix_mp.plane_fmt[0].bytesperline;

        v4l2_requestbuffers req{};
        req.count = 4;
        req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        req.memory = V4L2_MEMORY_MMAP;
        if (ioctl(vfd, VIDIOC_REQBUFS, &req) < 0) {
            close(vfd); vfd = -1; return false;
        }
        for (int i = 0; i < 4; i++) {
            v4l2_plane pl{};
            v4l2_buffer b{};
            b.type = req.type; b.memory = req.memory; b.index = i; b.length = 1; b.m.planes = &pl;
            if (ioctl(vfd, VIDIOC_QUERYBUF, &b) < 0) { stop_v4l2(); return false; }
            vlens[i] = pl.length;
            vbufs[i] = mmap(nullptr, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, vfd, pl.m.mem_offset);
            if (vbufs[i] == MAP_FAILED) { vbufs[i] = nullptr; stop_v4l2(); return false; }
            if (ioctl(vfd, VIDIOC_QBUF, &b) < 0) { stop_v4l2(); return false; }
        }
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        if (ioctl(vfd, VIDIOC_STREAMON, &type) < 0) {
            ALOGE("VIDIOC_STREAMON failed: %s", strerror(errno));
            stop_v4l2(); return false;
        }
        streaming = true;
        ALOGI("Camera %d (%s) V4L2 streaming %ux%u bpl=%u OK", cam_id, spec.entity_name.c_str(), w, h, raw_bpl);
        return true;
    }

    void stop_v4l2() {
        if (vfd >= 0) {
            if (streaming) {
                int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
                ioctl(vfd, VIDIOC_STREAMOFF, &type);
            }
            for (int i = 0; i < 4; i++) {
                if (vbufs[i]) { munmap(vbufs[i], vlens[i]); vbufs[i] = nullptr; }
            }
            close(vfd);
            vfd = -1;
        }
        if (streaming) {
            int mfd = open("/dev/media0", O_RDWR);
            if (mfd >= 0) {
                media_link_desc l1{};
                l1.source = { spec.csiphy_id, 1, MEDIA_PAD_FL_SOURCE };
                l1.sink   = { spec.csid_id,   0, MEDIA_PAD_FL_SINK };
                l1.flags  = 0;
                ioctl(mfd, MEDIA_IOC_SETUP_LINK, &l1);
                media_link_desc l2{};
                l2.source = { spec.csid_id, 1, MEDIA_PAD_FL_SOURCE };
                l2.sink   = { spec.vfe_id,  0, MEDIA_PAD_FL_SINK };
                l2.flags  = 0;
                ioctl(mfd, MEDIA_IOC_SETUP_LINK, &l2);
                close(mfd);
            }
        }
        streaming = false;
    }

    void update_ae(float avg_luma) {
        if (avg_luma < 1.0f) avg_luma = 1.0f;
        if (avg_luma > 35.0f && avg_luma < 75.0f) return;
        float ratio = 52.0f / avg_luma;
        ratio = std::clamp(ratio, 0.8f, 1.25f);
        int32_t next_exp = std::clamp((int32_t)(cur_exp * ratio), 64, 4800);
        int32_t next_gain = cur_gain;
        if (next_exp >= 4700 && ratio > 1.05f)
            next_gain = std::clamp((int32_t)(cur_gain * ratio), 0, 900);
        else if (next_exp < 2000 && cur_gain > 64 && ratio < 0.95f)
            next_gain = std::clamp((int32_t)(cur_gain * ratio), 0, 900);

        if (next_exp != cur_exp || next_gain != cur_gain) {
            int sfd = open(spec.sensor_dev.c_str(), O_RDWR);
            if (sfd >= 0) {
                if (next_exp != cur_exp) {
                    v4l2_control c{ V4L2_CID_EXPOSURE, next_exp };
                    if (ioctl(sfd, VIDIOC_S_CTRL, &c) == 0) cur_exp = next_exp;
                }
                if (next_gain != cur_gain) {
                    v4l2_control c{ V4L2_CID_ANALOGUE_GAIN, next_gain };
                    if (ioctl(sfd, VIDIOC_S_CTRL, &c) == 0) cur_gain = next_gain;
                }
                close(sfd);
            }
        }
    }

    void worker_loop() {
        std::vector<uint16_t> raw10;
        std::vector<uint8_t> rgb;
        int frame_cnt = 0;
        while (!stop_worker) {
            PendingReq req;
            {
                std::unique_lock<std::mutex> lk(mtx);
                cv.wait(lk, [&] { return stop_worker || !req_q.empty(); });
                if (stop_worker) break;
                req = std::move(req_q.front());
                req_q.pop();
            }

            if (!streaming) start_v4l2();

            uint64_t ts = now_ns();
            bool got_frame = false;
            uint32_t rgb_w = spec.sensor_w, rgb_h = spec.sensor_h;
            if (streaming && vfd >= 0) {
                fd_set fds; FD_ZERO(&fds); FD_SET(vfd, &fds);
                timeval tv{ 0, 250000 };
                if (select(vfd + 1, &fds, nullptr, nullptr, &tv) > 0) {
                    v4l2_plane pl{};
                    v4l2_buffer b{};
                    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
                    b.memory = V4L2_MEMORY_MMAP;
                    b.length = 1;
                    b.m.planes = &pl;
                    if (ioctl(vfd, VIDIOC_DQBUF, &b) == 0) {
                        float avg_luma = 50.0f;
                        debayer_raw10p_to_rgb((const uint8_t *)vbufs[b.index], raw_bpl,
                                              spec.sensor_w, spec.sensor_h, spec.bayer,
                                              raw10, rgb, rgb_w, rgb_h, awb_r, awb_b, avg_luma);
                        if (++frame_cnt == 1)
                            ALOGI("Camera %d (%s) first frame dequeued OK (luma=%.1f)", cam_id, spec.entity_name.c_str(), avg_luma);
                        if ((frame_cnt % 4) == 0) update_ae(avg_luma);
                        ioctl(vfd, VIDIOC_QBUF, &b);
                        got_frame = true;
                    }
                }
            }

            if (cb) {
                camera3_notify_msg_t msg{};
                msg.type = CAMERA3_MSG_SHUTTER;
                msg.message.shutter.frame_number = req.frame_number;
                msg.message.shutter.timestamp = ts;
                cb->notify(cb, &msg);
            }

            for (auto &sb : req.out_bufs) {
                if (sb.acquire_fence >= 0) { close(sb.acquire_fence); sb.acquire_fence = -1; }
                sb.release_fence = -1;
                if (got_frame) {
                    write_rgb_to_gralloc(rgb.data(), rgb_w, rgb_h,
                                         raw10.data(), spec.sensor_w, spec.sensor_h,
                                         sb, req.jpeg_quality, req.jpeg_orientation, req.crop);
                    sb.status = CAMERA3_BUFFER_STATUS_OK;
                } else {
                    sb.status = CAMERA3_BUFFER_STATUS_ERROR;
                }
            }

            camera_metadata_t *res_meta = allocate_camera_metadata(24, 512);
            uint8_t ae_s = ANDROID_CONTROL_AE_STATE_CONVERGED;
            uint8_t awb_s = ANDROID_CONTROL_AWB_STATE_CONVERGED;
            uint8_t af_s = ANDROID_CONTROL_AF_STATE_INACTIVE;
            uint8_t fl_s = ANDROID_FLASH_STATE_UNAVAILABLE;
            uint8_t ln_s = ANDROID_LENS_STATE_STATIONARY;
            uint8_t cm = ANDROID_CONTROL_MODE_AUTO;
            uint8_t aem = ANDROID_CONTROL_AE_MODE_ON;
            uint8_t awbm = ANDROID_CONTROL_AWB_MODE_AUTO;
            uint8_t afm = ANDROID_CONTROL_AF_MODE_OFF;
            int64_t tsi = (int64_t)ts;
            int64_t exp_ns = 33000000LL;
            int32_t iso = 200;
            add_camera_metadata_entry(res_meta, ANDROID_SENSOR_TIMESTAMP, &tsi, 1);
            add_camera_metadata_entry(res_meta, ANDROID_SENSOR_EXPOSURE_TIME, &exp_ns, 1);
            add_camera_metadata_entry(res_meta, ANDROID_SENSOR_FRAME_DURATION, &exp_ns, 1);
            add_camera_metadata_entry(res_meta, ANDROID_SENSOR_SENSITIVITY, &iso, 1);
            add_camera_metadata_entry(res_meta, ANDROID_CONTROL_MODE, &cm, 1);
            add_camera_metadata_entry(res_meta, ANDROID_CONTROL_AE_MODE, &aem, 1);
            add_camera_metadata_entry(res_meta, ANDROID_CONTROL_AE_STATE, &ae_s, 1);
            add_camera_metadata_entry(res_meta, ANDROID_CONTROL_AWB_MODE, &awbm, 1);
            add_camera_metadata_entry(res_meta, ANDROID_CONTROL_AWB_STATE, &awb_s, 1);
            add_camera_metadata_entry(res_meta, ANDROID_CONTROL_AF_MODE, &afm, 1);
            add_camera_metadata_entry(res_meta, ANDROID_CONTROL_AF_STATE, &af_s, 1);
            add_camera_metadata_entry(res_meta, ANDROID_FLASH_STATE, &fl_s, 1);
            add_camera_metadata_entry(res_meta, ANDROID_LENS_STATE, &ln_s, 1);
            int32_t jori = req.jpeg_orientation;
            add_camera_metadata_entry(res_meta, ANDROID_JPEG_ORIENTATION, &jori, 1);
            sort_camera_metadata(res_meta);

            if (cb) {
                camera3_capture_result_t res{};
                res.frame_number = req.frame_number;
                res.result = res_meta;
                res.num_output_buffers = (uint32_t)req.out_bufs.size();
                res.output_buffers = req.out_bufs.data();
                res.partial_result = 1;
                cb->process_capture_result(cb, &res);
            }
            free_camera_metadata(res_meta);
        }
        stop_v4l2();
    }
};

static int cam3_initialize(const camera3_device_t *d, const camera3_callback_ops_t *cb) {
    auto *c = reinterpret_cast<JikkaCamDevice *>(const_cast<camera3_device_t *>(d));
    c->cb = cb;
    c->stop_worker = false;
    c->worker = std::thread(&JikkaCamDevice::worker_loop, c);
    return 0;
}

static int cam3_configure_streams(const camera3_device_t *d, camera3_stream_configuration_t *cfg) {
    auto *c = reinterpret_cast<JikkaCamDevice *>(const_cast<camera3_device_t *>(d));
    for (uint32_t i = 0; i < cfg->num_streams; i++) {
        camera3_stream_t *s = cfg->streams[i];
        s->max_buffers = 4;
        s->usage |= GRALLOC_USAGE_SW_WRITE_OFTEN;
        if (s->format == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED)
            s->format = HAL_PIXEL_FORMAT_YCbCr_420_888;
        ALOGI("cam%d stream[%u]: %ux%u fmt=0x%x usage=0x%x", c->cam_id, i, s->width, s->height, s->format, s->usage);
    }
    return 0;
}

static const camera_metadata_t *cam3_construct_default_request_settings(const camera3_device_t *d, int type) {
    auto *c = reinterpret_cast<JikkaCamDevice *>(const_cast<camera3_device_t *>(d));
    if (type < 0 || type >= CAMERA3_TEMPLATE_COUNT) return nullptr;
    if (c->templates[type]) return c->templates[type];

    camera_metadata_t *m = allocate_camera_metadata(24, 512);
    uint8_t cm = ANDROID_CONTROL_MODE_AUTO;
    uint8_t intent = (type == CAMERA3_TEMPLATE_STILL_CAPTURE) ? ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE :
                     (type == CAMERA3_TEMPLATE_VIDEO_RECORD)  ? ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD :
                                                                ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
    uint8_t aem = ANDROID_CONTROL_AE_MODE_ON;
    uint8_t awbm = ANDROID_CONTROL_AWB_MODE_AUTO;
    uint8_t afm = ANDROID_CONTROL_AF_MODE_OFF;
    uint8_t abm = ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO;
    uint8_t flm = ANDROID_FLASH_MODE_OFF;
    uint8_t jq = 90;
    int32_t jori = c->spec.orientation;
    int32_t fps[2] = { 15, 30 };
    int32_t exp_comp = 0;
    int32_t crop[4] = { 0, 0, (int32_t)c->spec.sensor_w, (int32_t)c->spec.sensor_h };

    add_camera_metadata_entry(m, ANDROID_CONTROL_MODE, &cm, 1);
    add_camera_metadata_entry(m, ANDROID_CONTROL_CAPTURE_INTENT, &intent, 1);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AE_MODE, &aem, 1);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AWB_MODE, &awbm, 1);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AF_MODE, &afm, 1);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AE_ANTIBANDING_MODE, &abm, 1);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AE_TARGET_FPS_RANGE, fps, 2);
    add_camera_metadata_entry(m, ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, &exp_comp, 1);
    add_camera_metadata_entry(m, ANDROID_FLASH_MODE, &flm, 1);
    add_camera_metadata_entry(m, ANDROID_JPEG_QUALITY, &jq, 1);
    add_camera_metadata_entry(m, ANDROID_JPEG_ORIENTATION, &jori, 1);
    add_camera_metadata_entry(m, ANDROID_SCALER_CROP_REGION, crop, 4);
    sort_camera_metadata(m);
    c->templates[type] = m;
    return m;
}

static int cam3_process_capture_request(const camera3_device_t *d, camera3_capture_request_t *req) {
    auto *c = reinterpret_cast<JikkaCamDevice *>(const_cast<camera3_device_t *>(d));
    PendingReq pr;
    pr.frame_number = req->frame_number;
    pr.jpeg_orientation = c->last_jpeg_orientation;
    if (req->settings) {
        camera_metadata_ro_entry_t e{};
        if (find_camera_metadata_ro_entry(req->settings, ANDROID_JPEG_QUALITY, &e) == 0 && e.count > 0)
            pr.jpeg_quality = e.data.u8[0];
        if (find_camera_metadata_ro_entry(req->settings, ANDROID_JPEG_ORIENTATION, &e) == 0 && e.count > 0) {
            pr.jpeg_orientation = e.data.i32[0];
            c->last_jpeg_orientation = pr.jpeg_orientation;
        }
        if (find_camera_metadata_ro_entry(req->settings, ANDROID_SCALER_CROP_REGION, &e) == 0 && e.count >= 4) {
            for (int k = 0; k < 4; k++) pr.crop[k] = e.data.i32[k];
        }
    }
    for (uint32_t i = 0; i < req->num_output_buffers; i++)
        pr.out_bufs.push_back(req->output_buffers[i]);
    {
        std::lock_guard<std::mutex> lk(c->mtx);
        c->req_q.push(std::move(pr));
    }
    c->cv.notify_one();
    return 0;
}

static void cam3_dump(const camera3_device_t *, int) {}

static int cam3_flush(const camera3_device_t *d) {
    auto *c = reinterpret_cast<JikkaCamDevice *>(const_cast<camera3_device_t *>(d));
    std::vector<PendingReq> flushed;
    {
        std::lock_guard<std::mutex> lk(c->mtx);
        while (!c->req_q.empty()) {
            flushed.push_back(std::move(c->req_q.front()));
            c->req_q.pop();
        }
    }
    for (auto &req : flushed) {
        if (c->cb) {
            camera3_notify_msg_t msg{};
            msg.type = CAMERA3_MSG_ERROR;
            msg.message.error.frame_number = req.frame_number;
            msg.message.error.error_stream = nullptr;
            msg.message.error.error_code = CAMERA3_MSG_ERROR_REQUEST;
            c->cb->notify(c->cb, &msg);
        }
        for (auto &sb : req.out_bufs) {
            if (sb.acquire_fence >= 0) { close(sb.acquire_fence); sb.acquire_fence = -1; }
            sb.release_fence = -1;
            sb.status = CAMERA3_BUFFER_STATUS_ERROR;
        }
        if (c->cb) {
            camera3_capture_result_t res{};
            res.frame_number = req.frame_number;
            res.result = nullptr;
            res.num_output_buffers = (uint32_t)req.out_bufs.size();
            res.output_buffers = req.out_bufs.data();
            res.partial_result = 0;
            c->cb->process_capture_result(c->cb, &res);
        }
    }
    return 0;
}

static camera3_device_ops_t g_cam3_ops = {
    .initialize = cam3_initialize,
    .configure_streams = cam3_configure_streams,
    .register_stream_buffers = nullptr,
    .construct_default_request_settings = cam3_construct_default_request_settings,
    .process_capture_request = cam3_process_capture_request,
    .get_metadata_vendor_tag_ops = nullptr,
    .dump = cam3_dump,
    .flush = cam3_flush,
};

static int cam_close(hw_device_t *hw) {
    auto *c = reinterpret_cast<JikkaCamDevice *>(hw);
    c->stop_worker = true;
    c->cv.notify_all();
    if (c->worker.joinable()) c->worker.join();
    for (int i = 0; i < CAMERA3_TEMPLATE_COUNT; i++)
        if (c->templates[i]) free_camera_metadata(c->templates[i]);
    delete c;
    return 0;
}

static int mod_get_number_of_cameras(void) {
    std::lock_guard<std::mutex> lk(g_cam_list_mtx);
    probe_cameras_locked();
    return (int)g_cameras.size();
}

static int mod_get_camera_info(int id, camera_info_t *info) {
    std::lock_guard<std::mutex> lk(g_cam_list_mtx);
    probe_cameras_locked();
    if (id < 0 || id >= (int)g_cameras.size() || !info) return -EINVAL;
    info->facing = g_cameras[id].facing;
    info->orientation = g_cameras[id].orientation;
    info->device_version = CAMERA_DEVICE_API_VERSION_3_4;
    info->static_camera_characteristics = g_cameras[id].static_meta;
    info->resource_cost = 100;
    info->conflicting_devices = nullptr;
    info->conflicting_devices_length = 0;
    return 0;
}

static int mod_set_callbacks(const camera_module_callbacks_t *) { return 0; }
static void mod_get_vendor_tag_ops(vendor_tag_ops_t *) {}
static int mod_open_legacy(const hw_module_t *, const char *, uint32_t, hw_device_t **) { return -ENOSYS; }
static int mod_set_torch_mode(const char *, bool) { return -ENOSYS; }

static int mod_open(const hw_module_t *mod, const char *name, hw_device_t **device) {
    std::lock_guard<std::mutex> lk(g_cam_list_mtx);
    probe_cameras_locked();
    int id = atoi(name);
    if (id < 0 || id >= (int)g_cameras.size()) return -EINVAL;

    auto *c = new JikkaCamDevice();
    c->cam_id = id;
    c->spec = g_cameras[id];
    c->dev.common.tag = HARDWARE_DEVICE_TAG;
    c->dev.common.version = CAMERA_DEVICE_API_VERSION_3_4;
    c->dev.common.module = const_cast<hw_module_t *>(mod);
    c->dev.common.close = cam_close;
    c->dev.ops = &g_cam3_ops;
    *device = &c->dev.common;
    ALOGI("Opened camera %d (%s)", id, c->spec.entity_name.c_str());
    return 0;
}

static hw_module_methods_t g_mod_methods = {
    .open = mod_open,
};

extern "C" camera_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = CAMERA_MODULE_API_VERSION_2_4,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = CAMERA_HARDWARE_MODULE_ID,
        .name = "JikkaOS SM8150 qcom-camss Camera HAL3",
        .author = "JikkaOS",
        .methods = &g_mod_methods,
        .dso = nullptr,
        .reserved = {0},
    },
    .get_number_of_cameras = mod_get_number_of_cameras,
    .get_camera_info = mod_get_camera_info,
    .set_callbacks = mod_set_callbacks,
    .get_vendor_tag_ops = mod_get_vendor_tag_ops,
    .open_legacy = mod_open_legacy,
    .set_torch_mode = mod_set_torch_mode,
    .init = nullptr,
    .reserved = {0},
};
