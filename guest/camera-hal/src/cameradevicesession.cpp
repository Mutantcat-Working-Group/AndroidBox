// The camera device session: configure streams, then fill them with frames.
#include "cameradevicesession.h"

#include <android/hardware_buffer.h>
#include <android/log.h>

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <aidl/android/hardware/camera/common/Status.h>
#include <aidl/android/hardware/camera/device/BufferRequest.h>
#include <aidl/android/hardware/camera/device/BufferRequestStatus.h>
#include <aidl/android/hardware/camera/device/BufferStatus.h>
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
    return format == AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM ||
           format == AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM ||
           format == AHARDWAREBUFFER_FORMAT_R8G8B8_UNORM;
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
        handle->data[i] = cached.fds[i];
    }
    for (size_t i = 0; i < cached.ints.size(); ++i) {
        handle->data[cached.fds.size() + i] = cached.ints[i];
    }
    return handle;
}

CachedBuffer cacheFrom(const StreamBuffer& buffer) {
    CachedBuffer cached;
    if (buffer.buffer.fds.empty()) {
        return cached;
    }
    cached.fds.reserve(buffer.buffer.fds.size());
    for (const auto& fd : buffer.buffer.fds) {
        // The descriptor in the request belongs to the request's parcel, so the
        // session keeps a duplicate and closes that when the request is done.
        cached.fds.push_back(fd.get() >= 0 ? dup(fd.get()) : -1);
    }
    cached.ints = buffer.buffer.ints;
    for (const auto& fd : buffer.acquireFence.fds) {
        // A well-formed request carries at most one descriptor in the fence.
        // -1 means "no fence", which is what a buffer that was never written to
        // arrives with.
        if (fd.get() >= 0) {
            cached.acquireFenceFd = dup(fd.get());
        }
        break;
    }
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
    if (!frameSource_.start(videoDevice_)) {
        return ::ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(Status::INTERNAL_ERROR));
    }
    // The provider reads the loopback device's size when it starts, and the
    // characteristics report it as the sensor size. The loopback writer can
    // change the size later, so the two can differ; naming both here is what
    // makes that visible instead of showing up as a stretched preview.
    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "serving %s: characteristics say %ux%u, the device carries %ux%u",
                        videoDevice_.c_str(), sensorWidth_, sensorHeight_,
                        frameSource_.width(), frameSource_.height());
    callback_ = callback;
    workerRunning_ = true;
    worker_ = std::thread([this] { workerLoop(); });
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::close() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
    }
    requestReady_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    workerRunning_ = false;
    frameSource_.stop();
    callback_.reset();
    return ::ndk::ScopedAStatus::ok();
}

bool CameraDeviceSession::streamIsSupported(
        const ::aidl::android::hardware::camera::device::Stream& stream) const {
    // One definition of "supported", shared with the answer ICameraDevice gives
    // the framework before it configures anything.
    return isStreamSupported(stream);
}

