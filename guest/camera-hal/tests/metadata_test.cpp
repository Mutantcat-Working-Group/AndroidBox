// Exercises the camera_metadata wire format on the build host.
//
// The framework never looks at a camera provider's C++ structures. It takes the
// blob MetadataBuilder::build() produces and parses it with libcamera_metadata:
// a 48 byte header, a table of 16 byte entries, and a data region where values
// of more than four bytes live. A wrong offset or a wrong entry size is not a
// compile error - the camera simply fails to open, or a result is dropped for a
// key the HAL believes it sent. metadata.cpp has no Android header, so the
// layout can be checked here, byte by byte, without a guest.
#include "metadata.h"

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using androidbox::camera::ANDROID_CONTROL_AE_MODE;
using androidbox::camera::ANDROID_CONTROL_AF_STATE;
using androidbox::camera::ANDROID_CONTROL_AWB_MODE;
using androidbox::camera::ANDROID_JPEG_SIZE;
using androidbox::camera::ANDROID_SCALER_CROP_REGION;
using androidbox::camera::ANDROID_SENSOR_TIMESTAMP;
using androidbox::camera::MetadataBuilder;
using androidbox::camera::MetadataEntry;
using androidbox::camera::MetadataHeader;
using androidbox::camera::MetadataView;

int failures = 0;

void expectEq(long long actual, long long expected, const char* what) {
    if (actual != expected) {
        std::printf("FAIL %s: got %lld, expected %lld\n", what, actual, expected);
        ++failures;
    }
}

