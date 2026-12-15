// Turn the loopback camera's frames into the pixels an output stream wants.
//
// The loopback device carries the host webcam as planar YUV 4:2:0 (V4L2
// V4L2_PIX_FMT_YU12) at whatever resolution the host chose. Camera apps,
// however, ask for RGBA or implementation defined surfaces at a size of their
// own, so every frame has to be scaled and converted on the way through. The
// conversion is deliberately simple - box sampling for the luma plane and
// nearest neighbour for chroma - because the frames are small and a dropped
// frame is worse than a slightly soft one.
#ifndef ANDROIDBOX_CAMERA_PIXELS_H
#define ANDROIDBOX_CAMERA_PIXELS_H

#include <cstddef>
#include <cstdint>

namespace androidbox {
namespace camera {

// Copies a YU12 frame into a tightly packed RGBA8888 buffer of outWidth by
// outHeight pixels, scaling when the sizes differ. Returns false when the input
// is too small for its own dimensions.
bool convertYu12ToRgba(const uint8_t* yu12, uint32_t width, uint32_t height, uint32_t stride,
                       uint32_t outWidth, uint32_t outHeight, uint8_t* rgba);

// The three planes of a YUV 4:2:0 buffer, as AHardwareBuffer_lockPlanes reports
// them. Y is full resolution, U and V are half width and half height; the pixel
// stride is 1 for a planar layout such as YV12 and 2 for an interleaved one such
// as NV12, which is why every plane is written through its own strides.
struct Yuv420Planes {
    uint8_t* y = nullptr;
    uint32_t yRowStride = 0;
    uint8_t* u = nullptr;
    uint32_t uRowStride = 0;
    uint32_t uPixelStride = 1;
    uint8_t* v = nullptr;
    uint32_t vRowStride = 0;
    uint32_t vPixelStride = 1;
};

// Copies a YU12 frame into a YUV 4:2:0 buffer of outWidth by outHeight,
// scaling when the sizes differ. Returns false when the input is too small for
// its own dimensions or a plane is missing.
bool convertYu12ToYuv420(const uint8_t* yu12, uint32_t width, uint32_t height, uint32_t stride,
                         uint32_t outWidth, uint32_t outHeight, const Yuv420Planes& planes);

// Bytes one RGBA frame of the given size needs.
inline size_t rgbaSize(uint32_t width, uint32_t height) {
    return static_cast<size_t>(width) * height * 4;
}

}  // namespace camera
}  // namespace androidbox

#endif  // ANDROIDBOX_CAMERA_PIXELS_H
