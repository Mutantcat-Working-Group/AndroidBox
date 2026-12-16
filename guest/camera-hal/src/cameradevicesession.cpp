// The camera device session: configure streams, then fill them with frames.
#include "cameradevicesession.h"

#include <android/hardware_buffer.h>
#include <android/log.h>

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <utility>

#include <aidl/android/hardware/camera/common/Status.h>
#include <aidl/android/hardware/camera/device/BufferRequest.h>
#include <aidl/android/hardware/camera/device/BufferRequestStatus.h>
#include <aidl/android/hardware/camera/device/BufferStatus.h>
#include <aidl/android/hardware/camera/device/CameraBlob.h>
#include <aidl/android/hardware/camera/device/CameraBlobId.h>
#include <aidl/android/hardware/camera/device/CaptureResult.h>
#include <aidl/android/hardware/camera/device/ErrorCode.h>
#include <aidl/android/hardware/camera/device/ErrorMsg.h>
#include <aidl/android/hardware/camera/device/HalStream.h>
#include <aidl/android/hardware/camera/device/NotifyMsg.h>
#include <aidl/android/hardware/camera/device/ShutterMsg.h>
#include <aidl/android/hardware/camera/device/Stream.h>
#include <aidl/android/hardware/camera/device/StreamBuffer.h>
#include <aidl/android/hardware/camera/device/StreamBufferRet.h>
#include <aidl/android/hardware/camera/device/StreamBuffersVal.h>
#include <aidl/android/hardware/camera/device/StreamConfiguration.h>
#include <aidl/android/hardware/graphics/common/BufferUsage.h>
#include <aidl/android/hardware/graphics/common/Dataspace.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>

#include "characteristics.h"
#include "jpeg.h"
#include "pixels.h"
#include "streamsupport.h"

