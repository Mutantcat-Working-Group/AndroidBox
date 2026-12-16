#include "streamsupport.h"

#include <aidl/android/hardware/camera/device/StreamRotation.h>
#include <aidl/android/hardware/camera/device/StreamType.h>

#include "characteristics.h"

namespace androidbox {
namespace camera {

namespace {

// HAL_PIXEL_FORMAT_RGBA_8888, HAL_PIXEL_FORMAT_BLOB and
// HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, as the graphics HAL numbers them.
constexpr int32_t kHalPixelFormatRgba8888 = 1;
constexpr int32_t kHalPixelFormatBlob = 33;
constexpr int32_t kHalPixelFormatImplementationDefined = 34;

bool isSupportedYuvDataspace(
        ::aidl::android::hardware::graphics::common::Dataspace dataspace) {
    using Dataspace = ::aidl::android::hardware::graphics::common::Dataspace;
    // The fill path converts BT.601 <-> BT.709 and full <-> limited range. Other
    // primaries or transfer functions (BT.2020, P3, unadjusted matrices, ...)
    // are not implemented and must not be accepted under a false label.
    return dataspace == Dataspace::UNKNOWN || dataspace == Dataspace::JFIF ||
           dataspace == Dataspace::BT601_625 || dataspace == Dataspace::BT601_525 ||
           dataspace == Dataspace::BT709 || dataspace == Dataspace::BT709_FULL_RANGE;
}

}  // namespace

bool isStreamSupported(
        const ::aidl::android::hardware::camera::device::Stream& stream) {
    namespace device = ::aidl::android::hardware::camera::device;
    if (stream.streamType != device::StreamType::OUTPUT) {
        // This camera has no input stream and does no reprocessing.
        return false;
    }
    if (stream.rotation != device::StreamRotation::ROTATION_0) {
        // Rotating a frame would need a second copy of the converter.
        return false;
    }
    const int32_t format = static_cast<int32_t>(stream.format);
    // The static characteristics advertise exactly these formats, so a stream of
    // any other format is refused here; the fill path knows how to write all of
    // them (see fillStreamBuffer, which dispatches on the format of the buffer
    // the framework actually allocated).
    if (format != kHalPixelFormatRgba8888 && format != kHalPixelFormatBlob &&
        format != kHalPixelFormatImplementationDefined && format != kHalPixelFormatYcbcr420888) {
        return false;
    }
    if (format == kHalPixelFormatYcbcr420888 &&
        !isSupportedYuvDataspace(stream.dataSpace)) {
        return false;
    }
    for (const CameraSize& size : supportedSizes()) {
        if (size.width == static_cast<uint32_t>(stream.width) &&
            size.height == static_cast<uint32_t>(stream.height)) {
            return true;
        }
    }
    return false;
}

bool isStreamConfigurationSupported(
        const ::aidl::android::hardware::camera::device::StreamConfiguration& configuration) {
    namespace device = ::aidl::android::hardware::camera::device;
    if (configuration.streams.empty()) {
        return false;
    }
    if (configuration.operationMode != device::StreamConfigurationMode::NORMAL_MODE) {
        // Constrained high speed mode needs a fixed size and frame rate this
        // camera cannot promise.
        return false;
    }
    int blobStreams = 0;
    int processedStreams = 0;
    for (const device::Stream& stream : configuration.streams) {
        if (!isStreamSupported(stream)) {
            return false;
        }
        if (static_cast<int32_t>(stream.format) == kHalPixelFormatBlob) {
            ++blobStreams;
        } else {
            // Every non-BLOB output is converted by this HAL, including
            // IMPLEMENTATION_DEFINED surfaces.
            ++processedStreams;
        }
    }
    // Keep the combination query and configureStreams in agreement with
    // android.request.maxNumOutputStreams: three total outputs in normal mode,
    // no high-speed mode, and at most one stalling BLOB stream.
    return configuration.streams.size() <= 3 && blobStreams <= 1 && processedStreams <= 3;
}

}  // namespace camera
}  // namespace androidbox
