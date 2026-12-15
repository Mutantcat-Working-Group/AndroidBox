// Exercises the pixel converters on the build host.
//
// pixels.cpp is the one translation unit in the provider that touches no Android
// header: it turns a YU12 frame into the layout of an output buffer. That makes
// it the one piece that can be compiled and run outside a guest, which matters
// because the layouts it writes are exactly what cannot be checked by eye until
// a preview appears - a wrong chroma stride shows up as a colour cast, and a
// wrong plane offset shows up as noise, and both look like "the camera is
// broken" rather than "one multiplier is off by two".
//
// The frames here are synthetic and small on purpose: every pixel is a distinct
// number, so a test states the exact value each output byte should hold.
#include "pixels.h"

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int failures = 0;

void expectEq(int actual, int expected, const char* what) {
    if (actual != expected) {
        std::printf("FAIL %s: got %d, expected %d\n", what, actual, expected);
        ++failures;
    }
}

void expectTrue(bool value, const char* what) {
    if (!value) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

// A YU12 frame of width by height with a stride equal to the width. Luma is
// numbered from 16 so the limited range conversion stays in range, chroma is
// centred on 128 with a small offset per sample so U and V stay distinguishable.
std::vector<unsigned char> makeYu12(unsigned width, unsigned height,
                                    unsigned char lumaAt(unsigned, unsigned),
                                    unsigned char uAt(unsigned, unsigned),
                                    unsigned char vAt(unsigned, unsigned)) {
    std::vector<unsigned char> frame(static_cast<size_t>(width) * height * 3 / 2, 0);
    for (unsigned row = 0; row < height; ++row) {
        for (unsigned column = 0; column < width; ++column) {
            frame[static_cast<size_t>(row) * width + column] = lumaAt(row, column);
        }
    }
    const size_t lumaSize = static_cast<size_t>(width) * height;
    unsigned char* u = frame.data() + lumaSize;
    unsigned char* v = u + lumaSize / 4;
    for (unsigned row = 0; row < height / 2; ++row) {
        for (unsigned column = 0; column < width / 2; ++column) {
            u[static_cast<size_t>(row) * (width / 2) + column] = uAt(row, column);
            v[static_cast<size_t>(row) * (width / 2) + column] = vAt(row, column);
        }
    }
    return frame;
}

// Y, U and V every numbered sample, so a test can name each byte it expects.
unsigned char luma(unsigned row, unsigned column) {
    return static_cast<unsigned char>(16 + row * 16 + column);
}

unsigned char chromaU(unsigned row, unsigned column) {
    return static_cast<unsigned char>(100 + row * 8 + column);
}

unsigned char chromaV(unsigned row, unsigned column) {
    return static_cast<unsigned char>(180 - row * 8 - column);
}

// Copies a YU12 frame into tightly packed planes: the layout of a planar
// gralloc buffer, which is the common case for a camera stream.
void testPlanarCopyIsExact() {
    constexpr unsigned kWidth = 4;
    constexpr unsigned kHeight = 4;
    const std::vector<unsigned char> frame =
            makeYu12(kWidth, kHeight, luma, chromaU, chromaV);

    std::vector<unsigned char> yPlane(kWidth * kHeight, 0xff);
    std::vector<unsigned char> uPlane(kWidth * kHeight / 4, 0xff);
    std::vector<unsigned char> vPlane(kWidth * kHeight / 4, 0xff);

    androidbox::camera::Yuv420Planes planes;
    planes.y = yPlane.data();
    planes.yRowStride = kWidth;
    planes.u = uPlane.data();
    planes.uRowStride = kWidth / 2;
    planes.v = vPlane.data();
    planes.vRowStride = kWidth / 2;

    expectTrue(androidbox::camera::convertYu12ToYuv420(frame.data(), kWidth, kHeight, kWidth,
                                                       kWidth, kHeight, planes),
               "planar copy reports success");
    // Every luma sample arrives unchanged, including the last row and column:
    // an off-by-one in the row stride loses them.
    for (unsigned row = 0; row < kHeight; ++row) {
        for (unsigned column = 0; column < kWidth; ++column) {
            expectEq(yPlane[row * kWidth + column], luma(row, column), "planar luma");
        }
    }
    for (unsigned row = 0; row < kHeight / 2; ++row) {
        for (unsigned column = 0; column < kWidth / 2; ++column) {
            expectEq(uPlane[row * (kWidth / 2) + column], chromaU(row, column), "planar u");
            expectEq(vPlane[row * (kWidth / 2) + column], chromaV(row, column), "planar v");
        }
    }
}

// An interleaved buffer (NV12-shaped) stores chroma two bytes apart. Writing the
// samples back to back instead would put every other one in the wrong channel,
// which reads as a colour cast rather than as a layout error.
void testInterleavedChromaHonoursPixelStride() {
    constexpr unsigned kWidth = 4;
    constexpr unsigned kHeight = 4;
    const std::vector<unsigned char> frame =
            makeYu12(kWidth, kHeight, luma, chromaU, chromaV);

    // One interleaved plane of pairs: [U0 V0 U1 V1], so both strides are 2.
    // The rows are wider than the samples need, as a gralloc buffer's are.
    constexpr unsigned kChromaRowStride = 8;
    std::vector<unsigned char> yPlane(kWidth * kHeight, 0);
    std::vector<unsigned char> interleaved(kChromaRowStride * kHeight / 2, 0x7f);

    androidbox::camera::Yuv420Planes planes;
    planes.y = yPlane.data();
    planes.yRowStride = kWidth;
    planes.u = interleaved.data();
    planes.uRowStride = kChromaRowStride;
    planes.uPixelStride = 2;
    planes.v = interleaved.data() + 1;
    planes.vRowStride = kChromaRowStride;
    planes.vPixelStride = 2;

    expectTrue(androidbox::camera::convertYu12ToYuv420(frame.data(), kWidth, kHeight, kWidth,
                                                       kWidth, kHeight, planes),
               "interleaved copy reports success");
    for (unsigned row = 0; row < kHeight / 2; ++row) {
        for (unsigned column = 0; column < kWidth / 2; ++column) {
            const size_t index = row * kChromaRowStride + column * 2;
            expectEq(interleaved[index], chromaU(row, column), "interleaved u");
            expectEq(interleaved[index + 1], chromaV(row, column), "interleaved v");
        }
    }
    // The gap past the last pair of each row must stay untouched: writing it
    // would corrupt the row below or the next buffer's first bytes.
    for (unsigned row = 0; row < kHeight / 2; ++row) {
        expectEq(interleaved[row * kChromaRowStride + kWidth], 0x7f, "row padding is left alone");
        expectEq(interleaved[row * kChromaRowStride + kChromaRowStride - 1], 0x7f,
                 "row tail is left alone");
    }
}

// A preview is usually a different size from the frame the webcam delivers, so
// the downscale is exercised: an eight by eight frame into a four by four buffer
// averages two by two blocks.
void testDownscaleAveragesLuma() {
    constexpr unsigned kWidth = 8;
    constexpr unsigned kHeight = 8;
    const std::vector<unsigned char> frame =
            makeYu12(kWidth, kHeight, luma, chromaU, chromaV);

    constexpr unsigned kOut = 4;
    std::vector<unsigned char> yPlane(kOut * kOut, 0);
    std::vector<unsigned char> uPlane(kOut * kOut / 4, 0);
    std::vector<unsigned char> vPlane(kOut * kOut / 4, 0);

    androidbox::camera::Yuv420Planes planes;
    planes.y = yPlane.data();
    planes.yRowStride = kOut;
    planes.u = uPlane.data();
    planes.uRowStride = kOut / 2;
    planes.v = vPlane.data();
    planes.vRowStride = kOut / 2;

    expectTrue(androidbox::camera::convertYu12ToYuv420(frame.data(), kWidth, kHeight, kWidth, kOut,
                                                       kOut, planes),
               "downscale reports success");
    for (unsigned row = 0; row < kOut; ++row) {
        for (unsigned column = 0; column < kOut; ++column) {
            // The box is the two by two source block this output pixel covers.
            unsigned sum = 0;
            for (unsigned sourceRow = row * 2; sourceRow < row * 2 + 2; ++sourceRow) {
                for (unsigned sourceColumn = column * 2; sourceColumn < column * 2 + 2;
                     ++sourceColumn) {
                    sum += luma(sourceRow, sourceColumn);
                }
            }
            expectEq(yPlane[row * kOut + column], static_cast<int>(sum / 4), "downscaled luma");
        }
    }
}

// The RGBA path shares the same source parsing, and it is what a preview surface
// gets when the framework hands the HAL an RGBA buffer.
void testRgbaConversionUsesTheSameSamples() {
    constexpr unsigned kWidth = 2;
    constexpr unsigned kHeight = 2;
    // A flat grey frame: limited range luma 126 with neutral chroma converts to
    // 128 in every channel, a colour no arithmetic bug produces by accident.
    const std::vector<unsigned char> frame = makeYu12(
            kWidth, kHeight, [](unsigned, unsigned) { return static_cast<unsigned char>(126); },
            [](unsigned, unsigned) { return static_cast<unsigned char>(128); },
            [](unsigned, unsigned) { return static_cast<unsigned char>(128); });

    std::vector<unsigned char> rgba(kWidth * kHeight * 4, 0);
    expectTrue(androidbox::camera::convertYu12ToRgba(frame.data(), kWidth, kHeight, kWidth, kWidth,
                                                     kHeight, rgba.data()),
               "rgba conversion reports success");
    for (unsigned pixel = 0; pixel < kWidth * kHeight; ++pixel) {
        expectEq(rgba[pixel * 4 + 0], 128, "rgba red");
        expectEq(rgba[pixel * 4 + 1], 128, "rgba green");
        expectEq(rgba[pixel * 4 + 2], 128, "rgba blue");
        expectEq(rgba[pixel * 4 + 3], 255, "rgba alpha is opaque");
    }
}

// A missing plane is a programming error in the caller, and writing through a
// null pointer is how it would otherwise be discovered.
void testMissingPlanesAreRefused() {
    const std::vector<unsigned char> frame = makeYu12(4, 4, luma, chromaU, chromaV);
    androidbox::camera::Yuv420Planes planes;
    planes.y = nullptr;
    expectTrue(!androidbox::camera::convertYu12ToYuv420(frame.data(), 4, 4, 4, 4, 4, planes),
               "a null luma plane is refused");
    expectTrue(!androidbox::camera::convertYu12ToYuv420(frame.data(), 0, 0, 0, 4, 4, planes),
               "an empty frame is refused");
}

}  // namespace

int main() {
    testPlanarCopyIsExact();
    testInterleavedChromaHonoursPixelStride();
    testDownscaleAveragesLuma();
    testRgbaConversionUsesTheSameSamples();
    testMissingPlanesAreRefused();
    if (failures == 0) {
        std::printf("pixels: all checks passed\n");
        return 0;
    }
    std::printf("pixels: %d check(s) failed\n", failures);
    return 1;
}