namespace androidbox {
namespace camera {

namespace {

::ndk::ScopedAStatus internalError() {
    return ::ndk::ScopedAStatus::fromServiceSpecificError(
            static_cast<int32_t>(aidl::android::hardware::camera::common::Status::INTERNAL_ERROR));
}

// kHalPixelFormatYcbcr420888 now lives in streamsupport.h, next to the check
// that decides whether a stream of that format is accepted at all. Gralloc may
// back it with its own YV12 constant, so both are recognised when the layout of
// a locked buffer is decided.
// HAL_PIXEL_FORMAT_YV12 lives in the graphics HAL, not in the NDK's
// AHardwareBuffer list, so its value is spelled out here.
constexpr uint32_t kHalPixelFormatYv12 = 0x32315659u;

// The format to describe a buffer with before it is adopted. Only used as a
// hint: AHardwareBuffer_describe() reports what the framework actually
// allocated, and that is what the fill path dispatches on.
// The orientation an application asked for, snapped to a quarter turn. The tag
// holds degrees clockwise; anything that is not a quarter turn is treated as no
// rotation, which is what the documentation asks of a provider that is handed a
// value it cannot honour.
int32_t jpegOrientationFor(const MetadataView& settings) {
    const int32_t degrees = settings.int32Value(ANDROID_JPEG_ORIENTATION, 0);
    const int32_t snapped = ((degrees % 360) + 360) % 360;
    return snapped % 90 == 0 ? snapped : 0;
}

uint32_t streamAHardwareBufferFormat(bool isBlob, int32_t format) {
    if (isBlob) {
        return AHARDWAREBUFFER_FORMAT_BLOB;
    }
    if (format == kHalPixelFormatYcbcr420888) {
        return AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420;
    }
    return AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
}

bool isYuv420Format(uint32_t format) {
    return format == AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420 || format == kHalPixelFormatYv12;
}

bool isRgbaFormat(uint32_t format) {
    // RGB_888 is packed three bytes per pixel; the fill path writes RGBA8888,
    // so accepting it would overrun the mapping.
    return format == AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM ||
           format == AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM;
}

bool dataspaceIsBt709(::aidl::android::hardware::graphics::common::Dataspace dataspace,
                      uint32_t width, uint32_t height) {
    if (dataspace == ::aidl::android::hardware::graphics::common::Dataspace::UNKNOWN) {
        // Dataspace.aidl recommends BT.709 for YCbCr at 720p and above.
        return static_cast<uint64_t>(width) * height >= 1280ULL * 720;
    }
    constexpr int32_t standardMask = 7 << 16;
    return (static_cast<int32_t>(dataspace) & standardMask) == (1 << 16);
}

bool dataspaceIsLimited(::aidl::android::hardware::graphics::common::Dataspace dataspace) {
    constexpr int32_t rangeMask = 7 << 27;
    const int32_t range = static_cast<int32_t>(dataspace) & rangeMask;
    // UNKNOWN/RANGE_UNSPECIFIED YCbCr is limited range by the dataspace
    // contract; JFIF and BT709_FULL_RANGE explicitly select full range.
    return range == 0 || range == (2 << 27);
}

constexpr const char* kLogTag = "androidbox-camera";

using aidl::android::hardware::camera::common::Status;
using aidl::android::hardware::camera::device::BufferStatus;
using aidl::android::hardware::camera::device::NotifyMsg;
using aidl::android::hardware::camera::device::ShutterMsg;
using aidl::android::hardware::camera::device::StreamBuffer;
using aidl::android::hardware::graphics::common::BufferUsage;
using aidl::android::hardware::graphics::common::Dataspace;
using aidl::android::hardware::graphics::common::PixelFormat;

// The formats this camera accepts for an output stream, minus the YUV one, which
// lives beside the check that accepts it (streamsupport.h). IMPLEMENTATION_DEFINED
// is what the framework uses for a preview surface; it is overridden with
// RGBA_8888 in configureStreams.
constexpr int32_t kHalPixelFormatBlob = 33;
constexpr int32_t kHalPixelFormatImplementationDefined = 34;

// BUFFER_ID_NO_BUFFER from ICameraDeviceCallback.aidl: the buffer the framework
// attached to the request is identified by its frame number and stream, so the
// result carries no buffer id of its own. This HAL never asks the framework for
// extra buffers, which is the only thing a real buffer id is used for.
constexpr int64_t kBufferIdNoBuffer = 0;

// native_handle_t is a system type that the NDK headers leave out, but the
// layout is part of the stable ABI: a version word, the fd and int counts, and
// then the fds followed by the ints.
struct native_handle_t {
    int version;
    int numFds;
    int numInts;
    int data[];
};

// AHardwareBuffer_createFromHandle is exported by libnativewindow but is not
// part of the NDK headers, so it is declared here with the signature the
// platform library actually implements: a descriptor, the handle, a semantics
// bitmask and the out pointer. Calling it with the two-argument shorthand that
// older HALs used leaves the descriptor argument holding a handle instead,
// which the library answers with EINVAL.
extern "C" int AHardwareBuffer_createFromHandle(const AHardwareBuffer_Desc* desc,
                                                const native_handle_t* handle, int32_t semantics,
                                                AHardwareBuffer** outBuffer);

// How many requests may wait for a frame before the oldest is dropped. The
// worker empties this queue into every frame it captures, so in steady state it
// only holds what the framework submitted between two frames. A small bound here
// is what makes the framework spin: each dropped request is answered with
// ERROR_REQUEST, the framework immediately resubmits it, and the resubmission is
// dropped too, so the queue never drains and the framework's own in-flight list
// grows by thousands of requests per second.
constexpr size_t kMaxPendingRequests = 64;

// The spacing given to requests that share one captured frame, so every result
// carries a timestamp larger than the one before it.
constexpr int64_t kFrameTickNs = 1000000;  // 1 ms.

// The bridge may still be starting when the first preview request arrives. Give
// that request time to produce a frame; once startup has been given its chance,
// a starved source must fail quickly so the framework does not spin.
constexpr int kInitialFrameTimeoutMs = 5000;
constexpr int kSteadyStateFrameTimeoutMs = 1000;

// The only semantics value the platform library accepts (it rejects 0 and 1
// with EINVAL). It maps onto GraphicBuffer's TAKE_UNREGISTERED_OWNERSHIP, which
// means the buffer takes the handle over: freeing it here as well is a double
// free, and the heap corruption it causes shows up much later, in whatever the
// next free() happens to be.
constexpr int kHandleSemanticsDefault = 2;

native_handle_t* makeNativeHandle(const CachedBuffer& cached) {
    native_handle_t* handle = static_cast<native_handle_t*>(
            malloc(sizeof(native_handle_t) +
                   (cached.fds.size() + cached.ints.size()) * sizeof(int)));
    if (handle == nullptr) {
        return nullptr;
    }
    handle->version = static_cast<int>(sizeof(native_handle_t));
    handle->numFds = static_cast<int>(cached.fds.size());
    handle->numInts = static_cast<int>(cached.ints.size());
    for (size_t i = 0; i < cached.fds.size(); ++i) {
        // createFromHandle takes ownership of the descriptors in this handle.
        // They must be duplicates: CachedBuffer still owns its copies for the
        // request and for the buffer-id cache, and closes them when it goes away.
        const int owned = cached.fds[i] >= 0 ? dup(cached.fds[i]) : -1;
        if (cached.fds[i] >= 0 && owned < 0) {
            for (size_t previous = 0; previous < i; ++previous) {
                if (handle->data[previous] >= 0) {
                    ::close(handle->data[previous]);
                }
            }
            free(handle);
            return nullptr;
        }
        handle->data[i] = owned;
    }
    for (size_t i = 0; i < cached.ints.size(); ++i) {
        handle->data[cached.fds.size() + i] = cached.ints[i];
    }
    return handle;
}

int fenceFrom(const StreamBuffer& buffer) {
    // A well-formed request carries at most one descriptor in the fence. -1
    // means "no fence", which is what a buffer that was never written to arrives
    // with. The fence belongs to this request even when the handle comes from
    // the buffer-id cache.
    for (const auto& fd : buffer.acquireFence.fds) {
        return fd.get() >= 0 ? dup(fd.get()) : -1;
    }
    return -1;
}

CachedBuffer cacheFrom(const StreamBuffer& buffer) {
    CachedBuffer cached;
    cached.fds.reserve(buffer.buffer.fds.size());
    for (const auto& fd : buffer.buffer.fds) {
        // The descriptor in the request belongs to the request's parcel, so the
        // session keeps a duplicate and closes that when the request is done.
        cached.fds.push_back(fd.get() >= 0 ? dup(fd.get()) : -1);
    }
    cached.ints = buffer.buffer.ints;
    cached.acquireFenceFd = fenceFrom(buffer);
    return cached;
}

}  // namespace

namespace {

void closeQuietly(int fd) {
    if (fd >= 0) {
        close(fd);
    }
}

// A buffer that was never written still has to go back to the framework, and
// the acquire fence is the release fence until somebody waits on it: returning a
// null fence here would let the framework reuse storage the writer may still own.
::aidl::android::hardware::camera::device::StreamBuffer errorBuffer(
        int32_t streamId, const CachedBuffer& handle) {
    ::aidl::android::hardware::camera::device::StreamBuffer buffer;
    buffer.streamId = streamId;
    buffer.bufferId = kBufferIdNoBuffer;
    buffer.status = ::aidl::android::hardware::camera::device::BufferStatus::ERROR;
    if (handle.acquireFenceFd >= 0) {
        const int duplicated = dup(handle.acquireFenceFd);
        if (duplicated >= 0) {
            buffer.releaseFence.fds.emplace_back(::ndk::ScopedFileDescriptor(duplicated));
        }
    }
    return buffer;
}

}  // namespace

CachedBuffer::~CachedBuffer() {
    for (int fd : fds) {
        closeQuietly(fd);
    }
    // A fence that no lock took over is still the session's to close.
    closeQuietly(acquireFenceFd);
}

CachedBuffer::CachedBuffer(const CachedBuffer& other)
    : fds(other.fds.size()), ints(other.ints), acquireFenceFd(-1) {
    for (size_t i = 0; i < other.fds.size(); ++i) {
        fds[i] = other.fds[i] >= 0 ? dup(other.fds[i]) : -1;
    }
    if (other.acquireFenceFd >= 0) {
        acquireFenceFd = dup(other.acquireFenceFd);
    }
}

CachedBuffer& CachedBuffer::operator=(const CachedBuffer& other) {
    if (this != &other) {
        std::vector<int> duplicated(other.fds.size(), -1);
        for (size_t i = 0; i < other.fds.size(); ++i) {
            duplicated[i] = other.fds[i] >= 0 ? dup(other.fds[i]) : -1;
        }
        const int duplicatedFence =
                other.acquireFenceFd >= 0 ? dup(other.acquireFenceFd) : -1;
        for (int fd : fds) {
            closeQuietly(fd);
        }
        closeQuietly(acquireFenceFd);
        fds = std::move(duplicated);
        ints = other.ints;
        acquireFenceFd = duplicatedFence;
    }
    return *this;
}

CachedBuffer::CachedBuffer(CachedBuffer&& other) noexcept
    : fds(std::move(other.fds)), ints(std::move(other.ints)),
      acquireFenceFd(other.acquireFenceFd) {
    other.fds.clear();
    other.acquireFenceFd = -1;
}

CachedBuffer& CachedBuffer::operator=(CachedBuffer&& other) noexcept {
    if (this != &other) {
        for (int fd : fds) {
            closeQuietly(fd);
        }
        closeQuietly(acquireFenceFd);
        fds = std::move(other.fds);
        ints = std::move(other.ints);
        acquireFenceFd = other.acquireFenceFd;
        other.fds.clear();
        other.acquireFenceFd = -1;
    }
    return *this;
}

CameraDeviceSession::CameraDeviceSession(std::string videoDevice, uint32_t sensorWidth,
                                         uint32_t sensorHeight)
    : videoDevice_(std::move(videoDevice)), sensorWidth_(sensorWidth),
      sensorHeight_(sensorHeight) {}

CameraDeviceSession::~CameraDeviceSession() {
    close();
}

::ndk::ScopedAStatus CameraDeviceSession::start(
        const std::shared_ptr<aidl::android::hardware::camera::device::ICameraDeviceCallback>&
                callback) {
    if (callback == nullptr) {
        return ::ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(
                        aidl::android::hardware::camera::common::Status::ILLEGAL_ARGUMENT));
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return internalError();
        }
        if (workerRunning_) {
            // start() is single-use. Replacing an existing joinable thread would
            // terminate the process, and a second worker would race the first.
            return internalError();
        }
        if (!frameSource_.start(videoDevice_)) {
            return ::ndk::ScopedAStatus::fromServiceSpecificError(
                    static_cast<int32_t>(Status::INTERNAL_ERROR));
        }
        // The frame source connects on its own thread, so open() does not wait
        // for the bridge to publish a format. The worker logs the real device
        // size once it connects; characteristics may still name the boot size.
        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "serving %s: characteristics say %ux%u; connecting in background",
                            videoDevice_.c_str(), sensorWidth_, sensorHeight_);
        callback_ = callback;
        try {
            worker_ = std::thread([this] { workerLoop(); });
        } catch (const std::system_error& error) {
            callback_.reset();
            frameSource_.stop();
            __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                                "cannot start the camera session worker: %s", error.what());
            return internalError();
        }
        workerRunning_ = true;
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::close() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return ::ndk::ScopedAStatus::ok();
        }
        closed_ = true;
        flushing_ = true;
        for (auto& queued : pending_) {
            queued.failed = true;
            queued.errorStreamId = -1;
        }
        for (const auto& active : activeRequests_) {
            active->failed = true;
            active->errorStreamId = -1;
        }
    }
    // Wake an active frame wait; the worker fails that request, drains the
    // failed queue in FIFO order, and only then exits. Closing must not leave
    // accepted requests and their buffers unanswered in the framework.
    frameSource_.cancelWait();
    requestReady_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    workerRunning_ = false;
    frameSource_.stop();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bufferCache_.clear();
        lastSettings_.clear();
    }
    callback_.reset();
    return ::ndk::ScopedAStatus::ok();
}

