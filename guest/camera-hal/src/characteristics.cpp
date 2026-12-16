// The static camera characteristics this provider reports.
#include "characteristics.h"

#include <aidl/android/hardware/camera/device/CameraBlob.h>

namespace androidbox {
namespace camera {

namespace {

// The pixel formats the framework may ask an output stream for. HAL_PIXEL_FORMAT_*
// values are the graphics HAL's, not Android's public constants.
constexpr int32_t kHalPixelFormatBlob = 33;
constexpr int32_t kHalPixelFormatImplementationDefined = 34;
constexpr int32_t kHalPixelFormatYcbcr420888 = 35;
constexpr int32_t kHalPixelFormatRgba8888 = 1;

const std::vector<CameraSize>& sizeList() {
    static const std::vector<CameraSize> sizes = {
        {640, 480},
        {1280, 720},
        {1920, 1080},
        {320, 240},
    };
    return sizes;
}

const std::vector<int32_t>& halFormats() {
    static const std::vector<int32_t> formats = {
        kHalPixelFormatImplementationDefined,
        kHalPixelFormatYcbcr420888,
        kHalPixelFormatRgba8888,
        kHalPixelFormatBlob,
    };
    return formats;
}

void addStreamConfigurations(MetadataBuilder& builder, uint32_t sensorWidth,
                             uint32_t sensorHeight) {
    // One entry per (format, size) pair the app may configure, plus the output
    // direction flag the framework expects as the fourth value.
    std::vector<int32_t> configurations;
    std::vector<int64_t> minDurations;
    std::vector<int64_t> stallDurations;
    for (const CameraSize& size : sizeList()) {
        for (int32_t format : halFormats()) {
            configurations.push_back(format);
            configurations.push_back(static_cast<int32_t>(size.width));
            configurations.push_back(static_cast<int32_t>(size.height));
            configurations.push_back(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT);
            minDurations.push_back(format);
            minDurations.push_back(static_cast<int64_t>(size.width));
            minDurations.push_back(static_cast<int64_t>(size.height));
            minDurations.push_back(33333333);  // 30 fps.
            stallDurations.push_back(format);
            stallDurations.push_back(static_cast<int64_t>(size.width));
            stallDurations.push_back(static_cast<int64_t>(size.height));
            // A JPEG stream stalls the pipeline for as long as encoding takes.
            stallDurations.push_back(format == kHalPixelFormatBlob ? 1000000000 : 0);
        }
    }
    builder.addInt32(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, configurations.data(),
                     configurations.size());
    builder.addInt64(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, minDurations.data(),
                     minDurations.size());
    builder.addInt64(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, stallDurations.data(),
                    stallDurations.size());

    const int32_t activeArray[4] = {0, 0, static_cast<int32_t>(sensorWidth),
                                    static_cast<int32_t>(sensorHeight)};
    builder.addInt32(ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE, activeArray, 4);
    builder.addInt32(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, activeArray, 4);
    const int32_t pixelArray[2] = {static_cast<int32_t>(sensorWidth),
                                   static_cast<int32_t>(sensorHeight)};
    builder.addInt32(ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, pixelArray, 2);
}

}  // namespace

const std::vector<CameraSize>& supportedSizes() {
    return sizeList();
}

std::vector<uint8_t> buildCharacteristics(uint32_t sensorWidth, uint32_t sensorHeight) {
    if (sensorWidth == 0 || sensorHeight == 0) {
        sensorWidth = 640;
        sensorHeight = 480;
    }
    MetadataBuilder builder;

    // android.colorCorrection
    const uint8_t aberrationMode = ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF;
    builder.addByte(ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES, &aberrationMode, 1);

    // android.control
    const uint8_t antibandingMode = ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO;
    builder.addByte(ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES, &antibandingMode, 1);
    const int32_t compensationRange[2] = {0, 0};
    builder.addInt32(ANDROID_CONTROL_AE_COMPENSATION_RANGE, compensationRange, 2);
    const MetadataRational compensationStep = {0, 1};
    builder.addRational(ANDROID_CONTROL_AE_COMPENSATION_STEP, &compensationStep, 1);
    const uint8_t aeLockAvailable = ANDROID_CONTROL_AE_LOCK_AVAILABLE_FALSE;
    builder.addByte(ANDROID_CONTROL_AE_LOCK_AVAILABLE, &aeLockAvailable, 1);
    const uint8_t awbLockAvailable = ANDROID_CONTROL_AWB_LOCK_AVAILABLE_FALSE;
    builder.addByte(ANDROID_CONTROL_AWB_LOCK_AVAILABLE, &awbLockAvailable, 1);
    // Off is the only autofocus mode a fixed focus lens has, and it is what the
    // reference external camera HAL advertises. Offering AUTO as well would tell
    // an application that focus can settle: it would set AUTO, then wait for
    // AF_STATE_FOCUSED_LOCKED before it lets the user take a picture, and a
    // provider that always reports INACTIVE never gets there.
    const uint8_t afModes[] = {ANDROID_CONTROL_AF_MODE_OFF};
    builder.addByte(ANDROID_CONTROL_AF_AVAILABLE_MODES, afModes, 1);
    const int32_t maxRegions[3] = {0, 0, 0};
    builder.addInt32(ANDROID_CONTROL_MAX_REGIONS, maxRegions, 3);
    const uint8_t videoStabilization = ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF;
    builder.addByte(ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES, &videoStabilization, 1);
    const uint8_t awbMode = ANDROID_CONTROL_AWB_MODE_AUTO;
    builder.addByte(ANDROID_CONTROL_AWB_AVAILABLE_MODES, &awbMode, 1);
    const uint8_t aeMode = ANDROID_CONTROL_AE_MODE_ON;
    builder.addByte(ANDROID_CONTROL_AE_AVAILABLE_MODES, &aeMode, 1);
    const uint8_t effectMode = ANDROID_CONTROL_EFFECT_MODE_OFF;
    builder.addByte(ANDROID_CONTROL_AVAILABLE_EFFECTS, &effectMode, 1);
    const uint8_t controlModes[] = {ANDROID_CONTROL_MODE_OFF, ANDROID_CONTROL_MODE_AUTO};
    builder.addByte(ANDROID_CONTROL_AVAILABLE_MODES, controlModes, 2);
    const uint8_t sceneMode = ANDROID_CONTROL_SCENE_MODE_DISABLED;
    builder.addByte(ANDROID_CONTROL_AVAILABLE_SCENE_MODES, &sceneMode, 1);
    const int32_t fpsRanges[] = {5, 30, 15, 30};
    builder.addInt32(ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, fpsRanges, 4);

    // android.edge
    const uint8_t edgeMode = ANDROID_EDGE_MODE_OFF;
    builder.addByte(ANDROID_EDGE_AVAILABLE_EDGE_MODES, &edgeMode, 1);

    // android.flash
    const uint8_t flashAvailable = ANDROID_FLASH_INFO_AVAILABLE_FALSE;
    builder.addByte(ANDROID_FLASH_INFO_AVAILABLE, &flashAvailable, 1);

    // android.hotPixel
    const uint8_t hotPixelMode = ANDROID_HOT_PIXEL_MODE_OFF;
    builder.addByte(ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES, &hotPixelMode, 1);

    // android.info
    const uint8_t hardwareLevel = ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_EXTERNAL;
    builder.addByte(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, &hardwareLevel, 1);
    // ANDROID_INFO_SUPPORTED_BUFFER_MANAGEMENT_VERSION is deliberately absent.
    // Advertising it flips the framework onto the HAL buffer manager: the
    // handles are then no longer attached to the requests, and the session has
    // to pull every buffer through requestStreamBuffers, which the framework
    // answers by dequeuing the app's surface on the HAL's binder thread and
    // blocking there until the app returns a buffer. Leaving the entry out keeps
    // the framework in charge of the buffers it attaches to each request, which
    // is the model this session fills.

    // android.jpeg
    // The encoder produces the main image only. Advertising nonzero thumbnail
    // sizes would promise a thumbnail the fill path never generates.
    const int32_t thumbnailSizes[] = {0, 0};
    builder.addInt32(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, thumbnailSizes, 2);
    // The framework allocates every BLOB buffer from this number. It must cover
    // the largest advertised JPEG stream, not just the loopback sensor's native
    // size, and the CameraBlob transport header lives at the end of that buffer.
    int32_t jpegMaxSize = 0;
    for (const CameraSize& size : sizeList()) {
        const int32_t pixels = size.width * size.height;
        if (pixels > jpegMaxSize) {
            jpegMaxSize = pixels;
        }
    }
    jpegMaxSize = jpegMaxSize * 3 / 2 + (128 << 10) +
                  static_cast<int32_t>(sizeof(
                          ::aidl::android::hardware::camera::device::CameraBlob));
    builder.addInt32(ANDROID_JPEG_MAX_SIZE, &jpegMaxSize, 1);

    // android.lens
    const uint8_t focusCalibration = ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED;
    builder.addByte(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION, &focusCalibration, 1);
    const uint8_t opticalStabilization = ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF;
    builder.addByte(ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION, &opticalStabilization, 1);
    const uint8_t facing = ANDROID_LENS_FACING_EXTERNAL;
    builder.addByte(ANDROID_LENS_FACING, &facing, 1);
    // Required for every backward compatible camera, and read without a null
    // check by most camera applications: the focal length they use to work out
    // the field of view, and the focus distance of a lens that cannot focus.
    const float focalLength = 3.5f;  // Millimetres, the usual fixed webcam lens.
    builder.addFloat(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, &focalLength, 1);
    // Zero is how a fixed focus lens says "everything from here to infinity".
    const float minimumFocusDistance = 0.0f;
    builder.addFloat(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, &minimumFocusDistance, 1);

    // android.noiseReduction
    const uint8_t noiseReduction = ANDROID_NOISE_REDUCTION_MODE_OFF;
    builder.addByte(ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES, &noiseReduction, 1);

    // android.request
    const int32_t partialResultCount = 1;
    builder.addInt32(ANDROID_REQUEST_PARTIAL_RESULT_COUNT, &partialResultCount, 1);
    const uint8_t pipelineDepth = 4;
    builder.addByte(ANDROID_REQUEST_PIPELINE_MAX_DEPTH, &pipelineDepth, 1);
    // android.request.maxNumOutputStreams is [raw maximum, processed
    // non-stalling maximum, processed stalling maximum]. This provider handles
    // no raw outputs, three processed preview outputs, and one stalling BLOB.
    const int32_t maxOutputStreams[3] = {0, 3, 1};
    builder.addInt32(ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, maxOutputStreams, 3);
    const int32_t maxInputStreams = 0;
    builder.addInt32(ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS, &maxInputStreams, 1);

    // android.scaler
    const float maxDigitalZoom = 1.0f;
    builder.addFloat(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, &maxDigitalZoom, 1);
    const uint8_t croppingType = ANDROID_SCALER_CROPPING_TYPE_CENTER_ONLY;
    builder.addByte(ANDROID_SCALER_CROPPING_TYPE, &croppingType, 1);

    // android.sensor
    const int32_t testPatternModes[] = {ANDROID_SENSOR_TEST_PATTERN_MODE_OFF,
                                        ANDROID_SENSOR_TEST_PATTERN_MODE_SOLID_COLOR};
    builder.addInt32(ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES, testPatternModes, 2);
    const uint8_t timestampSource = ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_UNKNOWN;
    builder.addByte(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, &timestampSource, 1);
    const int32_t orientation = 0;
    builder.addInt32(ANDROID_SENSOR_ORIENTATION, &orientation, 1);
    const int64_t maxFrameDuration = 200000000LL;  // 5 fps floor.
    builder.addInt64(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, &maxFrameDuration, 1);
    // Also required for every backward compatible camera. Nothing fills a
    // sensor here - the frames come from a loopback device - so the physical
    // size is derived from the largest stream at a 1.4 micrometre pixel pitch,
    // which keeps the field of view an application computes from it sane.
    const float physicalSize[2] = {static_cast<float>(sensorWidth) * 0.0014f,
                                   static_cast<float>(sensorHeight) * 0.0014f};
    builder.addFloat(ANDROID_SENSOR_INFO_PHYSICAL_SIZE, physicalSize, 2);
    const uint8_t colorFilterArrangement = ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_RGGB;
    builder.addByte(ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT, &colorFilterArrangement, 1);

    // android.shading
    const uint8_t shadingMode = ANDROID_SHADING_MODE_OFF;
    builder.addByte(ANDROID_SHADING_AVAILABLE_MODES, &shadingMode, 1);

    // android.statistics
    const uint8_t faceDetectMode = ANDROID_STATISTICS_FACE_DETECT_MODE_OFF;
    builder.addByte(ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES, &faceDetectMode, 1);
    const int32_t maxFaceCount = 0;
    builder.addInt32(ANDROID_STATISTICS_INFO_MAX_FACE_COUNT, &maxFaceCount, 1);
    const uint8_t hotPixelMapMode = ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF;
    builder.addByte(ANDROID_STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES, &hotPixelMapMode, 1);
    const uint8_t lensShadingMapMode = ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF;
    builder.addByte(ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES, &lensShadingMapMode, 1);

    // android.sync
    const int32_t maxLatency = ANDROID_SYNC_MAX_LATENCY_UNKNOWN;
    builder.addInt32(ANDROID_SYNC_MAX_LATENCY, &maxLatency, 1);

    addStreamConfigurations(builder, sensorWidth, sensorHeight);

    // The camera announces one capability: it is backward compatible with the
    // old camera API, which is what most camera apps still use.
    const uint8_t capabilities[] = {ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE};
    builder.addByte(ANDROID_REQUEST_AVAILABLE_CAPABILITIES, capabilities, 1);

    const int32_t requestKeys[] = {
        ANDROID_CONTROL_AE_MODE,
        ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
        ANDROID_CONTROL_AF_MODE,
        ANDROID_CONTROL_AWB_MODE,
        ANDROID_CONTROL_CAPTURE_INTENT,
        ANDROID_CONTROL_EFFECT_MODE,
        ANDROID_CONTROL_MODE,
        ANDROID_CONTROL_SCENE_MODE,
        ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
        ANDROID_JPEG_ORIENTATION,
        ANDROID_JPEG_QUALITY,
        ANDROID_JPEG_THUMBNAIL_QUALITY,
        ANDROID_JPEG_THUMBNAIL_SIZE,
        ANDROID_SCALER_CROP_REGION,
        ANDROID_STATISTICS_FACE_DETECT_MODE,
        ANDROID_NOISE_REDUCTION_MODE,
        ANDROID_EDGE_MODE,
        ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
    };
    builder.addInt32(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, requestKeys,
                     sizeof(requestKeys) / sizeof(requestKeys[0]));

    // Every tag the session puts in a CaptureResult belongs here. The framework
    // checks each result entry against this list and rejects the whole result
    // when one is missing from it, so a key the session writes but this array
    // forgets loses every frame - with only a log line naming the tag.
    const int32_t resultKeys[] = {
        ANDROID_CONTROL_AE_MODE,
        ANDROID_CONTROL_AE_STATE,
        ANDROID_CONTROL_AF_MODE,
        ANDROID_CONTROL_AF_STATE,
        ANDROID_CONTROL_AWB_MODE,
        ANDROID_CONTROL_AWB_STATE,
        ANDROID_CONTROL_CAPTURE_INTENT,
        ANDROID_CONTROL_EFFECT_MODE,
        ANDROID_CONTROL_MODE,
        ANDROID_CONTROL_SCENE_MODE,
        ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
        ANDROID_JPEG_ORIENTATION,
        ANDROID_JPEG_QUALITY,
        ANDROID_JPEG_SIZE,
        ANDROID_JPEG_THUMBNAIL_QUALITY,
        ANDROID_JPEG_THUMBNAIL_SIZE,
        ANDROID_SCALER_CROP_REGION,
        ANDROID_STATISTICS_FACE_DETECT_MODE,
        ANDROID_NOISE_REDUCTION_MODE,
        ANDROID_EDGE_MODE,
        ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
        ANDROID_SENSOR_TIMESTAMP,
        ANDROID_REQUEST_PIPELINE_DEPTH,
        ANDROID_FLASH_STATE,
    };
    builder.addInt32(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, resultKeys,
                     sizeof(resultKeys) / sizeof(resultKeys[0]));

    const int32_t characteristicsKeys[] = {
        ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES,
        ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES,
        ANDROID_CONTROL_AE_AVAILABLE_MODES,
        ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES,
        ANDROID_CONTROL_AE_COMPENSATION_RANGE,
        ANDROID_CONTROL_AE_COMPENSATION_STEP,
        ANDROID_CONTROL_AE_LOCK_AVAILABLE,
        ANDROID_CONTROL_AF_AVAILABLE_MODES,
        ANDROID_CONTROL_AVAILABLE_EFFECTS,
        ANDROID_CONTROL_AVAILABLE_MODES,
        ANDROID_CONTROL_AVAILABLE_SCENE_MODES,
        ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES,
        ANDROID_CONTROL_AWB_AVAILABLE_MODES,
        ANDROID_CONTROL_AWB_LOCK_AVAILABLE,
        ANDROID_CONTROL_MAX_REGIONS,
        ANDROID_EDGE_AVAILABLE_EDGE_MODES,
        ANDROID_FLASH_INFO_AVAILABLE,
        ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES,
        ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL,
        ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES,
        ANDROID_JPEG_MAX_SIZE,
        ANDROID_LENS_FACING,
        ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS,
        ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE,
        ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION,
        ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION,
        ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
        ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
        ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS,
        ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS,
        ANDROID_REQUEST_AVAILABLE_RESULT_KEYS,
        ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS,
        ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS,
        ANDROID_REQUEST_PARTIAL_RESULT_COUNT,
        ANDROID_REQUEST_PIPELINE_MAX_DEPTH,
        ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM,
        ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
        ANDROID_SCALER_AVAILABLE_STALL_DURATIONS,
        ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS,
        ANDROID_SCALER_CROPPING_TYPE,
        ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES,
        ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE,
        ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT,
        ANDROID_SENSOR_INFO_PHYSICAL_SIZE,
        ANDROID_SENSOR_INFO_MAX_FRAME_DURATION,
        ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE,
        ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE,
        ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE,
        ANDROID_SENSOR_ORIENTATION,
        ANDROID_SHADING_AVAILABLE_MODES,
        ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES,
        ANDROID_STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES,
        ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES,
        ANDROID_STATISTICS_INFO_MAX_FACE_COUNT,
        ANDROID_SYNC_MAX_LATENCY,
    };
    builder.addInt32(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, characteristicsKeys,
                     sizeof(characteristicsKeys) / sizeof(characteristicsKeys[0]));

    return builder.build();
}

std::vector<uint8_t> buildDefaultRequestSettings(int templateType, uint32_t sensorWidth,
                                                 uint32_t sensorHeight) {
    MetadataBuilder builder;
    const uint8_t aeMode = ANDROID_CONTROL_AE_MODE_ON;
    builder.addByte(ANDROID_CONTROL_AE_MODE, &aeMode, 1);
    const uint8_t awbMode = ANDROID_CONTROL_AWB_MODE_AUTO;
    builder.addByte(ANDROID_CONTROL_AWB_MODE, &awbMode, 1);
    const uint8_t afMode = ANDROID_CONTROL_AF_MODE_OFF;
    builder.addByte(ANDROID_CONTROL_AF_MODE, &afMode, 1);
    const uint8_t controlMode = ANDROID_CONTROL_MODE_AUTO;
    builder.addByte(ANDROID_CONTROL_MODE, &controlMode, 1);
    // These three keys are advertised in AVAILABLE_REQUEST_KEYS, and the AIDL
    // contract requires every request control field to be present in a default
    // template. Leaving them out made the framework's own template incomplete.
    const uint8_t effectMode = ANDROID_CONTROL_EFFECT_MODE_OFF;
    builder.addByte(ANDROID_CONTROL_EFFECT_MODE, &effectMode, 1);
    const uint8_t sceneMode = ANDROID_CONTROL_SCENE_MODE_DISABLED;
    builder.addByte(ANDROID_CONTROL_SCENE_MODE, &sceneMode, 1);
    const int32_t cropRegion[4] = {0, 0, static_cast<int32_t>(sensorWidth),
                                   static_cast<int32_t>(sensorHeight)};
    builder.addInt32(ANDROID_SCALER_CROP_REGION, cropRegion, 4);
    const uint8_t aberrationMode = ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF;
    builder.addByte(ANDROID_COLOR_CORRECTION_ABERRATION_MODE, &aberrationMode, 1);
    const uint8_t edgeMode = ANDROID_EDGE_MODE_OFF;
    builder.addByte(ANDROID_EDGE_MODE, &edgeMode, 1);
    const uint8_t noiseReduction = ANDROID_NOISE_REDUCTION_MODE_OFF;
    builder.addByte(ANDROID_NOISE_REDUCTION_MODE, &noiseReduction, 1);
    const uint8_t faceDetect = ANDROID_STATISTICS_FACE_DETECT_MODE_OFF;
    builder.addByte(ANDROID_STATISTICS_FACE_DETECT_MODE, &faceDetect, 1);
    const uint8_t videoStabilization = ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF;
    builder.addByte(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE, &videoStabilization, 1);
    // The template the framework asks for says what the app is doing, and 3A
    // behaves differently for a still capture than it does for a preview, so the
    // intent is derived rather than left at PREVIEW for everything but stills.
    // AIDL RequestTemplate: PREVIEW 1, STILL_CAPTURE 2, VIDEO_RECORD 3,
    // VIDEO_SNAPSHOT 4, ZERO_SHUTTER_LAG 5, MANUAL 6. ZERO_SHUTTER_LAG is not
    // supported by this provider, so it keeps the preview intent.
    uint8_t intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
    if (templateType == 2) {
        intent = ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
    } else if (templateType == 3) {
        intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
    } else if (templateType == 4) {
        intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT;
    } else if (templateType == 6) {
        intent = ANDROID_CONTROL_CAPTURE_INTENT_MANUAL;
    }
    builder.addByte(ANDROID_CONTROL_CAPTURE_INTENT, &intent, 1);
    const uint8_t jpegQuality = 90;
    builder.addByte(ANDROID_JPEG_QUALITY, &jpegQuality, 1);
    const int32_t jpegOrientation = 0;
    builder.addInt32(ANDROID_JPEG_ORIENTATION, &jpegOrientation, 1);
    const int32_t thumbnailSize[2] = {0, 0};
    builder.addInt32(ANDROID_JPEG_THUMBNAIL_SIZE, thumbnailSize, 2);
    const uint8_t thumbnailQuality = 85;
    builder.addByte(ANDROID_JPEG_THUMBNAIL_QUALITY, &thumbnailQuality, 1);
    const int32_t fpsRange[2] = {15, 30};
    builder.addInt32(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, fpsRange, 2);
    return builder.build();
}

}  // namespace camera
}  // namespace androidbox
