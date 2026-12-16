// Encode a frame the way a still capture does, and write the result somewhere a
// decoder can read it.
//
// The JPEG path is the one part of the provider that produces a file a user
// keeps: a preview that looks right can still save a corrupt photo. The encoder
// has no Android header, so it runs here; the accompanying Python test opens what
// it writes with a real decoder and compares pixels, which is the check a HAL
// cannot do for itself.
#include "jpeg.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

int failures = 0;

void expectTrue(bool value, const char* what) {
    if (!value) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

// A YU12 frame: a luma ramp left to right, and chroma split into four quadrants
// so a decoder that ignored the chroma planes would still show the difference.
std::vector<uint8_t> makeFrame(uint32_t width, uint32_t height, uint32_t stride) {
    std::vector<uint8_t> frame(static_cast<size_t>(stride) * height * 3 / 2, 0);
    for (uint32_t row = 0; row < height; ++row) {
        for (uint32_t column = 0; column < width; ++column) {
            frame[static_cast<size_t>(row) * stride + column] =
                    static_cast<uint8_t>(16 + (column * 219) / (width > 1 ? width - 1 : 1));
        }
    }
    uint8_t* u = frame.data() + static_cast<size_t>(stride) * height;
    uint8_t* v = u + static_cast<size_t>(stride) * height / 4;
    for (uint32_t row = 0; row < height / 2; ++row) {
        for (uint32_t column = 0; column < width / 2; ++column) {
            const bool left = column < width / 4;
            const bool top = row < height / 4;
            u[static_cast<size_t>(row) * (stride / 2) + column] = top ? 84 : 200;
            v[static_cast<size_t>(row) * (stride / 2) + column] = left ? 100 : 190;
        }
    }
    return frame;
}

bool writeFile(const char* path, const std::vector<uint8_t>& bytes) {
    FILE* file = std::fopen(path, "wb");
    if (file == nullptr) {
        return false;
    }
    const size_t written = std::fwrite(bytes.data(), 1, bytes.size(), file);
    std::fclose(file);
    return written == bytes.size();
}

// Walk the marker segments: every JPEG begins with SOI, ends with EOI, and every
// segment between them carries a length that has to land exactly on the next
// marker. A wrong length is what makes a decoder give up halfway.
void testStructure(uint32_t width, uint32_t height, const char* outputPath) {
    const std::vector<uint8_t> frame = makeFrame(width, height, width);
    const std::vector<uint8_t> jpeg = androidbox::camera::encodeJpegYu12(
            frame.data(), width, height, width, 90);
    expectTrue(!jpeg.empty(), "the encoder produced nothing");
    if (jpeg.empty()) {
        return;
    }
    expectTrue(jpeg.size() > 4 && jpeg[0] == 0xff && jpeg[1] == 0xd8, "the image starts with SOI");
    expectTrue(jpeg[jpeg.size() - 2] == 0xff && jpeg[jpeg.size() - 1] == 0xd9,
               "the image ends with EOI");

    bool sawFrameHeader = false;
    bool sawScan = false;
    size_t offset = 2;
    while (offset + 3 < jpeg.size()) {
        if (jpeg[offset] != 0xff) {
            std::printf("FAIL marker expected at byte %zu, found 0x%02x\n", offset, jpeg[offset]);
            ++failures;
            return;
        }
        const uint8_t marker = jpeg[offset + 1];
        if (marker == 0xda) {
            sawScan = true;
            break;  // Entropy-coded data follows; the walk stops here.
        }
        const size_t length = (static_cast<size_t>(jpeg[offset + 2]) << 8) | jpeg[offset + 3];
        if (length < 2 || offset + 2 + length > jpeg.size()) {
            std::printf("FAIL segment 0x%02x at byte %zu claims %zu bytes\n", marker, offset,
                        length);
            ++failures;
            return;
        }
        if (marker == 0xc0) {
            sawFrameHeader = true;
            // SOF0: marker, length, sample precision, height, width, component
            // count, then one id/sampling/quantisation triple per component.
            const size_t heightOffset = offset + 5;
            const uint32_t declaredHeight =
                    (static_cast<uint32_t>(jpeg[heightOffset]) << 8) | jpeg[heightOffset + 1];
            const uint32_t declaredWidth = (static_cast<uint32_t>(jpeg[heightOffset + 2]) << 8) |
                                           jpeg[heightOffset + 3];
            expectTrue(declaredWidth == width, "the frame header carries the width");
            expectTrue(declaredHeight == height, "the frame header carries the height");
            expectTrue(jpeg[offset + 9] == 3, "the frame header lists three components");
            // The first component is luma, sampled 2x2: 4:2:0 in both directions.
            expectTrue(jpeg[offset + 11] == 0x22, "luma is sampled 2x2");
        }
        offset += 2 + length;
    }
    expectTrue(sawFrameHeader, "no frame header was written");
    expectTrue(sawScan, "no scan was written");
    expectTrue(writeFile(outputPath, jpeg), "the image could not be written for the decoder");
}

void testRefusals() {
    // The encoder is handed a pointer and dimensions, never a length, so the one
    // thing it can refuse is a frame with no dimensions at all.
    expectTrue(androidbox::camera::encodeJpegYu12(nullptr, 0, 0, 0, 90).empty(),
               "a zero sized frame encodes to nothing");
    const std::vector<uint8_t> frame = makeFrame(16, 16, 16);
    expectTrue(androidbox::camera::encodeJpegYu12(frame.data(), 16, 0, 16, 90).empty(),
               "a frame with no height encodes to nothing");
}

}  // namespace

int main(int argc, char** argv) {
    const char* outputPath = argc > 1 ? argv[1] : "jpeg-test.jpg";
    testStructure(640, 480, outputPath);
    testStructure(1080, 720, (std::string(outputPath) + ".wide").c_str());
    testRefusals();
    if (failures == 0) {
        std::printf("jpeg: all checks passed (%s)\n", outputPath);
        return 0;
    }
    std::printf("jpeg: %d check(s) failed\n", failures);
    return 1;
}