bool CameraDeviceSession::isClosed() {
    std::lock_guard<std::mutex> lock(mutex_);
    return closed_;
}

::ndk::ScopedAStatus CameraDeviceSession::configureStreams(
        const ::aidl::android::hardware::camera::device::StreamConfiguration&
                in_requestedConfiguration,
        std::vector<::aidl::android::hardware::camera::device::HalStream>* _aidl_return) {
    _aidl_return->clear();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return ::ndk::ScopedAStatus::fromServiceSpecificError(
                    static_cast<int32_t>(
                            aidl::android::hardware::camera::common::Status::INTERNAL_ERROR));
        }
    }
    if (!isStreamConfigurationSupported(in_requestedConfiguration)) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                            "rejecting an unsupported stream configuration");
        return ::ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(
                        aidl::android::hardware::camera::common::Status::ILLEGAL_ARGUMENT));
    }

    std::vector<Stream> streams;
    streams.reserve(in_requestedConfiguration.streams.size());
    for (const auto& requested : in_requestedConfiguration.streams) {
        Stream stream;
        stream.id = requested.id;
        stream.width = requested.width;
        stream.height = requested.height;
        stream.bufferSize = requested.bufferSize;
        stream.usage = requested.usage;
        const bool implementationDefined =
                requested.format == PixelFormat::IMPLEMENTATION_DEFINED;
        // IMPLEMENTATION_DEFINED gets its layout and dataspace from the HAL's
        // override. The fill path must use that same UNKNOWN dataspace rather
        // than an arbitrary value the caller put in the request.
        stream.dataSpace = implementationDefined ? Dataspace::UNKNOWN : requested.dataSpace;
        const int32_t format = static_cast<int32_t>(requested.format);
        stream.isBlob = format == kHalPixelFormatBlob;
        stream.format = stream.isBlob
                ? PixelFormat::BLOB
                : (format == kHalPixelFormatImplementationDefined ? PixelFormat::RGBA_8888
                                                                  : requested.format);
        streams.push_back(stream);

        ::aidl::android::hardware::camera::device::HalStream halStream;
        halStream.id = requested.id;
        halStream.overrideFormat = stream.format;
        halStream.producerUsage = static_cast<BufferUsage>(
                static_cast<int64_t>(BufferUsage::CPU_READ_OFTEN) |
                static_cast<int64_t>(BufferUsage::CPU_WRITE_OFTEN));
        halStream.consumerUsage = BufferUsage(0);
        halStream.maxBuffers = 4;
        halStream.overrideDataSpace =
                stream.isBlob ? Dataspace::JFIF
                              : (implementationDefined ? Dataspace::UNKNOWN
                                                        : requested.dataSpace);
        halStream.supportOffline = false;
        _aidl_return->push_back(halStream);
    }

    // Requests queued against the previous configuration describe stream ids and
    // buffers that are about to stop existing. Quiesce through the worker so
    // they are answered in FIFO order before any stream id is reused; an error
    // reported directly here could overtake the older request the worker owns.
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (closed_) {
            return ::ndk::ScopedAStatus::fromServiceSpecificError(
                    static_cast<int32_t>(
                            aidl::android::hardware::camera::common::Status::INTERNAL_ERROR));
        }
        flushing_ = true;
        for (auto& queued : pending_) {
            queued.failed = true;
            queued.errorStreamId = -1;
        }
        for (const auto& active : activeRequests_) {
            active->failed = true;
            active->errorStreamId = -1;
        }
        frameSource_.cancelWait();
        requestReady_.notify_all();
        flushDone_.wait(lock, [this] {
            return pending_.empty() && activeRequests_.empty();
        });
        flushing_ = false;
        streams_ = std::move(streams);
        streamConfigCounter_ = in_requestedConfiguration.streamConfigCounter;
        // Keep cached handles only for streams that survive reconfiguration;
        // the contract retires a stream's cache when that stream is removed.
        for (auto it = bufferCache_.begin(); it != bufferCache_.end();) {
            const bool retained = std::any_of(
                    streams_.begin(), streams_.end(),
                    [&it](const Stream& stream) { return stream.id == it->first.first; });
            if (retained) {
                ++it;
            } else {
                it = bufferCache_.erase(it);
            }
        }
        lastSettings_.clear();
        // A new configuration means new buffers; each stream's real layout is
        // worth logging once again.
        describedStreams_.clear();
        startupFrameWaitDone_ = false;
        configured_ = true;
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::constructDefaultRequestSettings(
        ::aidl::android::hardware::camera::device::RequestTemplate in_type,
        ::aidl::android::hardware::camera::device::CameraMetadata* _aidl_return) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return internalError();
        }
    }
    using RequestTemplate = ::aidl::android::hardware::camera::device::RequestTemplate;
    if (in_type != RequestTemplate::PREVIEW && in_type != RequestTemplate::STILL_CAPTURE &&
        in_type != RequestTemplate::VIDEO_RECORD && in_type != RequestTemplate::VIDEO_SNAPSHOT) {
        // MANUAL requires manual sensor/3A controls and ZSL requires a zero-
        // shutter-lag pipeline; advertising either with automatic preview
        // defaults would be a false promise.
        return ::ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(
                        aidl::android::hardware::camera::common::Status::ILLEGAL_ARGUMENT));
    }
    _aidl_return->metadata = buildDefaultRequestSettings(static_cast<int>(in_type), sensorWidth_,
                                                        sensorHeight_);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::flush() {
    // The worker is the only result producer. Mark both the queue and the
    // request it already owns as failed, wake its frame wait, and wait until
    // every accepted request and buffer has been returned. Requests submitted
    // while flushing_ is set are queued as failed too, so they cannot escape
    // after this call returns.
    std::unique_lock<std::mutex> lock(mutex_);
    if (closed_) {
        return ::ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(
                        aidl::android::hardware::camera::common::Status::INTERNAL_ERROR));
    }
    flushing_ = true;
    for (auto& queued : pending_) {
        queued.failed = true;
        queued.errorStreamId = -1;
    }
    for (const auto& active : activeRequests_) {
        active->failed = true;
        active->errorStreamId = -1;
    }
    frameSource_.cancelWait();
    requestReady_.notify_all();
    flushDone_.wait(lock, [this] {
        return pending_.empty() && activeRequests_.empty();
    });
    flushing_ = false;
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::getCaptureRequestMetadataQueue(
        ::aidl::android::hardware::common::fmq::MQDescriptor<
                int8_t, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>*
                _aidl_return) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return internalError();
        }
    }
    // The session sends settings inline in the parcel, so no queue is offered.
    _aidl_return->grantors = {};
    _aidl_return->quantum = 0;
    _aidl_return->flags = 0;
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::getCaptureResultMetadataQueue(
        ::aidl::android::hardware::common::fmq::MQDescriptor<
                int8_t, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>*
                _aidl_return) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return internalError();
        }
    }
    _aidl_return->grantors = {};
    _aidl_return->quantum = 0;
    _aidl_return->flags = 0;
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::isReconfigurationRequired(
        const ::aidl::android::hardware::camera::device::CameraMetadata& /*in_oldSessionParams*/,
        const ::aidl::android::hardware::camera::device::CameraMetadata& /*in_newSessionParams*/,
        bool* _aidl_return) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return internalError();
        }
    }
    // Session parameters never change what this camera can do.
    *_aidl_return = false;
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::processCaptureRequest(
        const std::vector<::aidl::android::hardware::camera::device::CaptureRequest>& in_requests,
        const std::vector<::aidl::android::hardware::camera::device::BufferCache>&
                in_cachesToRemove,
        int32_t* _aidl_return) {
    int32_t processed = 0;
    bool malformed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!configured_ || closed_ || callback_ == nullptr) {
            *_aidl_return = 0;
            // Before configuration the request is malformed; after close the
            // contract says only close() may still succeed.
            const auto status = closed_ || callback_ == nullptr
                    ? aidl::android::hardware::camera::common::Status::INTERNAL_ERROR
                    : aidl::android::hardware::camera::common::Status::ILLEGAL_ARGUMENT;
            return ::ndk::ScopedAStatus::fromServiceSpecificError(
                    static_cast<int32_t>(status));
        }
        for (const auto& removal : in_cachesToRemove) {
            bufferCache_.erase({removal.streamId, removal.bufferId});
        }
        if (in_requests.empty()) {
            *_aidl_return = 0;
            return ::ndk::ScopedAStatus::ok();
        }
        for (const auto& request : in_requests) {
            PendingRequest pending;
            pending.frameNumber = request.frameNumber;
            if (request.fmqSettingsSize != 0) {
                // This session never offers a settings FMQ, so the inline
                // metadata field is the only valid source of request settings.
                malformed = true;
                break;
            }
            if (request.settings.metadata.empty()) {
                // CaptureRequest.aidl: an empty blob repeats the most recently
                // submitted settings, and cannot be the first request after a
                // configureStreams() call.
                if (lastSettings_.empty()) {
                    malformed = true;
                    break;
                }
                pending.settings = lastSettings_;
            } else {
                pending.settings = request.settings.metadata;
                lastSettings_ = pending.settings;
            }
            pending.buffers.reserve(request.outputBuffers.size());
            for (const auto& buffer : request.outputBuffers) {
                CachedBuffer cached;
                if (buffer.bufferId != 0) {
                    const auto key = std::make_pair(buffer.streamId, buffer.bufferId);
                    const auto found = bufferCache_.find(key);
                    if (found != bufferCache_.end()) {
                        // The framework sends only the id after the first use.
                        // Copy the cached handle, but the acquire fence belongs
                        // to this request and must be waited on again.
                        cached = found->second;
                        cached.acquireFenceFd = fenceFrom(buffer);
                    } else if (!buffer.buffer.fds.empty()) {
                        cached = cacheFrom(buffer);
                        const int fence = cached.acquireFenceFd;
                        cached.acquireFenceFd = -1;
                        bufferCache_.emplace(key, cached);
                        cached.acquireFenceFd = fence;
                    } else {
                        // A cache miss with no handle is malformed. Keep the
                        // fence so the error result can hand it back unchanged.
                        cached.acquireFenceFd = fenceFrom(buffer);
                    }
                } else {
                    cached = cacheFrom(buffer);
                }
                pending.buffers.emplace_back(buffer.streamId, std::move(cached));
            }
            // A request may legitimately have no output targets - camera
            // applications use them to run 3A before a capture. Such a request
            // still gets a shutter and a metadata result; inventing a buffer for
            // every configured stream would report errors for buffers the
            // framework never submitted.
            if (flushing_) {
                // A request racing with flush() is still pending work. Queue it
                // as failed so the worker returns it in FIFO order before flush
                // is allowed to return.
                pending.failed = true;
                pending.errorStreamId = -1;
            }
            pending_.push_back(std::move(pending));
            ++processed;
            if (pending_.size() > kMaxPendingRequests) {
                // The loopback device cannot keep up. Mark the backlog failed
                // but leave it in FIFO order: the worker drains these without
                // waiting for a frame, and no error path can overtake an older
                // active request by calling the callback from this thread.
                for (auto& queued : pending_) {
                    queued.failed = true;
                    queued.errorStreamId = -1;
                }
            }
        }
    }
    requestReady_.notify_all();
    *_aidl_return = processed;
    if (malformed) {
        return ::ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(
                        aidl::android::hardware::camera::common::Status::ILLEGAL_ARGUMENT));
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::signalStreamFlush(
        const std::vector<int32_t>& in_streamIds, int32_t in_streamConfigCounter) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
        return ::ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(
                        aidl::android::hardware::camera::common::Status::INTERNAL_ERROR));
    }
    // The signal can arrive after the configureStreams() it belongs to. A stale
    // generation must not touch requests from the new configuration.
    if (in_streamConfigCounter < streamConfigCounter_) {
        return ::ndk::ScopedAStatus::ok();
    }
    if (in_streamIds.empty()) {
        return ::ndk::ScopedAStatus::ok();
    }
    // CameraService waits for these buffers before it sends configureStreams().
    // Record only the designated streams and wake the worker. A multi-stream
    // request must keep its other outputs alive; reporting here would also
    // overtake an older active result and violate the callback's FIFO contract.
    bool signalled = false;
    for (auto& queued : pending_) {
        signalled = markStreamFlushed(queued, in_streamIds) || signalled;
    }
    for (const auto& active : activeRequests_) {
        signalled = markStreamFlushed(*active, in_streamIds) || signalled;
    }
    if (signalled) {
        frameSource_.cancelWait();
        requestReady_.notify_all();
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::switchToOffline(
        const std::vector<int32_t>& /*in_streamsToKeep*/,
        ::aidl::android::hardware::camera::device::CameraOfflineSessionInfo*
        /*out_offlineSessionInfo*/,
        std::shared_ptr<::aidl::android::hardware::camera::device::ICameraOfflineSession>*
                _aidl_return) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return internalError();
        }
    }
    // Offline processing needs the HAL to keep running after the device closes.
    _aidl_return->reset();
    return ::ndk::ScopedAStatus::fromServiceSpecificError(
            static_cast<int32_t>(
                    aidl::android::hardware::camera::common::Status::OPERATION_NOT_SUPPORTED));
}