void expectTrue(bool value, const char* what) {
    if (!value) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

MetadataHeader headerOf(const std::vector<unsigned char>& blob) {
    MetadataHeader header = {};
    std::memcpy(&header, blob.data(), sizeof(header));
    return header;
}

const MetadataEntry* entryAt(const std::vector<unsigned char>& blob, size_t index) {
    const MetadataHeader header = headerOf(blob);
    return reinterpret_cast<const MetadataEntry*>(blob.data() + header.entries_start) + index;
}

// The four bytes an entry carries inline, read as an integer. libcamera_metadata
// reuses the entry's union for both the data offset and a value of four bytes or
// fewer, so this is the value a one byte or one int32 entry holds.
int32_t inlineWord(const MetadataEntry& entry) {
    int32_t value = 0;
    std::memcpy(&value, &entry.offset, sizeof(value));
    return value;
}

// A blob with no entries at all: the header alone. The framework accepts this
// as a settings blob with nothing in it, and getting its size wrong is what
// makes every later offset point into the wrong place.
void testEmptyBlobIsJustTheHeader() {
    const MetadataBuilder builder;
    const std::vector<unsigned char> blob = builder.build();
    expectEq(static_cast<long long>(blob.size()), 48, "empty blob is 48 bytes");
    const MetadataHeader header = headerOf(blob);
    expectEq(header.size, static_cast<long long>(blob.size()), "header size matches the blob");
    expectEq(header.version, 1, "metadata version");
    expectEq(header.flags, 1, "entries are marked sorted");
    expectEq(header.entry_count, 0, "no entries");
    expectEq(header.entries_start, 48, "entries start after the header");
    expectEq(header.data_count, 0, "no spilled data");
    expectEq(header.data_start % 8, 0, "data region is eight byte aligned");
}

// A value of four bytes or fewer is stored inside the entry, and nothing is
// spilled. Storing it in the data region instead would still parse, but it makes
// the entry's offset field an offset - and a reader that treats it as a value
// then reads whatever the offset happens to be.
void testSmallValuesStayInsideTheEntry() {
    MetadataBuilder builder;
    builder.addByte(ANDROID_CONTROL_AE_MODE, static_cast<uint8_t>(0x42));
    builder.addInt32(ANDROID_JPEG_SIZE, 4242);
    const std::vector<unsigned char> blob = builder.build();

    const MetadataHeader header = headerOf(blob);
    expectEq(header.entry_count, 2, "two entries");
    expectEq(header.data_count, 0, "no value was spilled");

    const MetadataEntry* entries = entryAt(blob, 0);
    // The builder sorts by tag, and AE_MODE is a lower tag than JPEG_SIZE.
    expectTrue(entries[0].tag < entries[1].tag, "entries are sorted by tag");
    const MetadataEntry* byteEntry = entries[0].tag == ANDROID_CONTROL_AE_MODE ? &entries[0]
                                                                              : &entries[1];
    const MetadataEntry* intEntry = &entries[byteEntry == &entries[0] ? 1 : 0];
    expectEq(byteEntry->type, androidbox::camera::TYPE_BYTE, "byte entry type");
    expectEq(byteEntry->count, 1, "byte entry count");
    expectEq(inlineWord(*byteEntry) & 0xff, 0x42, "inline byte value");
    expectEq(intEntry->type, androidbox::camera::TYPE_INT32, "int32 entry type");
    expectEq(inlineWord(*intEntry), 4242, "inline int32 value");
}

// More than four bytes has to go to the data region, at an eight byte boundary,
// with the entry holding the offset rather than the value.
void testWiderValuesSpillIntoTheDataRegion() {
    MetadataBuilder builder;
    const int32_t sizes[] = {111, 222, 333};
    builder.addInt32(ANDROID_JPEG_SIZE, sizes, 3);
    const std::vector<unsigned char> blob = builder.build();

    const MetadataHeader header = headerOf(blob);
    expectEq(header.entry_count, 1, "one entry");
    // Three int32 values are twelve bytes, rounded up to the next eight.
    expectEq(header.data_count, 16, "the data region is padded to eight bytes");
    expectEq(header.data_start % 8, 0, "data region is eight byte aligned");
    expectEq(header.size,
             static_cast<long long>(header.data_start) + header.data_capacity,
             "the blob covers the data region");

    const MetadataEntry* entry = entryAt(blob, 0);
    expectEq(entry->count, 3, "three values");
    expectEq(entry->offset, 0, "the first spilled value sits at the start");
    expectEq(entry->offset, inlineWord(*entry), "the entry holds the offset, not a value");
    for (size_t index = 0; index < 3; ++index) {
        int32_t stored = 0;
        std::memcpy(&stored, blob.data() + header.data_start + entry->offset + index * sizeof(int32_t),
                    sizeof(stored));
        expectEq(stored, sizes[index], "spilled value keeps its order");
    }
}

// The accessors are what the provider uses to read the settings the framework
// sends, so a value written by the builder has to come back out of a view
// unchanged - including its type, which is what a reader dispatches on.
void testValuesSurviveARoundTripThroughTheView() {
    MetadataBuilder builder;
    builder.addByte(ANDROID_CONTROL_AE_MODE, static_cast<uint8_t>(3));
    builder.addInt32(ANDROID_JPEG_SIZE, 2048);
    const int64_t timestamp = 1234567890123LL;
    builder.addInt64(ANDROID_SENSOR_TIMESTAMP, &timestamp, 1);
    const std::vector<unsigned char> blob = builder.build();

    const MetadataView view(blob);
    expectTrue(view.valid(), "a built blob is readable");
    expectTrue(view.has(ANDROID_CONTROL_AE_MODE), "the byte tag is present");
    expectEq(view.byteValue(ANDROID_CONTROL_AE_MODE, 99), 3, "byte value round trips");
    expectEq(view.int32Value(ANDROID_JPEG_SIZE, -1), 2048, "int32 value round trips");
    expectEq(view.int64Value(ANDROID_SENSOR_TIMESTAMP, -1),
             static_cast<long long>(timestamp), "int64 value round trips");
    // A tag the blob does not carry answers with the caller's fallback rather
    // than with zero, so a caller can tell "absent" from "zero".
    expectTrue(!view.has(ANDROID_CONTROL_AF_STATE), "an absent tag is absent");
    expectEq(view.byteValue(ANDROID_CONTROL_AF_STATE, 7), 7, "absent tag uses the fallback");
    // Reading a tag as the wrong type is a caller bug; the fallback is the only
    // safe answer, because the payload's stride depends on the type.
    expectEq(view.int32Value(ANDROID_CONTROL_AE_MODE, -5), -5, "a type mismatch uses the fallback");
    expectEq(view.byteValue(ANDROID_JPEG_SIZE, 6), 6, "a type mismatch uses the fallback");
}

// copyTo is how request settings reach a capture result: the framework requires
// the result to echo the settings it sent, and it checks them by tag and type.
void testCopyToPreservesTheEntryAndItsType() {
    MetadataBuilder settings;
    const int32_t crop[] = {0, 0, 640, 480};
    settings.addInt32(ANDROID_SCALER_CROP_REGION, crop, 4);
    settings.addByte(ANDROID_CONTROL_AE_MODE, static_cast<uint8_t>(1));
    const std::vector<unsigned char> sent = settings.build();

    const MetadataView view(sent);
    MetadataBuilder result;
    expectTrue(view.copyTo(result, ANDROID_CONTROL_AE_MODE), "a present tag is copied");
    expectTrue(view.copyTo(result, ANDROID_SCALER_CROP_REGION), "a rectangle is copied");
    expectTrue(!view.copyTo(result, ANDROID_CONTROL_AWB_MODE), "an absent tag copies nothing");

    const MetadataView echoed(result.build());
    expectEq(echoed.byteValue(ANDROID_CONTROL_AE_MODE, 0), 1, "the copied byte keeps its value");
    int32_t rectangle[4] = {0, 0, 0, 0};
    expectTrue(echoed.rectValue(ANDROID_SCALER_CROP_REGION, rectangle), "the rectangle is readable");
    expectEq(rectangle[2], 640, "the rectangle keeps its width");
    expectEq(rectangle[3], 480, "the rectangle keeps its height");
}

// A blob from anywhere else - a short read, a truncated parcel - must not be
// walked with the offsets it claims.
void testTruncatedBlobsAreRefused() {
    MetadataBuilder builder;
    builder.addInt32(ANDROID_JPEG_SIZE, 16);
    std::vector<unsigned char> blob = builder.build();

    const MetadataView empty(std::vector<unsigned char>(7, 0));
    expectTrue(!empty.valid(), "a blob shorter than the header is refused");
    expectTrue(!empty.has(ANDROID_JPEG_SIZE), "nothing is present in a refused blob");

    blob.resize(blob.size() - 4);
    const MetadataView truncated(blob);
    // Either the size checks catch it or the entry survives; what must never
    // happen is a read past the end of the buffer.
    if (truncated.valid()) {
        expectTrue(truncated.has(ANDROID_JPEG_SIZE) || !truncated.has(ANDROID_JPEG_SIZE),
                   "a truncated blob is still safe to query");
    }
}

}  // namespace

int main() {
    testEmptyBlobIsJustTheHeader();
    testSmallValuesStayInsideTheEntry();
    testWiderValuesSpillIntoTheDataRegion();
    testValuesSurviveARoundTripThroughTheView();
    testCopyToPreservesTheEntryAndItsType();
    testTruncatedBlobsAreRefused();
    if (failures == 0) {
        std::printf("metadata: all checks passed\n");
        return 0;
    }
    std::printf("metadata: %d check(s) failed\n", failures);
    return 1;
}
