// Turn the loopback camera's frames into the pixels an output stream wants.
#include "pixels.h"

#include <cstring>

#include <algorithm>

namespace androidbox {
namespace camera {

namespace {

// Limited-range BT.601 YUV to RGB, the conversion the host's webcam frames use.
inline void yuvToRgba(uint8_t y, uint8_t u, uint8_t v, uint8_t* out) {
    const int c = static_cast<int>(y) - 16;
    const int d = static_cast<int>(u) - 128;
    const int e = static_cast<int>(v) - 128;
    int r = (298 * c + 409 * e + 128) >> 8;
    int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
    int b = (298 * c + 516 * d + 128) >> 8;
    out[0] = static_cast<uint8_t>(std::min(255, std::max(0, r)));
    out[1] = static_cast<uint8_t>(std::min(255, std::max(0, g)));
    out[2] = static_cast<uint8_t>(std::min(255, std::max(0, b)));
    out[3] = 0xff;
}

inline uint8_t clampByte(int value) {
    return static_cast<uint8_t>(std::min(255, std::max(0, value)));
}

// Full-range RGB -> YUV. The chroma denominators differ between BT.601 and
// BT.709, which is the whole reason a BT.709 stream cannot just reuse BT.601
// bytes with a different dataspace label.
inline void rgbToYuvFull(int r, int g, int b, bool bt709, int* y, int* u, int* v) {
    if (bt709) {
        *y = (13933 * r + 46871 * g + 4732 * b + 32768) >> 16;
        *u = ((b - *y) * 35325 + 128 * 65536 + 32768) >> 16;
        *v = ((r - *y) * 41610 + 128 * 65536 + 32768) >> 16;
    } else {
        *y = (19595 * r + 38470 * g + 7471 * b + 32768) >> 16;
        *u = ((b - *y) * 36962 + 128 * 65536 + 32768) >> 16;
        *v = ((r - *y) * 46727 + 128 * 65536 + 32768) >> 16;
    }
}

inline uint8_t limitedY(int y) {
    return clampByte((16 * 255 + 219 * y + 127) / 255);
}

inline uint8_t limitedChroma(int value) {
    return clampByte((128 * 255 + 224 * (value - 128) + 127) / 255);
}

}  // namespace

bool convertYu12ToRgba(const uint8_t* yu12, uint32_t width, uint32_t height, uint32_t stride,
                       uint32_t outWidth, uint32_t outHeight, uint8_t* rgba) {
    if (width == 0 || height == 0 || outWidth == 0 || outHeight == 0) {
        return false;
    }
    const size_t plane = static_cast<size_t>(stride) * height;
    const uint8_t* yPlane = yu12;
    const uint8_t* uPlane = yu12 + plane;
    const uint8_t* vPlane = uPlane + plane / 4;
    const uint32_t chromaStride = stride / 2;
    const uint32_t chromaHeight = height / 2;

    for (uint32_t row = 0; row < outHeight; ++row) {
        // Box sampling over the source rows that map onto this output row keeps
        // a downscaled frame from dropping most of the detail.
        const uint32_t firstRow = row * height / outHeight;
        // When the output is larger than the source, several output pixels map
        // onto the same source pixel and the integer-divided range can be empty.
        // An empty range means "enlarge this sample", not "write black".
        const uint32_t lastRow = std::max(firstRow + 1, (row + 1) * height / outHeight);
        uint8_t* out = rgba + static_cast<size_t>(row) * outWidth * 4;
        for (uint32_t column = 0; column < outWidth; ++column) {
            const uint32_t firstColumn = column * width / outWidth;
            const uint32_t lastColumn =
                    std::max(firstColumn + 1, (column + 1) * width / outWidth);
            uint32_t ySum = 0;
            uint32_t yCount = 0;
            for (uint32_t sourceRow = firstRow; sourceRow < lastRow; ++sourceRow) {
                const uint8_t* line = yPlane + static_cast<size_t>(sourceRow) * stride;
                for (uint32_t sourceColumn = firstColumn; sourceColumn < lastColumn;
                     ++sourceColumn) {
                    ySum += line[sourceColumn];
                    ++yCount;
                }
            }
            const uint32_t chromaRow =
                    std::min(chromaHeight - 1, (firstRow + lastRow) / 2 / 2);
            const uint32_t chromaColumn =
                    std::min(chromaStride - 1, (firstColumn + lastColumn) / 2 / 2);
            const uint8_t u = uPlane[static_cast<size_t>(chromaRow) * chromaStride + chromaColumn];
            const uint8_t v = vPlane[static_cast<size_t>(chromaRow) * chromaStride + chromaColumn];
            yuvToRgba(static_cast<uint8_t>(yCount ? ySum / yCount : 0), u, v, out);
            out += 4;
        }
    }
    return true;
}

bool convertYu12ToYuv420(const uint8_t* yu12, uint32_t width, uint32_t height, uint32_t stride,
                         uint32_t outWidth, uint32_t outHeight, const Yuv420Planes& planes) {
    if (width == 0 || height == 0 || outWidth == 0 || outHeight == 0) {
        return false;
    }
    if (planes.y == nullptr || planes.u == nullptr || planes.v == nullptr) {
        return false;
    }
    const size_t plane = static_cast<size_t>(stride) * height;
    const uint8_t* yPlane = yu12;
    const uint8_t* uPlane = yu12 + plane;
    const uint8_t* vPlane = uPlane + plane / 4;
    const uint32_t chromaStride = stride / 2;
    const uint32_t chromaHeight = height / 2;

    // The luma plane is box sampled exactly like the RGBA conversion, so a
    // downscaled preview keeps the detail a nearest neighbour would drop.
    for (uint32_t row = 0; row < outHeight; ++row) {
        const uint32_t firstRow = row * height / outHeight;
        // When the output is larger than the source, several output pixels map
        // onto the same source pixel and the integer-divided range can be empty.
        // An empty range means "enlarge this sample", not "write black".
        const uint32_t lastRow = std::max(firstRow + 1, (row + 1) * height / outHeight);
        uint8_t* out = planes.y + static_cast<size_t>(row) * planes.yRowStride;
        for (uint32_t column = 0; column < outWidth; ++column) {
            const uint32_t firstColumn = column * width / outWidth;
            const uint32_t lastColumn =
                    std::max(firstColumn + 1, (column + 1) * width / outWidth);
            uint32_t ySum = 0;
            uint32_t yCount = 0;
            for (uint32_t sourceRow = firstRow; sourceRow < lastRow; ++sourceRow) {
                const uint8_t* line = yPlane + static_cast<size_t>(sourceRow) * stride;
                for (uint32_t sourceColumn = firstColumn; sourceColumn < lastColumn;
                     ++sourceColumn) {
                    ySum += line[sourceColumn];
                    ++yCount;
                }
            }
            out[column] = static_cast<uint8_t>(yCount ? ySum / yCount : 0);
        }
    }

    // Chroma is half resolution in both directions, so one source chroma sample
    // covers a two by two block of output pixels.
    const uint32_t outChromaWidth = (outWidth + 1) / 2;
    const uint32_t outChromaHeight = (outHeight + 1) / 2;
    for (uint32_t row = 0; row < outChromaHeight; ++row) {
        const uint32_t sourceRow =
                std::min(chromaHeight - 1, (row * outHeight / outChromaHeight) / 2);
        uint8_t* uOut = planes.u + static_cast<size_t>(row) * planes.uRowStride;
        uint8_t* vOut = planes.v + static_cast<size_t>(row) * planes.vRowStride;
        for (uint32_t column = 0; column < outChromaWidth; ++column) {
            const uint32_t sourceColumn =
                    std::min(chromaStride - 1, (column * outWidth / outChromaWidth) / 2);
            const size_t index = static_cast<size_t>(sourceRow) * chromaStride + sourceColumn;
            uOut[column * planes.uPixelStride] = uPlane[index];
            vOut[column * planes.vPixelStride] = vPlane[index];
        }
    }
    return true;
}


bool convertRgbaToYuv420(const uint8_t* rgba, uint32_t width, uint32_t height, bool bt709,
                        bool limitedRange, const Yuv420Planes& planes) {
    if (rgba == nullptr || width == 0 || height == 0 || planes.y == nullptr ||
        planes.u == nullptr || planes.v == nullptr) {
        return false;
    }
    const uint32_t chromaWidth = (width + 1) / 2;
    const uint32_t chromaHeight = (height + 1) / 2;
    for (uint32_t chromaRow = 0; chromaRow < chromaHeight; ++chromaRow) {
        for (uint32_t chromaColumn = 0; chromaColumn < chromaWidth; ++chromaColumn) {
            int uSum = 0;
            int vSum = 0;
            int count = 0;
            for (uint32_t dy = 0; dy < 2; ++dy) {
                const uint32_t row = chromaRow * 2 + dy;
                if (row >= height) {
                    break;
                }
                for (uint32_t dx = 0; dx < 2; ++dx) {
                    const uint32_t column = chromaColumn * 2 + dx;
                    if (column >= width) {
                        break;
                    }
                    const uint8_t* pixel =
                            rgba + (static_cast<size_t>(row) * width + column) * 4;
                    int y = 0;
                    int u = 0;
                    int v = 0;
                    rgbToYuvFull(pixel[0], pixel[1], pixel[2], bt709, &y, &u, &v);
                    planes.y[static_cast<size_t>(row) * planes.yRowStride + column] =
                            limitedRange ? limitedY(y) : clampByte(y);
                    uSum += u;
                    vSum += v;
                    ++count;
                }
            }
            const int u = count != 0 ? uSum / count : 128;
            const int v = count != 0 ? vSum / count : 128;
            planes.u[static_cast<size_t>(chromaRow) * planes.uRowStride +
                     chromaColumn * planes.uPixelStride] =
                    limitedRange ? limitedChroma(u) : clampByte(u);
            planes.v[static_cast<size_t>(chromaRow) * planes.vRowStride +
                     chromaColumn * planes.vPixelStride] =
                    limitedRange ? limitedChroma(v) : clampByte(v);
        }
    }
    return true;
}

void rotateYu12(const uint8_t* yu12, uint32_t width, uint32_t height, uint32_t stride,
                int32_t degrees, std::vector<uint8_t>* rotated, uint32_t* rotatedWidth,
                uint32_t* rotatedHeight) {
    const int32_t snapped = ((degrees % 360) + 360) % 360;
    const bool turn = (snapped == 90 || snapped == 180 || snapped == 270) && width > 1 &&
                      height > 1;
    const uint32_t outWidth = turn && snapped != 180 ? height : width;
    const uint32_t outHeight = turn && snapped != 180 ? width : height;
    if (rotatedWidth != nullptr) {
        *rotatedWidth = outWidth;
    }
    if (rotatedHeight != nullptr) {
        *rotatedHeight = outHeight;
    }
    if (rotated == nullptr) {
        return;
    }
    const size_t outPlane = static_cast<size_t>(outWidth) * outHeight;
    rotated->assign(outPlane + outPlane / 2, 0);

    // Luma is rotated plane by plane: chroma planes are the same picture at half
    // the size, so the identical mapping applies to them with halved dimensions.
    auto rotatePlane = [&](const uint8_t* source, uint32_t sourceStride, uint32_t planeWidth,
                           uint32_t planeHeight, uint8_t* target) {
        if (!turn) {
            for (uint32_t y = 0; y < planeHeight; ++y) {
                memcpy(target + static_cast<size_t>(y) * planeWidth,
                       source + static_cast<size_t>(y) * sourceStride, planeWidth);
            }
            return;
        }
        const uint32_t targetWidth = snapped == 180 ? planeWidth : planeHeight;
        for (uint32_t y = 0; y < planeHeight; ++y) {
            for (uint32_t x = 0; x < planeWidth; ++x) {
                const uint8_t value = source[static_cast<size_t>(y) * sourceStride + x];
                uint32_t targetX = 0;
                uint32_t targetY = 0;
                if (snapped == 90) {
                    // A quarter turn clockwise: the top row becomes the right
                    // column, read bottom to top.
                    targetX = planeHeight - 1 - y;
                    targetY = x;
                } else if (snapped == 180) {
                    targetX = planeWidth - 1 - x;
                    targetY = planeHeight - 1 - y;
                } else {
                    targetX = y;
                    targetY = planeWidth - 1 - x;
                }
                target[static_cast<size_t>(targetY) * targetWidth + targetX] = value;
            }
        }
    };

    const size_t sourcePlane = static_cast<size_t>(stride) * height;
    rotatePlane(yu12, stride, width, height, rotated->data());
    rotatePlane(yu12 + sourcePlane, stride / 2, width / 2, height / 2,
                rotated->data() + outPlane);
    rotatePlane(yu12 + sourcePlane + sourcePlane / 4, stride / 2, width / 2, height / 2,
                rotated->data() + outPlane + outPlane / 4);
}

}  // namespace camera
}  // namespace androidbox