::ndk::ScopedAStatus CameraDeviceSession::repeatingRequestEnd(
        int32_t /*in_frameNumber*/, const std::vector<int32_t>& /*in_streamIds*/) {
    return ::ndk::ScopedAStatus::ok();
}

const CameraDeviceSession::Stream* CameraDeviceSession::findStream(int32_t id) const {
    for (const auto& stream : streams_) {
        if (stream.id == id) {
            return &stream;
        }
    }
    return nullptr;
}

int CameraDeviceSession::duplicateFence(const CachedBuffer& handle) const {
    if (handle.acquireFenceFd < 0) {
        return -1;
    }
    return ::dup(handle.acquireFenceFd);
}

bool CameraDeviceSession::lockBuffer(AHardwareBuffer* buffer, int fence, void** mapped) const {
    *mapped = nullptr;
    const int locked = AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, fence,
                                            nullptr, mapped);
    if (locked == 0) {
        if (*mapped != nullptr) {
            return true;
        }
        // The lock succeeded and consumed the fence even though it returned no
        // mapping. Do not close the fence a second time.
        __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                            "a graphics buffer lock returned no mapping");
        AHardwareBuffer_unlock(buffer, nullptr);
        return false;
    }
    // A lock that refuses the buffer never takes the fence over, so the
    // duplicate has to be closed here or it leaks one descriptor per frame.
    if (fence >= 0) {
        ::close(fence);
    }
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "cannot lock a graphics buffer: %d", locked);
    *mapped = nullptr;
    return false;
}

