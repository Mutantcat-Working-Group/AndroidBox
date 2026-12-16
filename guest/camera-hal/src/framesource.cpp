// Read frames from the loopback camera device.
#include "framesource.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <android/log.h>
#include <chrono>
#include <string>
#include <linux/videodev2.h>

namespace androidbox {
namespace camera {

namespace {

constexpr int kBufferCount = 2;
constexpr int kMaxFrameBytes = 32u << 20;  // Sanity cap for 8192x8192 YUV.
// How long the device may carry no format before the provider gives up. The
// bridge writes a test pattern within a few seconds of starting, so a longer
// wait than that means there is no writer at all.
constexpr int kFormatWaitMs = 30000;
// How long to wait before reconnecting a stream that ended on its own: long
// enough that a writer mid-restart is not hammered, short enough that the
// preview comes back without the application noticing.
constexpr int kReconnectSliceMs = 100;
constexpr int kReconnectSlices = 10;

void logError(const char* what) {
    __android_log_print(ANDROID_LOG_ERROR, "androidbox-camera", "%s: %s", what, strerror(errno));
}

// The pixel layout every converter in this provider assumes. The bridge writes
// YU12; if the writer on the other side of the loopback device picks anything
// else, the frames arrive in a layout nothing here can read, and the picture is
// noise. Naming the format in the log is what turns that from a mystery into a
// one-line diagnosis.
// V4L2 spells YU12 "YUV420"; the kernel header does not define a YU12 alias.
constexpr uint32_t kExpectedFourcc = V4L2_PIX_FMT_YUV420;

// A V4L2 fourcc is four characters packed little endian, so it prints in the
// order a person writes it.
std::string fourccName(uint32_t fourcc) {
    std::string name(4, ' ');
    for (int index = 0; index < 4; ++index) {
        const char letter = static_cast<char>((fourcc >> (index * 8)) & 0xff);
        name[static_cast<size_t>(index)] = letter >= 0x20 && letter < 0x7f ? letter : '?';
    }
    return name;
}

}  // namespace

FrameSource::~FrameSource() {
    stop();
}

bool FrameSource::start(const std::string& device) {
    device_ = device;
    if (!connect()) {
        return false;
    }
    const uint32_t width = frame_.width;
    const uint32_t height = frame_.height;
    running_ = true;
    thread_ = std::thread([this] { run(); });
    __android_log_print(ANDROID_LOG_INFO, "androidbox-camera", "streaming %ux%u from %s", width,
                        height, device.c_str());
    return true;
}

bool FrameSource::connect() {
    fd_ = open(device_.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd_ < 0) {
        logError("cannot open the loopback camera");
        return false;
    }
    struct v4l2_capability capability = {};
    if (ioctl(fd_, VIDIOC_QUERYCAP, &capability) < 0) {
        logError("the loopback camera has no V4L2 capabilities");
        disconnect();
        return false;
    }
    if ((capability.capabilities & V4L2_CAP_VIDEO_CAPTURE) == 0) {
        __android_log_print(ANDROID_LOG_ERROR, "androidbox-camera",
                            "the loopback camera does not capture");
        disconnect();
        return false;
    }
    if (!queryFormat()) {
        disconnect();
        return false;
    }
    if (!setupBuffers()) {
        disconnect();
        return false;
    }
    return true;
}

void FrameSource::disconnect() {
    teardownBuffers();
    if (fd_ >= 0) {
        close(fd_);
        fd_ = -1;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A frame published just before the bridge restarted belongs to the old
        // mapping. Retire it so the next waiter cannot receive those planes under
        // the format queryFormat() is about to install.
        frame_.planes.clear();
        frame_.timestampNs = 0;
        seenSerial_ = frameSerial_;
    }
    frameReady_.notify_all();
}

void FrameSource::stop() {
    running_ = false;
    frameReady_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    disconnect();
}

bool FrameSource::queryFormat() {
    // The format belongs to whoever writes the loopback device: until that
    // writer has called VIDIOC_S_FMT the node carries no format at all and
    // VIDIOC_G_FMT answers EINVAL. init starts the provider whenever the
    // container boots, which has nothing to do with when the bridge restarts
    // its encoder, so an idle device has to be waited for rather than treated
    // as a broken one.
    const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(kFormatWaitMs);
    for (;;) {
        struct v4l2_format format = {};
        format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(fd_, VIDIOC_G_FMT, &format) == 0) {
            const uint32_t width = format.fmt.pix.width;
            const uint32_t height = format.fmt.pix.height;
            const uint32_t fourcc = format.fmt.pix.pixelformat;
            const uint32_t stride = format.fmt.pix.bytesperline != 0
                    ? format.fmt.pix.bytesperline
                    : width;
            if (width == 0 || height == 0 || width > 8192 || height > 8192) {
                __android_log_print(ANDROID_LOG_ERROR, "androidbox-camera",
                                    "the loopback camera reports an unusable size %ux%u", width,
                                    height);
                return false;
            }
            if (fourcc != kExpectedFourcc) {
                __android_log_print(ANDROID_LOG_ERROR, "androidbox-camera",
                                    "the loopback camera carries %s, but only %s is supported",
                                    fourccName(fourcc).c_str(), fourccName(kExpectedFourcc).c_str());
                return false;
            }
            if ((width & 1) != 0 || (height & 1) != 0 || (stride & 1) != 0 || stride < width) {
                __android_log_print(ANDROID_LOG_ERROR, "androidbox-camera",
                                    "the loopback camera reports an unusable YU12 layout %ux%u "
                                    "stride %u",
                                    width, height, stride);
                return false;
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                frame_.width = width;
                frame_.height = height;
                frame_.stride = stride;
                frame_.fourcc = fourcc;
            }
            return true;
        }
        if (errno != EINVAL) {
            logError("cannot read the loopback camera format");
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            __android_log_print(ANDROID_LOG_ERROR, "androidbox-camera",
                                "the loopback camera carried no format for %d ms; "
                                "is the camera bridge writing to it?",
                                kFormatWaitMs);
            return false;
        }
        usleep(200 * 1000);
    }
}

bool FrameSource::setupBuffers() {
    struct v4l2_requestbuffers request = {};
    request.count = kBufferCount;
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    request.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd_, VIDIOC_REQBUFS, &request) < 0) {
        logError("cannot request loopback camera buffers");
        return false;
    }
    const int count = static_cast<int>(request.count);
    for (int index = 0; index < count; ++index) {
        struct v4l2_buffer buffer = {};
        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.index = static_cast<uint32_t>(index);
        if (ioctl(fd_, VIDIOC_QUERYBUF, &buffer) < 0) {
            logError("cannot query a loopback camera buffer");
            teardownBuffers();
            return false;
        }
        if (buffer.length == 0 || buffer.length > kMaxFrameBytes) {
            __android_log_print(ANDROID_LOG_ERROR, "androidbox-camera",
                                "loopback camera buffer %d has an unusable size %u", index,
                                buffer.length);
            teardownBuffers();
            return false;
        }
        void* mapped = mmap(nullptr, buffer.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd_,
                            buffer.m.offset);
        if (mapped == MAP_FAILED) {
            logError("cannot map a loopback camera buffer");
            teardownBuffers();
            return false;
        }
        buffers_.push_back(mapped);
        bufferLengths_.push_back(buffer.length);
        if (ioctl(fd_, VIDIOC_QBUF, &buffer) < 0) {
            logError("cannot queue a loopback camera buffer");
            teardownBuffers();
            return false;
        }
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd_, VIDIOC_STREAMON, &type) < 0) {
        logError("cannot start the loopback camera stream");
        teardownBuffers();
        return false;
    }
    return true;
}

