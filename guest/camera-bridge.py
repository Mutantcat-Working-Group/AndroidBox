"""Feed the guest loopback camera from the frames the host streams over TCP.

Runs inside the Ubuntu support layer only. One ffmpeg process turns MJPEG
frames into a V4L2 stream and writes them to the loopback camera device, while
this script decides what goes into that pipe: the frames the host sends over
port 7100 while a webcam is attached, or a still test pattern while it sends
nothing. The bridge also serves the same picture over HTTP on port 7101, so a
guest browser can show the webcam even though the Android image ships no camera
HAL and no camera app can enumerate a device. Only the guest standard library
is used, because the guest receives this file from the seed.

The host cannot tell a guest that is still booting from a guest whose bridge is
down, because QEMU answers a forwarded port long before anything in the guest
listens on it. The bridge therefore answers with a greeting the moment it
accepts a connection, which lets the host tell the two apart and keep its
webcam off until there is somebody to stream to.
"""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import queue
import socket
import subprocess
import sys
import threading
import time

CAMERA_PORT = 7100
PREVIEW_PORT = 7101
CAMERA_GREETING = b"ANDROIDBOX-CAMERA-1\n"
PREVIEW_BOUNDARY = b"androidbox-frame"
# How long a host connection may stay quiet before the bridge drops it, and how
# long the encoder goes without host frames before the test pattern returns.
IDLE_TOLERANCE = 60.0
IDLE_FALLBACK = 5.0
# The provider declares 15-30fps, and cameraservice's buffer loop times a
# waitForFrame against that rate: a pattern slower than its floor leaves every
# request unanswered until it times out, and the stale buffers pile up until
# checkInflightMapLengthLocked reports the in-flight list too large. The pattern
# therefore runs at the 5fps the slowest declared rate allows.
TEST_PATTERN_INTERVAL = 0.2
# Frames the encoder may sit behind the network; a faster host drops the oldest
# frame instead of stalling the link that feeds the loopback camera.
FRAME_QUEUE = 8
# A webcam JPEG is far smaller than this; the cap only prevents a broken sender
# from growing the reassembly buffer without bound.
MAX_JPEG_BYTES = 8 * 1024 * 1024
STILL_PATTERN = Path("/var/lib/androidbox/camera-pattern.jpg")
PREVIEW_PAGE = b"""<!doctype html>
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>AndroidBox camera</title>
<style>
html, body { margin: 0; height: 100%; background: #0b1220; }
img { display: block; width: 100%; height: 100%; object-fit: contain; }
</style>
<img id="view" src="stream"
     onerror="this.onerror=null;this.src='snapshot.jpg?'+Date.now()">
"""


class Latest:
    """The newest frame, shared with the HTTP preview."""

    def __init__(self):
        self.lock = threading.Lock()
        self.arrived = threading.Event()
        self.data = b""
        self.source = "none"
        self.last_host_frame = None
        self.host_frames = 0
        self.pattern_frames = 0
        # Network receipt and encoder delivery are different facts. The report
        # may only certify webcam E2E after ffmpeg accepted a host frame, not
        # merely after the socket parser produced one.
        self.written_source = "none"
        self.last_host_write = None
        self.last_host_write_unix_ms = None
        self.host_writes = 0
        self.pattern_writes = 0

    def publish(self, data, source="host", written=False):
        with self.lock:
            now = time.monotonic()
            if written and source == "pattern":
                # A fallback frame is current, unlike an older queued host
                # frame completing after newer network previews arrived.
                self.data = data
                self.source = source
            if not written:
                self.data = data
                self.source = source
                if source == "host":
                    self.last_host_frame = now
                    self.host_frames += 1
                elif source == "pattern":
                    self.pattern_frames += 1
            else:
                self.written_source = source
                if source == "host":
                    self.last_host_write = now
                    self.last_host_write_unix_ms = time.time_ns() // 1_000_000
                    self.host_writes += 1
                elif source == "pattern":
                    self.pattern_writes += 1
        if not written or source == "pattern":
            self.arrived.set()

    def snapshot(self):
        with self.lock:
            return self.data

    def status(self):
        with self.lock:
            now = time.monotonic()
            frame_age = None if self.last_host_frame is None else max(
                0.0, now - self.last_host_frame)
            write_age = None if self.last_host_write is None else max(
                0.0, now - self.last_host_write)
            return {
                "source": self.source,
                "written_source": self.written_source,
                "last_host_frame_age_seconds": frame_age,
                "last_host_write_age_seconds": write_age,
                "last_host_write_unix_ms": self.last_host_write_unix_ms,
                "host_frames": self.host_frames,
                "host_writes": self.host_writes,
                "pattern_frames": self.pattern_frames,
                "pattern_writes": self.pattern_writes,
                "last_frame_bytes": len(self.data),
            }

    def take(self, timeout):
        """Return the newest frame, or None when none arrived in time."""
        if self.arrived.wait(timeout):
            self.arrived.clear()
            return self.snapshot()
        return None