bool CameraDeviceSession::fillStreamBuffer(const Stream& stream, const CachedBuffer& handle,
                                           const MetadataView& settings,
                                           const FrameSource::Frame& frame,
                                           size_t* bytesWritten) {
    *bytesWritten = 0;
    native_handle_t* native = makeNativeHandle(handle);
    if (native == nullptr) {
        return false;
    }
    AHardwareBuffer* hardwareBuffer = nullptr;
    // The descriptor the platform library builds its GraphicBuffer from. For
    // DLB / generic handles the metadata the framework attached wins over this
    // description, which is why the real format is read back with
    // AHardwareBuffer_describe() below rather than trusted from here.
    AHardwareBuffer_Desc description = {};
    // Camera3 allocates BLOB outputs as one row of bufferSize bytes. The
    // platform rejects a BLOB descriptor with image height != 1, so using the
    // JPEG stream's width/height here makes every still capture fail adoption.
    description.width = stream.isBlob
            ? static_cast<uint32_t>(stream.bufferSize)
            : static_cast<uint32_t>(stream.width);
    description.height = stream.isBlob ? 1 : static_cast<uint32_t>(stream.height);
    description.layers = 1;
    description.format = streamAHardwareBufferFormat(stream.isBlob,
                                                     static_cast<int32_t>(stream.format));
    description.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                        AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
    description.stride = stream.isBlob
            ? static_cast<uint32_t>(stream.bufferSize)
            : static_cast<uint32_t>(stream.width);
    const int created = AHardwareBuffer_createFromHandle(
            &description, native, kHandleSemanticsDefault, &hardwareBuffer);
    if (created != 0) {
        // Nothing took the handle over, so its duplicated descriptors are still
        // ours. Freeing only the structure would leak one fd per failed buffer.
        for (int i = 0; i < native->numFds; ++i) {
            if (native->data[i] >= 0) {
                ::close(native->data[i]);
            }
        }
        free(native);
    }
    if (created != 0 || hardwareBuffer == nullptr) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                            "cannot adopt a graphics buffer for stream %d: %d", stream.id,
                            created);
        return false;
    }

    bool ok = false;
    AHardwareBuffer_Desc actual = {};
    AHardwareBuffer_describe(hardwareBuffer, &actual);
    const uint32_t width = static_cast<uint32_t>(stream.width);
    const uint32_t height = static_cast<uint32_t>(stream.height);

    // One line per stream, once: what was asked for against what the framework
    // actually allocated. A preview that stays black is nearly always one of
    // these two disagreeing - a YUV surface filled as RGBA, a stride that is not
    // the width, a size the app did not ask for - and neither side logs the
    // other, so this is the only place the comparison exists.
    if (std::find(describedStreams_.begin(), describedStreams_.end(), stream.id) ==
        describedStreams_.end()) {
        describedStreams_.push_back(stream.id);
        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "stream %d: asked for %ux%u format 0x%x; the buffer is %ux%u "
                            "format 0x%x stride %u, %u layer(s)",
                            stream.id, width, height, static_cast<uint32_t>(stream.format),
                            actual.width, actual.height, actual.format, actual.stride,
                            actual.layers);
    }

    // A handle can describe a smaller allocation than the stream asked for.
    // Writing the configured dimensions into it would corrupt gralloc memory,
    // so fail the buffer instead of trusting the two descriptions to agree.
    if (!stream.isBlob &&
        ((actual.width != 0 && actual.width < width) ||
         (actual.height != 0 && actual.height < height))) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                            "stream %d asked for %ux%u but the buffer is only %ux%u",
                            stream.id, width, height, actual.width, actual.height);
        AHardwareBuffer_release(hardwareBuffer);
        return false;
    }

    // An IMPLEMENTATION_DEFINED stream says nothing about its layout: the
    // framework picks the gralloc format, and for a CPU-filled camera stream
    // that is usually a YUV one. Writing RGBA into a YUV buffer is what turns a
    // working preview into colour noise, so the layout comes from the buffer
    // itself and anything unexpected fails loudly instead of being written.
    //
    // A handle that carries no format metadata describes as 0; the stream's own
    // declaration is the only thing left to go on then, and it is the right
    // answer for every stream whose format is not IMPLEMENTATION_DEFINED.
    const uint32_t format = actual.format != 0
            ? actual.format
            : streamAHardwareBufferFormat(stream.isBlob, static_cast<int32_t>(stream.format));
    if (actual.format == 0) {
        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "the buffer of stream %d has no format metadata; filling it as 0x%x",
                            stream.id, format);
    }

    if (stream.isBlob && format != AHARDWAREBUFFER_FORMAT_BLOB) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                            "BLOB stream %d was given a 0x%x pixel buffer", stream.id, format);
        AHardwareBuffer_release(hardwareBuffer);
        return false;
    }

    if (stream.isBlob || format == AHARDWAREBUFFER_FORMAT_BLOB) {
        // JPEG_QUALITY is a request control, not a constant. The template
        // supplies 90 when the application leaves it unset.
        int quality = settings.byteValue(ANDROID_JPEG_QUALITY, 90);
        quality = std::min(100, std::max(1, quality));
        // The BLOB stream's configured size is the size of the encoded picture.
        // Scaling through a packed YU12 intermediate keeps the JPEG encoder's
        // 4:2:0 contract and avoids returning a native-sensor image for a smaller
        // or larger requested stream.
        std::vector<uint8_t> scaled;
        const uint8_t* jpegPixels = frame.planes.data();
        uint32_t jpegWidth = frame.width;
        uint32_t jpegHeight = frame.height;
        uint32_t jpegStride = frame.stride;
        bool jpegReady = frame.width == width && frame.height == height;
        if ((width & 1) != 0 || (height & 1) != 0) {
            __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                                "JPEG stream %d has odd dimensions %ux%u", stream.id, width,
                                height);
        } else if (frame.width != width || frame.height != height) {
            scaled.resize(static_cast<size_t>(width) * height * 3 / 2);
            Yuv420Planes destination;
            destination.y = scaled.data();
            destination.yRowStride = width;
            destination.u = scaled.data() + static_cast<size_t>(width) * height;
            destination.uRowStride = width / 2;
            destination.uPixelStride = 1;
            destination.v = destination.u + static_cast<size_t>(width / 2) * (height / 2);
            destination.vRowStride = width / 2;
            destination.vPixelStride = 1;
            if (convertYu12ToYuv420(frame.planes.data(), frame.width, frame.height, frame.stride,
                                    width, height, destination)) {
                jpegPixels = scaled.data();
                jpegWidth = width;
                jpegHeight = height;
                jpegStride = width;
                jpegReady = true;
            } else {
                scaled.clear();
            }
        }
        // The application says how the sensor was held, and a HAL that ignores it
        // writes photographs on their side: a phone in portrait produces frames
        // whose memory is landscape, and every gallery then shows the picture
        // turned ninety degrees.
        std::vector<uint8_t> jpeg;
        if (jpegReady) {
            jpeg = encodeJpegYu12(jpegPixels, jpegWidth, jpegHeight, jpegStride, quality,
                                  jpegOrientationFor(settings));
        }
        // The framework sizes BLOB buffers from ANDROID_JPEG_MAX_SIZE. The JPEG
        // starts at the beginning, but the last sizeof(CameraBlob) bytes are the
        // transport header that tells the framework where the image ends.
        const size_t capacity = stream.bufferSize > 0
                ? static_cast<size_t>(stream.bufferSize)
                : static_cast<size_t>(actual.height) * actual.stride;
        const size_t headerSize = sizeof(::aidl::android::hardware::camera::device::CameraBlob);
        void* mapped = nullptr;
        if (!jpeg.empty() && jpeg.size() + headerSize <= capacity &&
            lockBuffer(hardwareBuffer, duplicateFence(handle), &mapped)) {
            memcpy(mapped, jpeg.data(), jpeg.size());
            ::aidl::android::hardware::camera::device::CameraBlob blob;
            blob.blobId = ::aidl::android::hardware::camera::device::CameraBlobId::JPEG;
            blob.blobSizeBytes = static_cast<int32_t>(jpeg.size());
            memcpy(static_cast<uint8_t*>(mapped) + capacity - headerSize, &blob, headerSize);
            *bytesWritten = jpeg.size();
            ok = true;
        } else if (jpeg.size() + headerSize > capacity) {
            __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                                "the encoded frame (%zu bytes) plus its header does not fit "
                                "the %zu byte buffer",
                                jpeg.size(), capacity);
        }
        if (mapped != nullptr) {
            AHardwareBuffer_unlock(hardwareBuffer, nullptr);
        }
    } else if (isYuv420Format(format)) {
        AHardwareBuffer_Planes planes = {};
        // Multi-planar buffers - which is every YUV one - need the plane
        // variant of the lock; AHardwareBuffer_lock refuses them.
        const int fence = duplicateFence(handle);
        const int locked = AHardwareBuffer_lockPlanes(
                hardwareBuffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, fence, nullptr, &planes);
        if (locked != 0) {
            // A failed lock never takes the fence over, so the duplicate is ours.
            if (fence >= 0) {
                ::close(fence);
            }
            __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                                "cannot lock the graphics buffer of stream %d: %d", stream.id,
                                locked);
        } else if (planes.planeCount < 3) {
            // A successful lock consumed the fence even though the layout is
            // unusable. Release the lock; closing the fence here would risk
            // closing an unrelated descriptor that reused its number.
            __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                                "stream %d returned only %u YUV planes", stream.id,
                                planes.planeCount);
            AHardwareBuffer_unlock(hardwareBuffer, nullptr);
        } else {
            const uint32_t chromaWidth = (width + 1) / 2;
            const uint32_t chromaHeight = (height + 1) / 2;
            if (planes.planes[0].data == nullptr || planes.planes[1].data == nullptr ||
                planes.planes[2].data == nullptr || planes.planes[0].pixelStride != 1 ||
                planes.planes[0].rowStride < width ||
                planes.planes[1].rowStride < chromaWidth ||
                planes.planes[2].rowStride < chromaWidth ||
                planes.planes[1].pixelStride == 0 || planes.planes[2].pixelStride == 0) {
                __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                                    "stream %d has invalid YUV plane strides for %ux%u",
                                    stream.id, width, height);
            } else {
                Yuv420Planes destination;
                destination.y = static_cast<uint8_t*>(planes.planes[0].data);
                destination.yRowStride = planes.planes[0].rowStride;
                destination.u = static_cast<uint8_t*>(planes.planes[1].data);
                destination.uRowStride = planes.planes[1].rowStride;
                destination.uPixelStride = planes.planes[1].pixelStride;
                destination.v = static_cast<uint8_t*>(planes.planes[2].data);
                destination.vRowStride = planes.planes[2].rowStride;
                destination.vPixelStride = planes.planes[2].pixelStride;
                // The webcam is limited-range BT.601. Honour an explicit BT.709 or
                // limited-range dataspace by converting through RGB instead of
                // copying the old YUV bytes under a new label.
                std::vector<uint8_t> rgba(rgbaSize(width, height));
                if (convertYu12ToRgba(frame.planes.data(), frame.width, frame.height,
                                      frame.stride, width, height, rgba.data()) &&
                    convertRgbaToYuv420(rgba.data(), width, height,
                                        dataspaceIsBt709(stream.dataSpace, width, height),
                                        dataspaceIsLimited(stream.dataSpace), destination)) {
                    *bytesWritten = static_cast<size_t>(planes.planes[0].rowStride) * height +
                                    static_cast<size_t>(planes.planes[1].rowStride) * chromaHeight +
                                    static_cast<size_t>(planes.planes[2].rowStride) * chromaHeight;
                    ok = true;
                }
            }
            AHardwareBuffer_unlock(hardwareBuffer, nullptr);
        }
    } else if (isRgbaFormat(format)) {
        void* mapped = nullptr;
        if (actual.stride < width) {
            __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                                "stream %d has RGBA stride %u for width %u", stream.id,
                                actual.stride, width);
        } else if (lockBuffer(hardwareBuffer, duplicateFence(handle), &mapped)) {
            std::vector<uint8_t> rgba(rgbaSize(width, height));
            if (convertYu12ToRgba(frame.planes.data(), frame.width, frame.height, frame.stride,
                                  width, height, rgba.data())) {
                // Gralloc rows are padded; copy row by row. actual.stride is in
                // pixels, and a mapped RGBA row is four bytes per pixel wide.
                const uint32_t rowBytes = width * 4;
                const size_t strideBytes = static_cast<size_t>(actual.stride) * 4;
                auto* seed = static_cast<uint8_t*>(mapped);
                for (uint32_t row = 0; row < height; ++row) {
                    memcpy(seed + static_cast<size_t>(row) * strideBytes,
                           rgba.data() + static_cast<size_t>(row) * rowBytes, rowBytes);
                }
                *bytesWritten = strideBytes * height;
                ok = true;
            }
            AHardwareBuffer_unlock(hardwareBuffer, nullptr);
        }
    } else {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                            "stream %d was given a 0x%x buffer, which this provider cannot fill",
                            stream.id, format);
    }

    if (!ok) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag,
                            "stream %d (format 0x%x, %dx%d) was left empty", stream.id, format,
                            width, height);
    }
    // createFromHandle returned a buffer with a reference of its own.
    AHardwareBuffer_release(hardwareBuffer);
    return ok;
}

