// The camera device session: configure streams, then fill them with frames.
//
// The session fills the buffers the framework attaches to each request. That is
// the contract CaptureRequest.aidl states for outputBuffers ("the HAL takes
// ownership of the handles in outputBuffers; the client must not access them
// until they are returned in a CaptureResult"), and it is the model this HAL
// deliberately stays on: it does not advertise
// ANDROID_INFO_SUPPORTED_BUFFER_MANAGEMENT_VERSION in its characteristics, so
// the framework keeps managing the buffers and never calls into the
// requestStreamBuffers path, where it would dequeue the app's surface on the
// HAL's binder thread and block there for as long as the app holds every
// buffer. AOSP's own external camera HAL fills request buffers the same way.
//
// The session therefore runs a worker thread that waits for a frame from the
// loopback device, fills the buffer of every output stream in each queued
// request, and hands the buffers back in processCaptureResult.
#ifndef ANDROIDBOX_CAMERA_DEVICE_SESSION_H
#define ANDROIDBOX_CAMERA_DEVICE_SESSION_H

#include <android/hardware_buffer.h>

#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <aidl/android/hardware/camera/device/BnCameraDeviceSession.h>

#include "framesource.h"
#include "metadata.h"

namespace androidbox {
namespace camera {

// A graphics buffer handle plus the file descriptors that keep it alive.
//
// The framework hands a buffer over in the request and keeps it until the
// result comes back, and the descriptors in the request belong to the request's
// parcel and close with it. The session therefore keeps duplicates of its own
// for as long as the request it is filling is queued, and closes them when the
// queued request goes away.
struct CachedBuffer {
    CachedBuffer() = default;
    ~CachedBuffer();
    CachedBuffer(const CachedBuffer& other);
    CachedBuffer& operator=(const CachedBuffer& other);
    CachedBuffer(CachedBuffer&& other) noexcept;
    CachedBuffer& operator=(CachedBuffer&& other) noexcept;