void FrameSource::teardownBuffers() {
    if (fd_ >= 0 && !buffers_.empty()) {
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(fd_, VIDIOC_STREAMOFF, &type);
    }
    for (size_t index = 0; index < buffers_.size(); ++index) {
        // munmap() with length zero fails with EINVAL, leaking every mapping on
        // each reconnect. The length has to be the one returned by VIDIOC_QUERYBUF.
        munmap(buffers_[index], bufferLengths_[index]);
    }
    buffers_.clear();
    bufferLengths_.clear();
    if (fd_ >= 0) {
        struct v4l2_requestbuffers release = {};
        release.count = 0;
        release.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        release.memory = V4L2_MEMORY_MMAP;
        ioctl(fd_, VIDIOC_REQBUFS, &release);
    }
}

void FrameSource::run() {
    while (running_) {
        pump();
        if (!running_) {
            break;
        }
        // The stream ended without anyone asking it to. The usual cause is the
        // bridge restarting its encoder, which closes and reopens the loopback
        // device: the descriptors this thread was reading from are gone, and the
        // application would keep a black preview until it closed and reopened the
        // camera. Reconnecting keeps the session alive across that.
        __android_log_print(ANDROID_LOG_WARN, "androidbox-camera",
                            "the loopback camera stream ended; reconnecting");
        disconnect();
        for (int slice = 0; running_ && slice < kReconnectSlices; ++slice) {
            usleep(kReconnectSliceMs * 1000);
        }
        if (!running_) {
            break;
        }
        if (!connect()) {
            // The device is still away. Try again rather than leaving the thread
            // dead, but keep the wait between attempts so a missing node does not
            // turn into a busy loop.
            for (int slice = 0; running_ && slice < kReconnectSlices; ++slice) {
                usleep(kReconnectSliceMs * 1000);
            }
            continue;
        }
        __android_log_print(ANDROID_LOG_INFO, "androidbox-camera",
                            "reconnected to %s at %ux%u", device_.c_str(), width(), height());
    }
    running_ = false;
    frameReady_.notify_all();
}

