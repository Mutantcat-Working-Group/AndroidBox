// Whether this provider can produce a stream, answered in one place.
//
// Two callers ask the same question at different times: the framework asks
// ICameraDevice::isStreamCombinationSupported before it configures anything, and
// configureStreams asks again to decide whether to accept the configuration.
// Answering them from two copies of the rule is how a provider ends up promising
// a combination it then refuses - the framework picks a size on the strength of
// "yes", and the app fails with an opaque configure error instead of being told
// to choose another size.
#ifndef ANDROIDBOX_CAMERA_STREAMSUPPORT_H
#define ANDROIDBOX_CAMERA_STREAMSUPPORT_H

#include <cstdint>

#include <aidl/android/hardware/camera/device/Stream.h>
#include <aidl/android/hardware/camera/device/StreamConfiguration.h>

namespace androidbox {
namespace camera {

// HAL_PIXEL_FORMAT_YCbCr_420_888, the flexible YUV format camera apps ask for.
constexpr int32_t kHalPixelFormatYcbcr420888 = 35;

// True when this provider can fill the stream: an output stream, unrotated, in
// one of the advertised formats, at one of the advertised sizes.
bool isStreamSupported(
        const ::aidl::android::hardware::camera::device::Stream& stream);

// True when every stream of the configuration is supported and the
// configuration is one this provider can run.
bool isStreamConfigurationSupported(
        const ::aidl::android::hardware::camera::device::StreamConfiguration& configuration);

}  // namespace camera
}  // namespace androidbox

#endif  // ANDROIDBOX_CAMERA_STREAMSUPPORT_H