    std::vector<int> fds;
    std::vector<int> ints;
    // The acquire fence the framework attached, duplicated; -1 when there is
    // none. AHardwareBuffer_lock takes the descriptor over.
    int acquireFenceFd = -1;
};

class CameraDeviceSession
    : public aidl::android::hardware::camera::device::BnCameraDeviceSession {
public:
    CameraDeviceSession(std::string videoDevice, uint32_t sensorWidth, uint32_t sensorHeight);
    ~CameraDeviceSession() override;

    CameraDeviceSession(const CameraDeviceSession&) = delete;
    CameraDeviceSession& operator=(const CameraDeviceSession&) = delete;

    // Opens the loopback device and starts the frame worker.
    ::ndk::ScopedAStatus start(
            const std::shared_ptr<aidl::android::hardware::camera::device::ICameraDeviceCallback>&
                    callback);

    ::ndk::ScopedAStatus close() override;
    // The device uses this to distinguish a live owner from a closed session
    // whose binder proxy the framework has not dropped yet.
    bool isClosed();
    ::ndk::ScopedAStatus configureStreams(
            const ::aidl::android::hardware::camera::device::StreamConfiguration&
                    in_requestedConfiguration,
            std::vector<::aidl::android::hardware::camera::device::HalStream>* _aidl_return)
            override;
    ::ndk::ScopedAStatus constructDefaultRequestSettings(
            ::aidl::android::hardware::camera::device::RequestTemplate in_type,
            ::aidl::android::hardware::camera::device::CameraMetadata* _aidl_return) override;
    ::ndk::ScopedAStatus flush() override;
    ::ndk::ScopedAStatus getCaptureRequestMetadataQueue(
            ::aidl::android::hardware::common::fmq::MQDescriptor<
                    int8_t, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>*
                    _aidl_return) override;
    ::ndk::ScopedAStatus getCaptureResultMetadataQueue(
            ::aidl::android::hardware::common::fmq::MQDescriptor<
                    int8_t, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>*
                    _aidl_return) override;
    ::ndk::ScopedAStatus isReconfigurationRequired(
            const ::aidl::android::hardware::camera::device::CameraMetadata& in_oldSessionParams,
            const ::aidl::android::hardware::camera::device::CameraMetadata& in_newSessionParams,
            bool* _aidl_return) override;
    ::ndk::ScopedAStatus processCaptureRequest(
            const std::vector<::aidl::android::hardware::camera::device::CaptureRequest>&
                    in_requests,
            const std::vector<::aidl::android::hardware::camera::device::BufferCache>&
                    in_cachesToRemove,
            int32_t* _aidl_return) override;
    ::ndk::ScopedAStatus signalStreamFlush(const std::vector<int32_t>& in_streamIds,
                                           int32_t in_streamConfigCounter) override;
    ::ndk::ScopedAStatus switchToOffline(
            const std::vector<int32_t>& in_streamsToKeep,
            ::aidl::android::hardware::camera::device::CameraOfflineSessionInfo*
                    out_offlineSessionInfo,
            std::shared_ptr<::aidl::android::hardware::camera::device::ICameraOfflineSession>*
                    _aidl_return) override;
    ::ndk::ScopedAStatus repeatingRequestEnd(int32_t in_frameNumber,
                                             const std::vector<int32_t>& in_streamIds) override;

private:
    struct Stream {
        int32_t id = 0;
        int32_t width = 0;
        int32_t height = 0;
        int32_t bufferSize = 0;  // Only meaningful for BLOB streams.
        ::aidl::android::hardware::graphics::common::PixelFormat format =
                ::aidl::android::hardware::graphics::common::PixelFormat::BLOB;
        ::aidl::android::hardware::graphics::common::Dataspace dataSpace =
                ::aidl::android::hardware::graphics::common::Dataspace::UNKNOWN;
        ::aidl::android::hardware::graphics::common::BufferUsage usage =
                ::aidl::android::hardware::graphics::common::BufferUsage(0);
        bool isBlob = false;
    };

    struct PendingRequest {
        int32_t frameNumber = 0;
        // One entry per output stream the framework attached a buffer for.
        std::vector<std::pair<int32_t, CachedBuffer>> buffers;
        std::vector<uint8_t> settings;
        // Set by flush/reconfiguration/queue pressure, or when a stream flush
        // targets every output. The worker is the only thread that reports
        // results, so it can fail this request in FIFO order instead of letting
        // an error path overtake an older active frame.
        bool failed = false;
        int32_t errorStreamId = -1;
        // signalStreamFlush() is narrower than flush(): only these streams lose
        // their buffers. The rest of a multi-stream request must finish normally.
        std::vector<int32_t> flushFailedStreams;
        // Once the worker commits a request to normal frame delivery, a later
        // signal cannot retroactively discard a buffer that is already being
        // filled; returning it normally is timely and avoids a duplicate result.
        bool delivering = false;
    };

    // Frame delivery.
    void workerLoop();
    void finishActive(const std::shared_ptr<PendingRequest>& request);
    void deliverFrame(const FrameSource::Frame& frame, PendingRequest& request);
    bool fillStreamBuffer(const Stream& stream, const CachedBuffer& handle,
                          const MetadataView& settings,
                          const FrameSource::Frame& frame, size_t* bytesWritten);
    // A lock call takes ownership of the fence it is given and closes it, so it
    // is handed a duplicate; ours stays valid for the rest of the request and
    // is closed exactly once, by ~CachedBuffer.
    int duplicateFence(const CachedBuffer& handle) const;
    bool lockBuffer(AHardwareBuffer* buffer, int fence, void** mapped) const;
    void reportBufferError(const PendingRequest& request, int32_t streamId);
    void reportRequestError(const PendingRequest& request, int32_t streamId);
    // markStreamFlushed() runs with mutex_ held. reportStreamFlush() is
    // worker-only; forDelivery atomically commits the remaining buffers to
    // normal delivery so a later signal cannot race the fill.
    bool markStreamFlushed(PendingRequest& request, const std::vector<int32_t>& streamIds);
    bool reportStreamFlush(PendingRequest& request, bool forDelivery = false);

    // Stream bookkeeping.
    const Stream* findStream(int32_t id) const;

    std::string videoDevice_;
    uint32_t sensorWidth_;
    uint32_t sensorHeight_;

    std::shared_ptr<aidl::android::hardware::camera::device::ICameraDeviceCallback> callback_;
    std::mutex mutex_;
    std::condition_variable requestReady_;
    std::condition_variable flushDone_;
    std::deque<PendingRequest> pending_;
    // The worker owns requests from the moment it leaves pending_ until their
    // results are delivered. flush()/close() mark these failed and wait for the
    // vector to empty, so no late result can escape after quiescence.
    std::vector<std::shared_ptr<PendingRequest>> activeRequests_;
    bool flushing_ = false;
    // StreamBuffer.aidl: the first submission carries a handle, later ones carry
    // only bufferId. The mapping lives until the stream is removed or close().
    std::map<std::pair<int32_t, int64_t>, CachedBuffer> bufferCache_;
    // CaptureRequest.aidl: an empty settings blob repeats the most recently
    // submitted request. It is cleared by every successful configureStreams().
    std::vector<uint8_t> lastSettings_;
    bool closed_ = false;
    bool configured_ = false;
    int32_t streamConfigCounter_ = 0;
    // The last sensor timestamp handed to the framework. Camera3 rejects a
    // buffer whose timestamp does not increase, and one captured frame answers
    // several requests, so each of them gets its own tick instead of sharing the
    // frame's.
    int64_t lastDeliveredTimestampNs_ = 0;
    // Counts the frames handed to the framework so the per-frame log can be
    // thinned out; see deliverFrame.
    int64_t deliveredFrames_ = 0;
    // The worker gives the first request a longer startup wait, then uses the
    // steady-state timeout so a missing bridge cannot stall every retry.
    bool startupFrameWaitDone_ = false;
    // Stream ids whose real buffer layout has already been logged once.
    std::vector<int32_t> describedStreams_;

    std::vector<Stream> streams_;
    FrameSource frameSource_;
    std::thread worker_;
    bool workerRunning_ = false;
};

}  // namespace camera
}  // namespace androidbox

#endif  // ANDROIDBOX_CAMERA_DEVICE_SESSION_H