void FrameSource::pump() {
    uint32_t lastWidth = 0;
    uint32_t lastHeight = 0;
    uint32_t lastStride = 0;
    uint32_t lastFourcc = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lastWidth = frame_.width;
        lastHeight = frame_.height;
        lastStride = frame_.stride;
        lastFourcc = frame_.fourcc;
    }
    while (running_) {
        struct pollfd descriptor = {};
        descriptor.fd = fd_;
        descriptor.events = POLLIN;
        const int ready = poll(&descriptor, 1, 250);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            logError("polling the loopback camera failed");
            break;
        }
        if (ready == 0) {
            continue;
        }
        struct v4l2_buffer buffer = {};
        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buffer.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd_, VIDIOC_DQBUF, &buffer) < 0) {
            if (errno == EAGAIN) {
                continue;
            }
            logError("dequeuing from the loopback camera failed");
            break;
        }
        if (buffer.index >= bufferLengths_.size()) {
            __android_log_print(ANDROID_LOG_ERROR, "androidbox-camera",
                                "the loopback camera returned invalid buffer index %u",
                                buffer.index);
            break;
        }
        size_t used = buffer.bytesused;
        const size_t capacity = bufferLengths_[buffer.index];
        const auto requeue = [&]() { ioctl(fd_, VIDIOC_QBUF, &buffer); };
        if (used > capacity) {
            __android_log_print(ANDROID_LOG_ERROR, "androidbox-camera",
                                "the loopback camera returned %zu bytes for a %zu byte buffer",
                                used, capacity);
            requeue();
            break;
        }
        Frame captured;
        // The writer owns the loopback format and may change it while this
        // reader stays open (the host streamer preserves the webcam's aspect
        // ratio). A dequeued buffer may have been produced under either format,
        // so any geometry change invalidates it: requeue and reconnect instead
        // of interpreting the new description with the old mapping.
        struct v4l2_format current = {};
        current.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(fd_, VIDIOC_G_FMT, &current) < 0) {
            logError("cannot read the loopback camera format after a frame");
            requeue();
            break;
        }
        captured.width = current.fmt.pix.width;
        captured.height = current.fmt.pix.height;
        captured.stride = current.fmt.pix.bytesperline != 0
                ? current.fmt.pix.bytesperline
                : captured.width;
        captured.fourcc = current.fmt.pix.pixelformat;
        if (captured.width == 0 || captured.height == 0 || captured.width > 8192 ||
            captured.height > 8192 || (captured.width & 1) != 0 ||
            (captured.height & 1) != 0 || (captured.stride & 1) != 0 ||
            captured.stride < captured.width || captured.fourcc != kExpectedFourcc) {
            __android_log_print(ANDROID_LOG_ERROR, "androidbox-camera",
                                "the loopback camera changed to an unusable YU12 layout "
                                "%ux%u stride %u format %s",
                                captured.width, captured.height, captured.stride,
                                fourccName(captured.fourcc).c_str());
            requeue();
            break;
        }
        if (captured.width != lastWidth || captured.height != lastHeight ||
            captured.stride != lastStride || captured.fourcc != lastFourcc) {
            __android_log_print(ANDROID_LOG_INFO, "androidbox-camera",
                                "loopback camera format changed to %ux%u stride %u %s; "
                                "reconnecting before converting a frame",
                                captured.width, captured.height, captured.stride,
                                fourccName(captured.fourcc).c_str());
            requeue();
            break;
        }
        const size_t chromaHeight = captured.height / 2;
        const size_t chromaStride = captured.stride / 2;
        const size_t requiredBytes = static_cast<size_t>(captured.stride) * captured.height +
                                     2 * chromaStride * chromaHeight;
        const size_t frameBytes = current.fmt.pix.sizeimage != 0
                ? static_cast<size_t>(current.fmt.pix.sizeimage)
                : requiredBytes;
        if (frameBytes > capacity || used < requiredBytes) {
            // The mapping or this particular frame is too small for the format
            // it claims. Rebuild the stream rather than reading past the buffer
            // or publishing a truncated plane.
            __android_log_print(ANDROID_LOG_ERROR, "androidbox-camera",
                                "loopback camera frame does not fit: used %zu, need %zu, "
                                "capacity %zu",
                                used, requiredBytes, capacity);
            requeue();
            break;
        }
        captured.timestampNs = static_cast<int64_t>(buffer.timestamp.tv_sec) * 1000000000LL +
                               buffer.timestamp.tv_usec * 1000LL;
        captured.planes.assign(static_cast<const uint8_t*>(buffers_[buffer.index]),
                               static_cast<const uint8_t*>(buffers_[buffer.index]) + used);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            frame_.width = captured.width;
            frame_.height = captured.height;
            frame_.stride = captured.stride;
            frame_.fourcc = captured.fourcc;
            frame_.planes = std::move(captured.planes);
            frame_.timestampNs = captured.timestampNs;
            ++frameSerial_;
        }
        frameReady_.notify_all();
        if (ioctl(fd_, VIDIOC_QBUF, &buffer) < 0) {
            logError("requeueing a loopback camera buffer failed");
            break;
        }
    }
}

void FrameSource::cancelWait() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++waitGeneration_;
    }
    frameReady_.notify_all();
}

uint64_t FrameSource::cancellationGeneration() {
    std::lock_guard<std::mutex> lock(mutex_);
    return waitGeneration_;
}

bool FrameSource::waitForFrame(Frame& out, int timeoutMs, uint64_t generation) {
    std::unique_lock<std::mutex> lock(mutex_);
    const bool arrived = frameReady_.wait_for(
            lock, std::chrono::milliseconds(timeoutMs), [this, generation] {
                return frameSerial_ > seenSerial_ || waitGeneration_ != generation;
            });
    if (!arrived || frameSerial_ == seenSerial_) {
        return false;
    }
    out = frame_;
    seenSerial_ = frameSerial_;
    return true;
}

uint32_t FrameSource::width() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return frame_.width;
}

uint32_t FrameSource::height() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return frame_.height;
}

}  // namespace camera
}  // namespace androidbox