class JpegFramer:
    """Reassemble JPEG SOI/EOI frames from an arbitrary TCP byte stream."""

    def __init__(self):
        self.buffer = bytearray()

    def feed(self, data):
        frames = []
        self.buffer.extend(data)
        while True:
            start = self.buffer.find(b"\xff\xd8")
            if start < 0:
                # A trailing FF may be the first half of the next SOI.
                if self.buffer.endswith(b"\xff"):
                    self.buffer[:] = self.buffer[-1:]
                else:
                    self.buffer.clear()
                break
            if start:
                del self.buffer[:start]
            end = self.buffer.find(b"\xff\xd9", 2)
            if end >= 0:
                frames.append(bytes(self.buffer[:end + 2]))
                del self.buffer[:end + 2]
                continue
            if len(self.buffer) > MAX_JPEG_BYTES:
                # Discard the incomplete frame and resynchronize on the next SOI.
                next_start = self.buffer.find(b"\xff\xd8", 2)
                if next_start < 0:
                    self.buffer.clear()
                else:
                    del self.buffer[:next_start]
                continue
            break
        return frames


class FrameQueue:
    """A bounded frame queue that drops the oldest frame, not the newest."""

    def __init__(self, size):
        self.queue = queue.Queue(maxsize=size)

    def get(self, timeout):
        """Take the oldest frame, or None when the queue stayed empty."""
        try:
            return self.queue.get(timeout=timeout)
        except queue.Empty:
            return None

    def offer(self, item):
        try:
            self.queue.put_nowait(item)
            return
        except queue.Full:
            pass
        try:
            self.queue.get_nowait()
        except queue.Empty:
            pass
        try:
            self.queue.put_nowait(item)
        except queue.Full:
            pass


def capture_test_pattern():
    """Render one still frame for hosts without a webcam, once per boot."""
    if STILL_PATTERN.is_file():
        return
    STILL_PATTERN.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
                    "-f", "lavfi", "-i", "testsrc2=size=640x480:rate=1",
                    "-frames:v", "1", str(STILL_PATTERN)], check=False)


def start_encoder(video):
    # image2pipe waits for the demuxer to sniff a whole frame before it opens
    # the output device, and until it does the loopback node carries no format
    # at all: a camera provider that asks for one gets EINVAL. The probe is
    # capped so the device comes up on the first frame the bridge writes, not
    # after ffmpeg decides it has seen enough.
    command = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin",
               "-analyzeduration", "0", "-probesize", "32",
               "-f", "image2pipe", "-vcodec", "mjpeg", "-i", "pipe:0",
               "-vf", "format=yuv420p", "-f", "v4l2", video]
    return subprocess.Popen(command, stdin=subprocess.PIPE)