bool CameraDeviceSession::markStreamFlushed(PendingRequest& request,
                                            const std::vector<int32_t>& streamIds) {
    if (request.delivering) {
        return false;
    }
    bool matched = false;
    for (int32_t streamId : streamIds) {
        const bool attached = std::any_of(
                request.buffers.begin(), request.buffers.end(),
                [streamId](const auto& buffer) { return buffer.first == streamId; });
        if (!attached) {
            continue;
        }
        matched = true;
        if (std::find(request.flushFailedStreams.begin(), request.flushFailedStreams.end(),
                      streamId) == request.flushFailedStreams.end()) {
            request.flushFailedStreams.push_back(streamId);
        }
    }
    if (!matched) {
        return false;
    }
    const bool allTargeted = std::all_of(
            request.buffers.begin(), request.buffers.end(), [&request](const auto& buffer) {
                return std::find(request.flushFailedStreams.begin(),
                                 request.flushFailedStreams.end(), buffer.first) !=
                       request.flushFailedStreams.end();
            });
    if (allTargeted) {
        request.failed = true;
        request.errorStreamId = -1;
    }
    return true;
}

void CameraDeviceSession::reportBufferError(const PendingRequest& request, int32_t streamId) {
    if (callback_ == nullptr) {
        return;
    }
    NotifyMsg error;
    ::aidl::android::hardware::camera::device::ErrorMsg message;
    message.frameNumber = request.frameNumber;
    message.errorStreamId = streamId;
    message.errorCode = aidl::android::hardware::camera::device::ErrorCode::ERROR_BUFFER;
    error.set<NotifyMsg::Tag::error>(message);
    callback_->notify({error});
}

void CameraDeviceSession::reportRequestError(const PendingRequest& request, int32_t streamId) {
    if (callback_ == nullptr) {
        return;
    }
    NotifyMsg error;
    ::aidl::android::hardware::camera::device::ErrorMsg message;
    message.frameNumber = request.frameNumber;
    message.errorStreamId = streamId;
    message.errorCode = aidl::android::hardware::camera::device::ErrorCode::ERROR_REQUEST;
    error.set<NotifyMsg::Tag::error>(message);
    callback_->notify({error});

    // A targetless request has no buffers to return. ERROR_REQUEST is sufficient
    // to complete it; an empty CaptureResult would carry neither buffers nor
    // metadata and is not a valid substitute for the notification.
    if (request.buffers.empty()) {
        return;
    }

    // The error closes the frame, but not the buffer queue. Every output buffer
    // has to be returned as ERROR in the same frame number or the framework never
    // gives it back to the application's surface queue, and the next request has
    // no buffer left to submit. Metadata stays empty: after ERROR_REQUEST the
    // contract allows only error buffers, no partial result.
    ::aidl::android::hardware::camera::device::CaptureResult result;
    result.frameNumber = request.frameNumber;
    result.partialResult = 0;
    result.inputBuffer.streamId = -1;
    for (const auto& attached : request.buffers) {
        result.outputBuffers.push_back(errorBuffer(attached.first, attached.second));
    }
    std::vector<::aidl::android::hardware::camera::device::CaptureResult> results;
    results.push_back(std::move(result));
    const auto returned = callback_->processCaptureResult(results);
    if (!returned.isOk()) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                            "returning an errored request failed: %s",
                            returned.getDescription().c_str());
    }
}