::ndk::ScopedAStatus CameraDeviceSession::configureStreams(
        const ::aidl::android::hardware::camera::device::StreamConfiguration&
                in_requestedConfiguration,
        std::vector<::aidl::android::hardware::camera::device::HalStream>* _aidl_return) {
    _aidl_return->clear();
    if (in_requestedConfiguration.streams.empty()) {
        return ::ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(
                        aidl::android::hardware::camera::common::Status::ILLEGAL_ARGUMENT));
    }
    if (in_requestedConfiguration.operationMode !=
        aidl::android::hardware::camera::device::StreamConfigurationMode::NORMAL_MODE) {
        // Constrained high speed mode needs a fixed size and frame rate this
        // camera cannot promise.
        return ::ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(
                        aidl::android::hardware::camera::common::Status::ILLEGAL_ARGUMENT));
    }

    int blobStreams = 0;
    std::vector<Stream> streams;
    streams.reserve(in_requestedConfiguration.streams.size());
    for (const auto& requested : in_requestedConfiguration.streams) {
        if (!streamIsSupported(requested)) {
            __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                                "rejecting a %dx%d stream of format %d", requested.width,
                                requested.height, static_cast<int32_t>(requested.format));
            return ::ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(
                        aidl::android::hardware::camera::common::Status::ILLEGAL_ARGUMENT));
        }
        const int32_t format = static_cast<int32_t>(requested.format);
        if (format == kHalPixelFormatBlob) {
            ++blobStreams;
        }
    }
    if (blobStreams > 1) {
        // One JPEG stream is all the encoder handles at a time.
        return ::ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(
                        aidl::android::hardware::camera::common::Status::ILLEGAL_ARGUMENT));
    }

    for (const auto& requested : in_requestedConfiguration.streams) {
        Stream stream;
        stream.id = requested.id;
        stream.width = requested.width;
        stream.height = requested.height;
        stream.bufferSize = requested.bufferSize;
        stream.usage = requested.usage;
        stream.dataSpace = requested.dataSpace;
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
        halStream.overrideDataSpace = stream.isBlob ? Dataspace::JFIF : Dataspace::UNKNOWN;
        halStream.supportOffline = false;
        _aidl_return->push_back(halStream);
    }

    // Requests queued against the previous configuration describe stream ids and
    // buffers that are about to stop existing. They are answered, not dropped:
    // an unanswered request stays in the framework's in-flight list, and the next
    // open of the camera is then waiting for a frame that will never be reported.
    std::deque<PendingRequest> stale;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stale.swap(pending_);
        streams_ = std::move(streams);
        streamConfigCounter_ = in_requestedConfiguration.streamConfigCounter;
        // A new configuration means new buffers; each stream's real layout is
        // worth logging once again.
        describedStreams_.clear();
        configured_ = true;
    }
    for (auto& request : stale) {
        reportRequestError(request, -1);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::constructDefaultRequestSettings(
        ::aidl::android::hardware::camera::device::RequestTemplate in_type,
        ::aidl::android::hardware::camera::device::CameraMetadata* _aidl_return) {
    _aidl_return->metadata = buildDefaultRequestSettings(static_cast<int>(in_type), sensorWidth_,
                                                        sensorHeight_);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::flush() {
    // A flushed request still counts as in-flight in the framework until it is
    // answered, so every pending request is reported as failed before it is
    // dropped: leaving it unanswered is what makes the framework's in-flight
    // list grow without bound.
    //
    // The queue is emptied under the lock and answered outside it: a callback is
    // a call into the framework, and making calls into the framework while
    // holding the lock this session uses for its own bookkeeping is how a slow
    // or re-entrant callback turns into a stalled session.
    std::vector<PendingRequest> stale;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        while (!pending_.empty()) {
            stale.push_back(std::move(pending_.front()));
            pending_.pop_front();
        }
    }
    for (auto& request : stale) {
        reportRequestError(request, -1);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::getCaptureRequestMetadataQueue(
        ::aidl::android::hardware::common::fmq::MQDescriptor<
                int8_t, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>*
                _aidl_return) {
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
    _aidl_return->grantors = {};
    _aidl_return->quantum = 0;
    _aidl_return->flags = 0;
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::isReconfigurationRequired(
        const ::aidl::android::hardware::camera::device::CameraMetadata& /*in_oldSessionParams*/,
        const ::aidl::android::hardware::camera::device::CameraMetadata& /*in_newSessionParams*/,
        bool* _aidl_return) {
    // Session parameters never change what this camera can do.
    *_aidl_return = false;
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::processCaptureRequest(
        const std::vector<::aidl::android::hardware::camera::device::CaptureRequest>& in_requests,
        const std::vector<::aidl::android::hardware::camera::device::BufferCache>&
        /*in_cachesToRemove*/,
        int32_t* _aidl_return) {
    if (in_requests.empty()) {
        *_aidl_return = 0;
        return ::ndk::ScopedAStatus::ok();
    }
    std::vector<PendingRequest> dropped;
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
        for (const auto& request : in_requests) {
            PendingRequest pending;
            pending.frameNumber = request.frameNumber;
            pending.settings = request.settings.metadata;
            pending.buffers.reserve(request.outputBuffers.size());
            for (const auto& buffer : request.outputBuffers) {
                // The handles belong to the request's parcel, so the session
                // takes its own copy of the descriptors before queueing it.
                pending.buffers.emplace_back(buffer.streamId, cacheFrom(buffer));
            }
            // A request may legitimately have no output targets - camera
            // applications use them to run 3A before a capture. Such a request
            // still gets a shutter and a metadata result; inventing a buffer for
            // every configured stream would report errors for buffers the
            // framework never submitted.
            pending_.push_back(std::move(pending));
            while (pending_.size() > kMaxPendingRequests) {
                // The loopback device cannot keep up. Dropping a request
                // silently is what leaves the framework's frame tracker
                // waiting for a reply that never comes: camera2 grows its
                // pending-frame list until the app runs out of heap and dies
                // in FrameNumberTracker.updateCompletedFrameNumber, so the
                // dropped request is reported as an error instead - after the
                // lock is released, since reporting is a call into the
                // framework.
                dropped.push_back(std::move(pending_.front()));
                pending_.pop_front();
            }
        }
    }
    for (auto& request : dropped) {
        reportRequestError(request, -1);
    }
    requestReady_.notify_all();
    *_aidl_return = static_cast<int32_t>(in_requests.size());
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::signalStreamFlush(
        const std::vector<int32_t>& in_streamIds, int32_t /*in_streamConfigCounter*/) {
    // Same contract as flush(): each request that leaves the queue because a
    // stream went away has to be answered with an error, otherwise the
    // framework keeps it in its in-flight list forever.
    std::vector<std::pair<PendingRequest, int32_t>> stale;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int32_t streamId : in_streamIds) {
            for (auto it = pending_.begin(); it != pending_.end();) {
                const bool carries = std::any_of(
                        it->buffers.begin(), it->buffers.end(),
                        [streamId](const std::pair<int32_t, CachedBuffer>& attached) {
                            return attached.first == streamId;
                        });
                if (carries) {
                    stale.emplace_back(std::move(*it), streamId);
                    it = pending_.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
    for (auto& [request, streamId] : stale) {
        reportRequestError(request, streamId);
    }
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus CameraDeviceSession::switchToOffline(
        const std::vector<int32_t>& /*in_streamsToKeep*/,
        ::aidl::android::hardware::camera::device::CameraOfflineSessionInfo*
        /*out_offlineSessionInfo*/,
        std::shared_ptr<::aidl::android::hardware::camera::device::ICameraOfflineSession>*
                _aidl_return) {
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
    if (locked == 0 && *mapped != nullptr) {
        return true;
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
    description.width = static_cast<uint32_t>(stream.width);
    description.height = static_cast<uint32_t>(stream.height);
    description.layers = 1;
    description.format = streamAHardwareBufferFormat(stream.isBlob,
                                                     static_cast<int32_t>(stream.format));
    description.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                        AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
    description.stride = stream.isBlob ? 0 : static_cast<uint32_t>(stream.width);
    const int created = AHardwareBuffer_createFromHandle(
            &description, native, kHandleSemanticsDefault, &hardwareBuffer);
    if (created != 0) {
        // Nothing took the handle over, so it is still ours.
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

    if (stream.isBlob || format == AHARDWAREBUFFER_FORMAT_BLOB) {
        // The application says how the sensor was held, and a HAL that ignores it
        // writes photographs on their side: a phone in portrait produces frames
        // whose memory is landscape, and every gallery then shows the picture
        // turned ninety degrees.
        std::vector<uint8_t> jpeg = encodeJpegYu12(frame.planes.data(), frame.width, frame.height,
                                                   frame.width, 90,
                                                   jpegOrientationFor(settings));
        // The framework sizes BLOB buffers from ANDROID_JPEG_MAX_SIZE, so there
        // is always room; the check is only a guard against a broken image.
        const size_t capacity = stream.bufferSize > 0
                ? static_cast<size_t>(stream.bufferSize)
                : static_cast<size_t>(actual.height) * actual.stride;
        void* mapped = nullptr;
        if (!jpeg.empty() && jpeg.size() <= capacity &&
            lockBuffer(hardwareBuffer, duplicateFence(handle), &mapped)) {
            memcpy(mapped, jpeg.data(), jpeg.size());
            *bytesWritten = jpeg.size();
            ok = true;
        } else if (jpeg.size() > capacity) {
            __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                                "the encoded frame (%zu bytes) does not fit the %zu byte buffer",
                                jpeg.size(), capacity);
        }
    } else if (isYuv420Format(format)) {
        AHardwareBuffer_Planes planes = {};
        // Multi-planar buffers - which is every YUV one - need the plane
        // variant of the lock; AHardwareBuffer_lock refuses them.
        const int fence = duplicateFence(handle);
        const int locked = AHardwareBuffer_lockPlanes(
                hardwareBuffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, fence, nullptr, &planes);
        if (locked != 0 || planes.planeCount < 3) {
            // Nothing took the fence over, so the duplicate is ours to close.
            if (fence >= 0) {
                ::close(fence);
            }
            __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                                "cannot lock the %u plane graphics buffer of stream %d: %d",
                                planes.planeCount, stream.id, locked);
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
            if (convertYu12ToYuv420(frame.planes.data(), frame.width, frame.height, frame.width,
                                    width, height, destination)) {
                *bytesWritten = static_cast<size_t>(planes.planes[0].rowStride) * height +
                                static_cast<size_t>(planes.planes[1].rowStride) * height / 2 +
                                static_cast<size_t>(planes.planes[2].rowStride) * height / 2;
                ok = true;
            }
            AHardwareBuffer_unlock(hardwareBuffer, nullptr);
        }
    } else if (isRgbaFormat(format)) {
        void* mapped = nullptr;
        if (lockBuffer(hardwareBuffer, duplicateFence(handle), &mapped)) {
            std::vector<uint8_t> rgba(rgbaSize(width, height));
            if (convertYu12ToRgba(frame.planes.data(), frame.width, frame.height, frame.width,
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

void CameraDeviceSession::workerLoop() {
    while (true) {
        PendingRequest request;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            requestReady_.wait(lock, [this] { return closed_ || !pending_.empty(); });
            if (closed_) {
                return;
            }
            request = std::move(pending_.front());
            pending_.pop_front();
        }
        if (callback_ == nullptr) {
            continue;
        }

        FrameSource::Frame frame;
        if (!frameSource_.waitForFrame(frame, 1000)) {
            // Nothing has arrived from the host. The request that was being
            // served is what never completed, not one of its buffers, and only
            // an ERROR_REQUEST closes it in the framework's tracker.
            //
            // Everything already queued is going to fail in the same second, so
            // the backlog is failed together rather than one request per timeout:
            // the framework keeps submitting while the queue drains at one
            // request per second, its in-flight list fills up, and the camera app
            // is left with a device that has stopped answering.
            std::vector<PendingRequest> stale;
            stale.push_back(std::move(request));
            {
                std::lock_guard<std::mutex> lock(mutex_);
                while (!pending_.empty()) {
                    stale.push_back(std::move(pending_.front()));
                    pending_.pop_front();
                }
            }
            __android_log_print(ANDROID_LOG_WARN, kLogTag,
                                "no frame arrived from %s; failing %zu queued request(s), last was "
                                "%d",
                                videoDevice_.c_str(), stale.size(), stale.front().frameNumber);
            for (auto& queued : stale) {
                reportRequestError(queued, -1);
            }
            continue;
        }

        // One frame answers every request that is waiting for it. The loopback
        // device runs at the rate the host bridge writes frames, which is slower
        // than the rate the framework submits requests at; handing a frame to a
        // single request left the rest queued, and every request the queue had
        // to drop made the framework submit another, so the queue and the
        // framework's in-flight list grew without bound. The queue is emptied
        // under the lock so a request submitted during delivery is served by
        // the next frame rather than lost.
        std::vector<PendingRequest> batch;
        batch.push_back(std::move(request));
        {
            std::lock_guard<std::mutex> lock(mutex_);
            while (!pending_.empty()) {
                batch.push_back(std::move(pending_.front()));
                pending_.pop_front();
            }
        }
        for (auto& queued : batch) {
            deliverFrame(frame, queued);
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
    size_t jpegBytes = 0;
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
            jpegBytes = bytes;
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
    };
    for (int32_t key : echoKeys) {
        requestSettings.copyTo(metadata, static_cast<uint32_t>(key));
    }
    metadata.addInt64(ANDROID_SENSOR_TIMESTAMP, &timestamp, 1);
    const uint8_t aeState = ANDROID_CONTROL_AE_STATE_CONVERGED;
    metadata.addByte(ANDROID_CONTROL_AE_STATE, &aeState, 1);
    const uint8_t afState = ANDROID_CONTROL_AF_STATE_INACTIVE;
    metadata.addByte(ANDROID_CONTROL_AF_STATE, &afState, 1);
    const uint8_t awbState = ANDROID_CONTROL_AWB_STATE_CONVERGED;
    metadata.addByte(ANDROID_CONTROL_AWB_STATE, &awbState, 1);
    const uint8_t pipelineDepth = 4;
    metadata.addByte(ANDROID_REQUEST_PIPELINE_DEPTH, &pipelineDepth, 1);
    metadata.addInt32(ANDROID_JPEG_ORIENTATION, &orientation, 1);
    if (jpegStreamId >= 0) {
        const int32_t size = static_cast<int32_t>(jpegBytes);
        metadata.addInt32(ANDROID_JPEG_SIZE, &size, 1);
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
