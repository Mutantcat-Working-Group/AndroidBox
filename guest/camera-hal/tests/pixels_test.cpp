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
#include <string>
#include <vector>

namespace {

using androidbox::camera::rotateYu12;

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

// An app may ask for a preview larger than the webcam's native frame. Box
// sampling then maps several output pixels onto the same source pixel, and some
// integer-divided source ranges are empty. An empty range is not black: every
// output pixel must still receive the source sample it enlarges, or the preview
// grows black stripes exactly where the range collapsed.
void testUpscaleFillsEveryOutputPixel() {
    constexpr unsigned kWidth = 2;
    constexpr unsigned kHeight = 2;
    constexpr unsigned kOut = 4;
    const std::vector<unsigned char> frame = makeYu12(
            kWidth, kHeight, [](unsigned, unsigned) { return static_cast<unsigned char>(126); },
            [](unsigned, unsigned) { return static_cast<unsigned char>(128); },
            [](unsigned, unsigned) { return static_cast<unsigned char>(128); });

    std::vector<unsigned char> yPlane(kOut * kOut, 0xff);
    std::vector<unsigned char> uPlane(kOut * kOut / 4, 0);
    std::vector<unsigned char> vPlane(kOut * kOut / 4, 0);
    androidbox::camera::Yuv420Planes planes;
    planes.y = yPlane.data();
    planes.yRowStride = kOut;
    planes.u = uPlane.data();
    planes.uRowStride = kOut / 2;
    planes.v = vPlane.data();
    planes.vRowStride = kOut / 2;
    expectTrue(androidbox::camera::convertYu12ToYuv420(frame.data(), kWidth, kHeight, kWidth,
                                                       kOut, kOut, planes),
               "upscale reports success");
    for (unsigned char sample : yPlane) {
        expectEq(sample, 126, "upscaled luma must not become a black gap");
    }

    std::vector<unsigned char> rgba(kOut * kOut * 4, 0);
    expectTrue(androidbox::camera::convertYu12ToRgba(frame.data(), kWidth, kHeight, kWidth,
                                                     kOut, kOut, rgba.data()),
               "rgba upscale reports success");
    for (unsigned pixel = 0; pixel < kOut * kOut; ++pixel) {
        expectEq(rgba[pixel * 4], 128, "upscaled red");
        expectEq(rgba[pixel * 4 + 1], 128, "upscaled green");
        expectEq(rgba[pixel * 4 + 2], 128, "upscaled blue");
        expectEq(rgba[pixel * 4 + 3], 255, "upscaled alpha");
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

// The neutral frame above proves the offset and the clipping, but every colour
// matrix produces grey from neutral chroma: swapping U and V, or using the
// coefficients of another standard, still yields 128,128,128. These cases come
// from the limited range BT.601 formulas the HAL implements, written out so a
// reader can check them:
//   R = 1.164(Y-16) + 1.596(V-128)
//   G = 1.164(Y-16) - 0.391(U-128) - 0.813(V-128)
//   B = 1.164(Y-16) + 2.018(U-128)
void testRgbaConversionFollowsTheColourMatrix() {
    struct Case {
        const char* what;
        unsigned y, u, v;
        int red, green, blue;
    };
    // Worked out by hand from the formulas above - a strong red is a small U, a
    // strong blue a large U and a small V, and the skin tone is the mixed case
    // that a swapped matrix gets wrong without leaving the legal range.
    const Case cases[] = {
            {"strong blue", 41, 240, 110, 0, 0, 255},
            {"strong red", 81, 90, 240, 255, 0, 0},
            {"green", 145, 54, 34, 0, 255, 1},
            {"skin", 150, 100, 170, 223, 133, 100},
    };
    for (const Case& one : cases) {
        // A 2x2 frame: four luma samples, one U, one V.
        std::vector<unsigned char> frame(2 * 2 * 3 / 2, 0);
        for (int pixel = 0; pixel < 4; ++pixel) {
            frame[pixel] = static_cast<unsigned char>(one.y);
        }
        frame[4] = static_cast<unsigned char>(one.u);
        frame[5] = static_cast<unsigned char>(one.v);
        std::vector<unsigned char> rgba(2 * 2 * 4, 0);
        expectTrue(androidbox::camera::convertYu12ToRgba(frame.data(), 2, 2, 2, 2, 2,
                                                         rgba.data()),
                   one.what);
        expectEq(rgba[0], one.red, one.what);
        expectEq(rgba[1], one.green, one.what);
        expectEq(rgba[2], one.blue, one.what);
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

constexpr unsigned kSweepWidth = 64;

unsigned char sweepLuma(unsigned, unsigned column) {
    return static_cast<unsigned char>(16 + column * 235 / (kSweepWidth - 1));
}

unsigned char blockU(unsigned row, unsigned column) {
    return static_cast<unsigned char>(32 + ((row / 8) * 4 + column / 8) * 6);
}

unsigned char blockV(unsigned row, unsigned column) {
    return static_cast<unsigned char>(224 - ((row / 8) * 4 + column / 8) * 6);
}

// Writes a frame and its conversion side by side, so the test runner can
// recompute the conversion with an implementation of its own. The checks above
// compare the code against numbers worked out from the same formulas it
// implements; this one compares it against arithmetic it has never seen.
int writeConvertedFrame(const char* basePath) {
    constexpr unsigned kWidth = kSweepWidth;
    constexpr unsigned kHeight = 48;
    // Luma sweeps left to right, and each 8x8 chroma block carries its own U and
    // V pair, so the image visits a wide spread of colours.
    const std::vector<unsigned char> frame =
            makeYu12(kWidth, kHeight, sweepLuma, blockU, blockV);
    std::vector<unsigned char> rgba(static_cast<size_t>(kWidth) * kHeight * 4, 0);
    if (!androidbox::camera::convertYu12ToRgba(frame.data(), kWidth, kHeight, kWidth, kWidth,
                                               kHeight, rgba.data())) {
        std::printf("FAIL the frame could not be converted\n");
        return 1;
    }
    const std::string base(basePath);
    FILE* frameFile = std::fopen((base + ".yu12").c_str(), "wb");
    FILE* rgbaFile = std::fopen((base + ".rgba").c_str(), "wb");
    if (frameFile == nullptr || rgbaFile == nullptr) {
        std::printf("FAIL could not write %s\n", basePath);
        return 1;
    }
    std::fwrite(frame.data(), 1, frame.size(), frameFile);
    std::fwrite(rgba.data(), 1, rgba.size(), rgbaFile);
    std::fclose(frameFile);
    std::fclose(rgbaFile);
    std::printf("pixels: wrote a %ux%u frame and its conversion\n", kWidth, kHeight);
    return 0;
}

// Rotation is easy to get subtly wrong - a quarter turn that goes the wrong way
// looks right on a square test frame - so the frame here is deliberately
// asymmetric in both size and content.
void testRotationTurnsThePictureClockwise() {
    const uint32_t width = 4;
    const uint32_t height = 2;
    std::vector<uint8_t> frame(width * height + (width * height) / 2, 0);
    // Luma: 1 2 3 4
    //       5 6 7 8
    for (uint32_t index = 0; index < width * height; ++index) {
        frame[index] = static_cast<uint8_t>(index + 1);
    }
    // Chroma planes are constant so they cannot mask a luma mistake. Each is a
    // quarter of the luma plane, half in each direction.
    const size_t chroma = static_cast<size_t>(width / 2) * (height / 2);
    std::fill(frame.begin() + width * height, frame.begin() + width * height + chroma, 100);
    std::fill(frame.begin() + width * height + chroma, frame.end(), 200);

    uint32_t outWidth = 0;
    uint32_t outHeight = 0;
    std::vector<uint8_t> rotated;

    rotateYu12(frame.data(), width, height, width, 0, &rotated, &outWidth, &outHeight);
    expectTrue(outWidth == 4 && outHeight == 2, "no rotation keeps the frame landscape");
    expectTrue(rotated[0] == 1 && rotated[3] == 4 && rotated[4] == 5 && rotated[7] == 8,
          "no rotation leaves the pixels alone");

    rotateYu12(frame.data(), width, height, width, 90, &rotated, &outWidth, &outHeight);
    expectTrue(outWidth == 2 && outHeight == 4, "a quarter turn swaps the dimensions");
    // Clockwise: the first row of the source becomes the last column.
    expectTrue(rotated[0] == 5, "the top left of a quarter turn is the bottom left of the source");
    expectTrue(rotated[1] == 1, "the top right of a quarter turn is the top left of the source");
    expectTrue(rotated[6] == 8, "the bottom left of a quarter turn is the bottom right of the source");
    expectTrue(rotated[7] == 4, "the bottom right of a quarter turn is the top right of the source");

    rotateYu12(frame.data(), width, height, width, 180, &rotated, &outWidth, &outHeight);
    expectTrue(outWidth == 4 && outHeight == 2, "half a turn keeps the dimensions");
    expectTrue(rotated[0] == 8 && rotated[3] == 5 && rotated[4] == 4 && rotated[7] == 1,
          "half a turn reverses the pixels");

    rotateYu12(frame.data(), width, height, width, 270, &rotated, &outWidth, &outHeight);
    expectTrue(outWidth == 2 && outHeight == 4, "three quarters turn swaps the dimensions");
    expectTrue(rotated[0] == 4, "the top left of three quarters is the top right of the source");
    expectTrue(rotated[1] == 8, "the top right of three quarters is the bottom right of the source");

    // Chroma has to move with the picture, or the colour lands on the wrong part
    // of the frame.
    rotateYu12(frame.data(), width, height, width, 90, &rotated, &outWidth, &outHeight);
    expectTrue(rotated[outWidth * outHeight] == 100,
          "the first chroma plane travels with the luma plane");
    expectTrue(rotated[outWidth * outHeight + (outWidth * outHeight) / 4] == 200,
          "the second chroma plane travels with the luma plane");

    // A value that is not a quarter turn is not a rotation.
    rotateYu12(frame.data(), width, height, width, 45, &rotated, &outWidth, &outHeight);
    expectTrue(outWidth == 4 && outHeight == 2, "an angle that is not a quarter turn is ignored");
}

void testRgbaToYuv601FullRangePrimaries() {
    constexpr unsigned kWidth = 4;
    constexpr unsigned kHeight = 4;
    std::vector<unsigned char> rgba(kWidth * kHeight * 4, 0xff);
    const unsigned char colors[4][3] = {
            {255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 255}};
    for (unsigned row = 0; row < kHeight; ++row) {
        for (unsigned column = 0; column < kWidth; ++column) {
            const unsigned block = (row / 2) * 2 + column / 2;
            const size_t index = (static_cast<size_t>(row) * kWidth + column) * 4;
            rgba[index] = colors[block][0];
            rgba[index + 1] = colors[block][1];
            rgba[index + 2] = colors[block][2];
        }
    }
    std::vector<unsigned char> y(kWidth * kHeight, 0);
    std::vector<unsigned char> u(kWidth * kHeight / 4, 0);
    std::vector<unsigned char> v(kWidth * kHeight / 4, 0);
    androidbox::camera::Yuv420Planes planes;
    planes.y = y.data();
    planes.yRowStride = kWidth;
    planes.u = u.data();
    planes.uRowStride = kWidth / 2;
    planes.v = v.data();
    planes.vRowStride = kWidth / 2;
    expectTrue(androidbox::camera::convertRgbaToYuv420(rgba.data(), kWidth, kHeight, false, false,
                                                       planes),
               "RGBA to BT.601 reports success");
    expectEq(y[0], 76, "BT.601 red luma");
    expectEq(u[0], 85, "BT.601 red u");
    expectEq(v[0], 255, "BT.601 red v");
    expectEq(y[2], 150, "BT.601 green luma");
    expectEq(u[1], 43, "BT.601 green u");
    expectEq(v[1], 21, "BT.601 green v");
    expectEq(y[8], 29, "BT.601 blue luma");
    expectEq(u[2], 255, "BT.601 blue u");
    expectEq(v[2], 107, "BT.601 blue v");
    expectEq(y[10], 255, "BT.601 white luma");
    expectEq(u[3], 128, "BT.601 white u");
    expectEq(v[3], 128, "BT.601 white v");
}

void testRgbaToYuv709UsesThe709Matrix() {
    constexpr unsigned kSize = 2;
    std::vector<unsigned char> rgba(kSize * kSize * 4, 0xff);
    for (size_t index = 0; index < rgba.size(); index += 4) {
        rgba[index] = 255;
        rgba[index + 1] = 0;
        rgba[index + 2] = 0;
    }
    std::vector<unsigned char> y(kSize * kSize, 0);
    std::vector<unsigned char> u(1, 0);
    std::vector<unsigned char> v(1, 0);
    androidbox::camera::Yuv420Planes planes;
    planes.y = y.data();
    planes.yRowStride = kSize;
    planes.u = u.data();
    planes.uRowStride = 1;
    planes.v = v.data();
    planes.vRowStride = 1;
    expectTrue(androidbox::camera::convertRgbaToYuv420(rgba.data(), kSize, kSize, true, false,
                                                       planes),
               "RGBA to BT.709 reports success");
    expectEq(y[0], 54, "BT.709 red luma");
    expectEq(u[0], 99, "BT.709 red u");
    expectEq(v[0], 255, "BT.709 red v");
}

void testRgbaToYuvLimitedRange() {
    constexpr unsigned kSize = 2;
    std::vector<unsigned char> rgba(kSize * kSize * 4, 0xff);
    for (size_t index = 0; index < rgba.size(); index += 4) {
        rgba[index] = 255;
        rgba[index + 1] = 0;
        rgba[index + 2] = 0;
    }
    std::vector<unsigned char> y(kSize * kSize, 0);
    std::vector<unsigned char> u(1, 0);
    std::vector<unsigned char> v(1, 0);
    androidbox::camera::Yuv420Planes planes;
    planes.y = y.data();
    planes.yRowStride = kSize;
    planes.u = u.data();
    planes.uRowStride = 1;
    planes.v = v.data();
    planes.vRowStride = 1;
    expectTrue(androidbox::camera::convertRgbaToYuv420(rgba.data(), kSize, kSize, false, true,
                                                       planes),
               "RGBA to limited-range YUV reports success");
    expectEq(y[0], 81, "limited red luma");
    expectEq(u[0], 90, "limited red u");
    expectEq(v[0], 240, "limited red v");
}

int main(int argc, char** argv) {
    testPlanarCopyIsExact();
    testInterleavedChromaHonoursPixelStride();
    testDownscaleAveragesLuma();
    testUpscaleFillsEveryOutputPixel();
    testRgbaConversionUsesTheSameSamples();
    testRgbaConversionFollowsTheColourMatrix();
    testRgbaToYuv601FullRangePrimaries();
    testRgbaToYuv709UsesThe709Matrix();
    testRgbaToYuvLimitedRange();
    testRotationTurnsThePictureClockwise();
    testMissingPlanesAreRefused();
    if (argc > 1 && writeConvertedFrame(argv[1]) != 0) {
        return 1;
    }
    if (failures == 0) {
        std::printf("pixels: all checks passed\n");
        return 0;
    }
    std::printf("pixels: %d check(s) failed\n", failures);
    return 1;
}