bool CameraDeviceSession::reportStreamFlush(PendingRequest& request, bool forDelivery) {
    std::vector<std::pair<int32_t, CachedBuffer>> flushed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (request.failed) {
            return false;
        }
        if (forDelivery) {
            request.delivering = true;
        }
        if (request.flushFailedStreams.empty()) {
            return false;
        }
        std::vector<std::pair<int32_t, CachedBuffer>> remaining;
        for (auto& attached : request.buffers) {
            if (std::find(request.flushFailedStreams.begin(), request.flushFailedStreams.end(),
                          attached.first) != request.flushFailedStreams.end()) {
                flushed.push_back(std::move(attached));
            } else {
                remaining.push_back(std::move(attached));
            }
        }
        request.buffers = std::move(remaining);
        request.flushFailedStreams.clear();
    }
    if (flushed.empty() || callback_ == nullptr) {
        return !flushed.empty();
    }

    // ICameraDeviceCallback.aidl allows an unfillable output to be returned as
    // STATUS_ERROR without an ERROR_BUFFER notify. That matters here: if the
    // rest of the request later fails, ERROR_REQUEST must not be preceded by
    // individual ERROR_BUFFER notifications for the same frame.
    ::aidl::android::hardware::camera::device::CaptureResult result;
    result.frameNumber = request.frameNumber;
    result.partialResult = 0;
    result.inputBuffer.streamId = -1;
    for (const auto& attached : flushed) {
        result.outputBuffers.push_back(errorBuffer(attached.first, attached.second));
    }
    std::vector<::aidl::android::hardware::camera::device::CaptureResult> results;
    results.push_back(std::move(result));
    const auto returned = callback_->processCaptureResult(results);
    if (!returned.isOk()) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                            "returning stream-flushed buffers failed: %s",
                            returned.getDescription().c_str());
    }
    return true;
}

void CameraDeviceSession::finishActive(const std::shared_ptr<PendingRequest>& request) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = std::find(activeRequests_.begin(), activeRequests_.end(), request);
    if (found != activeRequests_.end()) {
        activeRequests_.erase(found);
    }
    if (activeRequests_.empty() && pending_.empty()) {
        flushDone_.notify_all();
    }
}

void CameraDeviceSession::workerLoop() {
    while (true) {
        std::shared_ptr<PendingRequest> request;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            requestReady_.wait(lock, [this] {
                return closed_ || !pending_.empty() || !activeRequests_.empty();
            });
            if (activeRequests_.empty() && pending_.empty()) {
                if (closed_) {
                    return;
                }
                flushDone_.notify_all();
                continue;
            }
            if (pending_.empty()) {
                continue;
            }
            request = std::make_shared<PendingRequest>(std::move(pending_.front()));
            pending_.pop_front();
            activeRequests_.push_back(request);
        }
        if (callback_ == nullptr) {
            finishActive(request);
            continue;
        }

        FrameSource::Frame frame;
        const int frameTimeoutMs = startupFrameWaitDone_ ? kSteadyStateFrameTimeoutMs
                                                        : kInitialFrameTimeoutMs;
        startupFrameWaitDone_ = true;
        bool completedWithoutFrame = false;
        while (true) {
            // Capture the cancellation generation before inspecting request state.
            // If flush() lands between that check and waitForFrame(), the generation
            // mismatch makes the wait return immediately instead of losing the wakeup
            // and sleeping for a full second.
            const uint64_t cancellationGeneration = frameSource_.cancellationGeneration();
            bool failed = false;
            int32_t errorStreamId = -1;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                failed = request->failed;
                errorStreamId = request->errorStreamId;
            }
            if (failed) {
                reportRequestError(*request, errorStreamId);
                completedWithoutFrame = true;
                break;
            }

            // A request may have been marked while it was still pending. Return
            // those designated buffers before waiting for a frame for the rest.
            const bool flushedBeforeWait = reportStreamFlush(*request);
            if (flushedBeforeWait && request->buffers.empty()) {
                completedWithoutFrame = true;
                break;
            }

            if (!frameSource_.waitForFrame(frame, frameTimeoutMs, cancellationGeneration)) {
                // A stream flush or close may have cancelled this wait deliberately.
                // Return only what it marked; treating every cancellation as
                // starvation would also fail unrelated streams in the backlog.
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    failed = request->failed;
                    errorStreamId = request->errorStreamId;
                }
                if (failed) {
                    reportRequestError(*request, errorStreamId);
                    completedWithoutFrame = true;
                    break;
                }
                const bool flushed = reportStreamFlush(*request);
                if (flushed && request->buffers.empty()) {
                    completedWithoutFrame = true;
                    break;
                }
                if (frameSource_.cancellationGeneration() != cancellationGeneration) {
                    // signalStreamFlush() cancelled the wait. An unrelated active
                    // request must keep waiting normally rather than be failed.
                    continue;
                }
                // Nothing arrived from the host. Fail this request and mark the
                // backlog so the worker drains it without one timeout per frame.
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    request->failed = true;
                    request->errorStreamId = -1;
                    for (auto& queued : pending_) {
                        queued.failed = true;
                        queued.errorStreamId = -1;
                    }
                }
                __android_log_print(ANDROID_LOG_WARN, kLogTag,
                                    "no frame arrived from %s; failing request %d and its backlog",
                                    videoDevice_.c_str(), request->frameNumber);
                reportRequestError(*request, -1);
                completedWithoutFrame = true;
                break;
            }

            {
                std::lock_guard<std::mutex> lock(mutex_);
                failed = request->failed;
                errorStreamId = request->errorStreamId;
            }
            if (failed) {
                reportRequestError(*request, errorStreamId);
                completedWithoutFrame = true;
                break;
            }
            const bool flushed = reportStreamFlush(*request, true);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                failed = request->failed;
                errorStreamId = request->errorStreamId;
            }
            if (failed) {
                reportRequestError(*request, errorStreamId);
                completedWithoutFrame = true;
                break;
            }
            if (flushed && request->buffers.empty()) {
                completedWithoutFrame = true;
                break;
            }
            break;
        }
        if (completedWithoutFrame) {
            finishActive(request);
            continue;
        }

        // One frame answers every request waiting for it. The queue is moved
        // under the lock so a request submitted during delivery is served by the
        // next frame rather than lost. Every result is emitted by this thread,
        // in the same order the requests were accepted.
        std::vector<std::shared_ptr<PendingRequest>> batch;
        batch.push_back(request);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            while (!pending_.empty()) {
                auto next = std::make_shared<PendingRequest>(std::move(pending_.front()));
                pending_.pop_front();
                activeRequests_.push_back(next);
                batch.push_back(std::move(next));
            }
        }
        for (const auto& queued : batch) {
            bool failed = false;
            int32_t errorStreamId = -1;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                failed = queued->failed;
                errorStreamId = queued->errorStreamId;
            }
            if (failed) {
                reportRequestError(*queued, errorStreamId);
            } else {
                const bool flushed = reportStreamFlush(*queued, true);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    failed = queued->failed;
                    errorStreamId = queued->errorStreamId;
                }
                if (failed) {
                    reportRequestError(*queued, errorStreamId);
                } else if (!(flushed && queued->buffers.empty())) {
                    deliverFrame(frame, *queued);
                }
            }
        }
        for (const auto& queued : batch) {
            finishActive(queued);
        }
    }
}