def keep_device_format(video):
    """Make the loopback node remember its format after the writer goes away.

    The provider reads the format to learn the sensor size, and the encoder is
    restarted whenever it dies, so the format has to outlive a writer or the
    node answers EINVAL between restarts. Without it the provider is left
    guessing the size of a stream it cannot read, which is what leaves a camera
    app showing a black preview while the bridge is alive.

    The control is what the v4l2loopback driver offers for this, and setting it
    is best effort: a host without v4l-utils, or an old kernel without the
    control, is not a reason to stop the bridge. It is still worth a line in
    the log, because a failure here is otherwise indistinguishable from a
    camera that simply never comes up.
    """
    try:
        subprocess.run(["v4l2-ctl", "-d", video, "--set-ctrl", "keep_format=1"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       check=False, timeout=10)
    except (OSError, subprocess.SubprocessError) as error:
        print(f"camera bridge: could not keep {video} at its format: {error}",
              file=sys.stderr, flush=True)


class Encoder:
    """Own the ffmpeg process that writes the loopback camera device.

    A device with no reader stalls after a couple of frames, and a video node
    that disappears takes the encoder with it. Both would take the host link
    down with them if the bridge fed ffmpeg directly from the network thread,
    so frames travel through a bounded queue that the writer drains at its own
    pace, restarting the encoder whenever it stops.
    """

    def __init__(self, video, frames, latest):
        self.video = video
        self.frames = frames
        self.latest = latest
        self.process = None
        self.stop = threading.Event()

    def run(self):
        self.restart()
        last_host_frame = 0.0
        last_pattern = 0.0
        while not self.stop.is_set():
            try:
                payload = self.frames.get(timeout=0.2)
            except queue.Empty:
                payload = None
            if payload is not None:
                last_host_frame = time.monotonic()
                last_pattern = 0.0
                if self.write(payload):
                    self.latest.publish(payload, source="host", written=True)
                    continue
                self.restart()
                continue
            if time.monotonic() - last_host_frame < IDLE_FALLBACK:
                continue
            now = time.monotonic()
            if now - last_pattern < TEST_PATTERN_INTERVAL:
                continue
            last_pattern = now
            pattern = self.pattern()
            if pattern and not self.write(pattern):
                self.restart()
            elif pattern:
                self.latest.publish(pattern, source="pattern", written=True)

    def write(self, payload):
        """Hand one frame to the encoder; False when the encoder is gone."""
        if self.process is None or self.process.poll() is not None:
            return False
        try:
            self.process.stdin.write(payload)
            self.process.stdin.flush()
        except (BrokenPipeError, ValueError, OSError):
            return False
        return True

    def restart(self):
        if self.process is not None:
            if self.process.poll() is None:
                self.process.kill()
            self.process = None
        print("camera bridge: restarting the frame encoder", file=sys.stderr, flush=True)
        self.process = start_encoder(self.video)

    def pattern(self):
        try:
            return STILL_PATTERN.read_bytes()
        except OSError:
            return None

    def close(self):
        self.stop.set()
        if self.process is not None and self.process.poll() is None:
            self.process.kill()


class PreviewHandler(BaseHTTPRequestHandler):
    """Serve the webcam picture to a guest browser as MJPEG."""

    server_version = "AndroidBoxCamera"
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        route = self.path.split("?")[0]
        if route == "/snapshot.jpg":
            self.serve_snapshot()
        elif route == "/status":
            self.serve_status()
        elif route in ("/stream", "/"):
            self.serve_stream()
        else:
            self.send_error(404)

    def serve_status(self):
        body = json.dumps(self.server.store.status(), sort_keys=True).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def serve_snapshot(self):
        frame = self.server.store.snapshot()
        if not frame:
            self.send_error(503)
            return
        self.send_response(200)
        self.send_header("Content-Type", "image/jpeg")
        self.send_header("Content-Length", str(len(frame)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            self.wfile.write(frame)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def serve_stream(self):
        if self.path.split("?")[0] == "/":
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(PREVIEW_PAGE)))
            self.end_headers()
            try:
                self.wfile.write(PREVIEW_PAGE)
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        self.send_response(200)
        self.send_header("Content-Type", "multipart/x-mixed-replace; boundary="
                         + PREVIEW_BOUNDARY.decode())
        self.send_header("Cache-Control", "no-store, no-cache, must-revalidate")
        self.end_headers()
        while True:
            frame = self.server.store.take(1.0)
            if frame is None:
                continue
            try:
                self.wfile.write(b"--" + PREVIEW_BOUNDARY + b"\r\n"
                                 b"Content-Type: image/jpeg\r\nContent-Length: "
                                 + str(len(frame)).encode() + b"\r\n\r\n"
                                 + frame + b"\r\n")
                self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, OSError):
                return


def start_preview(latest, bind=("0.0.0.0", PREVIEW_PORT)):
    server = ThreadingHTTPServer(bind, PreviewHandler)
    server.store = latest
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def open_listener(port):
    """Bind the camera port, returning None when the guest already took it."""
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        listener.bind(("0.0.0.0", port))
        listener.listen(2)
    except OSError as error:
        print(f"camera bridge: cannot listen on {port}: {error}", file=sys.stderr)
        listener.close()
        return None
    return listener


def serve_connection(connection, frames, latest):
    """Greet one host and publish every frame it sends until it goes quiet."""
    try:
        connection.sendall(CAMERA_GREETING)
    except OSError:
        return
    connection.settimeout(0.5)
    last_host_frame = time.monotonic()
    framer = JpegFramer()
    while True:
        try:
            data = connection.recv(262144)
        except socket.timeout:
            if time.monotonic() - last_host_frame > IDLE_TOLERANCE:
                break
            continue
        except OSError:
            break
        if not data:
            break
        for frame in framer.feed(data):
            frames.offer(frame)
            latest.publish(frame)
            last_host_frame = time.monotonic()


def serve_camera(frames, latest, listener=None, stop=None):
    """Accept host connections, greet them, and publish their frames."""
    if listener is None:
        listener = open_listener(CAMERA_PORT)
        if listener is None:
            return False
    listener.settimeout(0.5)
    try:
        while stop is None or not stop.is_set():
            try:
                connection, _ = listener.accept()
            except socket.timeout:
                continue
            except OSError:
                continue
            with connection:
                serve_connection(connection, frames, latest)
    finally:
        listener.close()
    return True


def main():
    video = sys.argv[1] if len(sys.argv) > 1 else "/dev/video0"
    if not Path(video).exists():
        print(f"camera bridge: {video} is not available", file=sys.stderr)
        return 1
    capture_test_pattern()
    frames = FrameQueue(FRAME_QUEUE)
    latest = Latest()
    if STILL_PATTERN.is_file():
        latest.publish(STILL_PATTERN.read_bytes(), source="pattern")
    start_preview(latest)
    keep_device_format(video)
    writer = Encoder(video, frames, latest)
    threading.Thread(target=writer.run, daemon=True).start()
    try:
        served = serve_camera(frames, latest)
    finally:
        writer.close()
    # systemd's Restart=on-failure only reacts to a nonzero exit. A bind failure
    # must be visible as a failure or a transient port conflict leaves the
    # bridge down until the next boot.
    return 0 if served else 1


if __name__ == "__main__":
    sys.exit(main())