void CameraDeviceSession::deliverFrame(const FrameSource::Frame& frame, PendingRequest& request) {
    // A preview runs at thirty frames a second, so logging every request fills
    // logcat within the minute and buries whatever the app and the framework are
    // saying. The first few frames are logged one by one - that is where an
    // opening failure shows up - and after that one line every two seconds keeps
    // a long run visibly alive without the flood.
    ++deliveredFrames_;
    if (deliveredFrames_ <= 5 || deliveredFrames_ % 60 == 0) {
        __android_log_print(ANDROID_LOG_DEBUG, kLogTag, "request %d got a %dx%d frame (%lld delivered)",
                            request.frameNumber, frame.width, frame.height,
                            static_cast<long long>(deliveredFrames_));
    }

    // The shutter comes first: the framework times the request from here. One
    // frame can answer several requests, so the timestamp is advanced by a tick
    // for each of them: Camera3 refuses a buffer whose timestamp does not
    // increase over the previous one on the same stream ("timestamp ... is not
    // increasing"), and a refused buffer is never latched onto the preview.
    int64_t timestamp = frame.timestampNs;
    if (timestamp <= lastDeliveredTimestampNs_) {
        timestamp = lastDeliveredTimestampNs_ + kFrameTickNs;
    }
    lastDeliveredTimestampNs_ = timestamp;
    ShutterMsg shutter;
    shutter.frameNumber = request.frameNumber;
    shutter.timestamp = timestamp;
    shutter.readoutTimestamp = timestamp;
    NotifyMsg message;
    message.set<NotifyMsg::Tag::shutter>(shutter);
    std::vector<NotifyMsg> notifications;
    notifications.push_back(std::move(message));
    const auto notified = callback_->notify(notifications);
    if (!notified.isOk()) {
        // The shutter is the only thing the framework has to time the
        // request, so a failure to deliver it means the request can never
        // complete: log it and answer the request so the framework's
        // in-flight list does not keep the frame number forever.
        __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                            "notifying the shutter for request %d failed: %s",
                            request.frameNumber, notified.getDescription().c_str());
        reportRequestError(request, -1);
        return;
    }

    ::aidl::android::hardware::camera::device::CaptureResult result;
    result.frameNumber = request.frameNumber;
    result.partialResult = 1;
    // The request settings are read once and used twice: the JPEG branch turns
    // the picture by the orientation the application asked for, and the result
    // echoes the same value back.
    const MetadataView requestSettings(request.settings);
    const int32_t orientation = jpegOrientationFor(requestSettings);
    int32_t jpegStreamId = -1;
    int32_t jpegWidth = 0;
    int32_t jpegHeight = 0;
    for (auto& attached : request.buffers) {
        const int32_t streamId = attached.first;
        const CachedBuffer& handle = attached.second;
        const Stream* stream = findStream(streamId);
        if (stream == nullptr) {
            reportBufferError(request, streamId);
            result.outputBuffers.push_back(errorBuffer(streamId, handle));
            continue;
        }
        // The framework identifies the buffer it gets back by the frame number
        // and the stream, not by anything the HAL sends along: the buffer is
        // returned with no handle and no buffer id of its own.
        StreamBuffer buffer;
        buffer.streamId = streamId;
        buffer.bufferId = kBufferIdNoBuffer;
        size_t bytes = 0;
        const bool filled = fillStreamBuffer(*stream, handle, requestSettings, frame, &bytes);
        if (!filled) {
            reportBufferError(request, streamId);
            buffer = errorBuffer(streamId, handle);
        } else {
            buffer.status = BufferStatus::OK;
        }
        if (filled && stream->isBlob) {
            jpegStreamId = streamId;
            jpegWidth = stream->width;
            jpegHeight = stream->height;
        }
        result.outputBuffers.push_back(std::move(buffer));
    }

    // No reprocessing: the input buffer is unused.
    result.inputBuffer.streamId = -1;

    MetadataBuilder metadata;
    // The framework expects the result to echo the settings it sent.
    static const int32_t echoKeys[] = {
            ANDROID_CONTROL_AE_MODE,
            ANDROID_CONTROL_AF_MODE,
            ANDROID_CONTROL_AWB_MODE,
            ANDROID_CONTROL_CAPTURE_INTENT,
            ANDROID_CONTROL_EFFECT_MODE,
            ANDROID_CONTROL_MODE,
            ANDROID_CONTROL_SCENE_MODE,
            ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
            ANDROID_SCALER_CROP_REGION,
            ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
            ANDROID_EDGE_MODE,
            ANDROID_NOISE_REDUCTION_MODE,
            ANDROID_STATISTICS_FACE_DETECT_MODE,
            ANDROID_JPEG_QUALITY,
            ANDROID_JPEG_THUMBNAIL_QUALITY,
            ANDROID_JPEG_THUMBNAIL_SIZE,
    };
    for (int32_t key : echoKeys) {
        requestSettings.copyTo(metadata, static_cast<uint32_t>(key));
    }
    metadata.addInt64(ANDROID_SENSOR_TIMESTAMP, &timestamp, 1);
    const uint8_t controlMode =
            requestSettings.byteValue(ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO);
    const bool controlsOff = controlMode == ANDROID_CONTROL_MODE_OFF;
    const uint8_t aeState =
            controlsOff ? ANDROID_CONTROL_AE_STATE_INACTIVE : ANDROID_CONTROL_AE_STATE_CONVERGED;
    metadata.addByte(ANDROID_CONTROL_AE_STATE, &aeState, 1);
    const uint8_t afState = ANDROID_CONTROL_AF_STATE_INACTIVE;
    metadata.addByte(ANDROID_CONTROL_AF_STATE, &afState, 1);
    const uint8_t awbState = controlsOff ? ANDROID_CONTROL_AWB_STATE_INACTIVE
                                         : ANDROID_CONTROL_AWB_STATE_CONVERGED;
    metadata.addByte(ANDROID_CONTROL_AWB_STATE, &awbState, 1);
    const uint8_t pipelineDepth = 4;
    metadata.addByte(ANDROID_REQUEST_PIPELINE_DEPTH, &pipelineDepth, 1);
    metadata.addInt32(ANDROID_JPEG_ORIENTATION, &orientation, 1);
    if (jpegStreamId >= 0) {
        // ANDROID_JPEG_SIZE is the encoded image's [width, height], not its
        // byte count. The encoder rotates quarter-turn JPEGs, so report the
        // dimensions in the same orientation as the encoded picture.
        int32_t jpegSize[2] = {jpegWidth, jpegHeight};
        if (orientation == 90 || orientation == 270) {
            std::swap(jpegSize[0], jpegSize[1]);
        }
        metadata.addInt32(ANDROID_JPEG_SIZE, jpegSize, 2);
    }
    result.result.metadata = metadata.build();

    const size_t bufferCount = result.outputBuffers.size();
    std::vector<aidl::android::hardware::camera::device::CaptureResult> results;
    results.push_back(std::move(result));
    const auto returned = callback_->processCaptureResult(results);
    if (!returned.isOk()) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "returning a frame failed: %s",
                            returned.getDescription().c_str());
    } else if (deliveredFrames_ <= 5 || deliveredFrames_ % 60 == 0) {
        // Thinned out the same way as the frame line above: one line per request
        // at thirty frames a second buries everything else in logcat.
        __android_log_print(ANDROID_LOG_DEBUG, kLogTag, "request %d returned %zu buffers",
                            request.frameNumber, bufferCount);
    }
}

}  // namespace camera
}  // namespace androidbox
