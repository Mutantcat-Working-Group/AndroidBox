"""Collect the evidence needed to tell a camera problem from a camera absence.

Diagnosing an Android camera that does not work needs facts that live in
different places: whether the provider is installed into the vendor overlay,
whether Android started it and found a device, whether the loopback node carries
a format the provider can read, what the provider itself logged while frames
were being requested, and whether the bridge's latest picture came from the
webcam or its test pattern. Asking for them one command at a time is how a report
ends up missing the one that mattered.

This script runs all of them over adb against a running guest and prints one
report. It reads and reports only; nothing on the guest is changed.

    python scripts/camera_report.py                 # print the report
    python scripts/camera_report.py --save camera.txt
    python scripts/camera_report.py --save camera.txt --screenshot camera-screen.png

The optional screenshot captures the current Android screen through adb. Open the
camera app first; the PNG is evidence of what the app actually displayed.

adb comes from the same places the application takes it from: the frozen bundle
when this runs beside one, the staged platform-tools directory in a checkout, or
PATH.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
import urllib.request

REPORT_ROOT = Path(__file__).resolve().parent.parent
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
ADB_CANDIDATES = (
    REPORT_ROOT / "build" / "platform-tools" / "adb",
    REPORT_ROOT / "AndroidBox.app" / "Contents" / "Resources" / "runtime" / "bin" / "adb",
    Path("/Applications/AndroidBox.app/Contents/Resources/runtime/bin/adb"),
)

# Each probe answers one question, and the heading is the question. `dumpsys
# media.camera` is long enough to bury an answer, so it is filtered here rather
# than in the reader's head.
PROBES = (
    ("Android version and ABI",
     ["shell", "getprop ro.build.version.release; getprop ro.product.cpu.abilist"],
     None),
    ("Camera devices Android knows about",
     ["shell", "dumpsys", "media.camera"],
     ("camera devices", "Camera 0 information", "Number of camera", "stream", "request",
       "frame", "client")),
    # adb joins a shell command's arguments with spaces. Passing "sh", "-c" and
    # the script as separate argv items therefore turns the script into
    # positional parameters and runs a bare `getprop`/`ls`; keep each compound
    # command in one argument so the remote shell receives the semicolons.
    ("Camera provider installed in /vendor",
     ["shell", "ls -l /vendor/bin/hw | grep -i camera; "
               "ls -l /vendor/etc/vintf/manifest | grep -i camera; "
               "ls -l /vendor/etc/init | grep -i camera; "
               "sha256sum /vendor/bin/hw/android.hardware.camera.provider@2.4-external-service "
               "2>/dev/null"],
     None),
    ("Camera provider binder service",
      ["shell", "service check android.hardware.camera.provider.ICameraProvider/external/0 "
                "|| echo 'no camera provider service'"],
      None),
    ("Camera provider process",
     ["shell", "getprop init.svc.vendor.camera-external; "
               "ps -A | grep -i camera || echo 'no camera process'"],
     None),
    ("Loopback node and its format",
     ["shell", "ls -l /dev/video* 2>/dev/null || echo 'no video node'; "
               "cat /sys/module/v4l2loopback/version 2>/dev/null || true"],
     None),
    ("Provider and camera service log",
     ["logcat", "-d", "-v", "epoch", "-s", "CameraHal:V", "androidbox-camera:V",
      "Camera3-Device:V", "CameraService:W", "-t", "400"],
     None),
)


def find_adb(explicit: str | None = None) -> str:
    if explicit:
        return explicit
    override = os.environ.get("ANDROIDBOX_ADB")
    if override:
        return override
    for candidate in ADB_CANDIDATES:
        if candidate.is_file():
            return str(candidate)
    found = shutil.which("adb")
    if found:
        return found
    raise SystemExit("adb was not found. Pass --adb, set ANDROIDBOX_ADB, or put adb on PATH.")


def find_preview_port() -> int | None:
    """Find the host-side QEMU forwarding for the bridge's preview/status port."""
    override = os.environ.get("ANDROIDBOX_CAMERA_PREVIEW_PORT")
    if override:
        try:
            return int(override)
        except ValueError:
            return None
    for command in (["ps", "-ax", "-o", "command="], ["ps", "-ef"]):
        try:
            completed = subprocess.run(command, capture_output=True, text=True, timeout=5)
        except (OSError, subprocess.TimeoutExpired):
            continue
        for line in completed.stdout.splitlines():
            if "qemu-system" not in line:
                continue
            match = re.search(r"hostfwd=tcp:127\.0\.0\.1:(\d+)-:7101(?:\D|$)", line)
            if match:
                return int(match.group(1))
    return None


def probe_preview(port: int | None) -> str:
    """Read the bridge's own host-vs-test-pattern status over its forwarded port."""
    if port is None:
        return "  (preview port not found; pass --preview-port)"
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{port}/status", timeout=5) as response:
            status = json.loads(response.read())
    except (OSError, ValueError) as error:
        return f"  (the preview status probe failed: {error})"
    if not isinstance(status, dict):
        return "  (the preview status probe returned invalid JSON)"
    def age_text(value):
        try:
            return "unknown" if value is None else f"{float(value):.3f}"
        except (TypeError, ValueError):
            return "unknown"

    return "\n".join((
        f"  source: {status.get('source', 'unknown')}",
        f"  written source: {status.get('written_source', 'unknown')}",
        f"  last host frame age seconds: {age_text(status.get('last_host_frame_age_seconds'))}",
        f"  last host write age seconds: {age_text(status.get('last_host_write_age_seconds'))}",
        f"  last host write unix ms: {status.get('last_host_write_unix_ms') or 'unknown'}",
        f"  host frames: {status.get('host_frames', 0)}",
        f"  host writes: {status.get('host_writes', 0)}",
        f"  pattern frames: {status.get('pattern_frames', 0)}",
        f"  pattern writes: {status.get('pattern_writes', 0)}",
        f"  last frame bytes: {status.get('last_frame_bytes', 0)}",
    ))


def adb_serial(adb: str) -> str | None:
    """The one attached device, or None when the caller should not pin a serial.

    A single-emulator setup does not need -s, and passing an unexpected serial
    makes adb fail on a machine that has the device listed under another name.
    """
    try:
        output = subprocess.run([adb, "devices"], capture_output=True, text=True,
                                errors="replace", timeout=30)
    except (OSError, subprocess.TimeoutExpired):
        # `adb devices` failing is reported by the probes themselves, with the
        # reason; the caller only needs to know it cannot pin a serial.
        return None
    serials = [line.split("\t", 1)[0].strip() for line in output.stdout.splitlines()[1:]
               if "\tdevice" in line]
    return serials[0] if len(serials) == 1 else None


def probe(adb: str, serial: str | None, arguments: list[str], keep: tuple[str, ...] | None) -> str:
    command = [adb] + (["-s", serial] if serial else []) + arguments
    try:
        completed = subprocess.run(command, capture_output=True, text=True, errors="replace",
                                   timeout=120)
    except OSError as error:
        return f"  (the probe could not run: {error})"
    except subprocess.TimeoutExpired:
        return "  (the probe timed out; the guest is not answering)"
    text = completed.stdout.strip()
    if completed.returncode != 0:
        problem = completed.stderr.strip() or f"exit status {completed.returncode}"
        return f"  (the probe failed: {problem})"
    if keep:
        lines = [line for line in text.splitlines()
                 if any(word.lower() in line.lower() for word in keep)]
        return "\n".join(f"  {line.strip()}" for line in lines) or "  (nothing matching)"
    return "\n".join(f"  {line.rstrip()}" for line in text.splitlines()) or "  (empty)"


def capture_screenshot(adb: str, serial: str | None, target: str | Path) -> str:
    """Save the current Android screen as PNG evidence without changing the guest."""
    command = [adb] + (["-s", serial] if serial else []) + ["exec-out", "screencap", "-p"]
    try:
        completed = subprocess.run(command, capture_output=True, timeout=30)
    except OSError as error:
        return f"failed: {error}"
    except subprocess.TimeoutExpired:
        return "failed: adb screencap timed out"
    if completed.returncode != 0:
        detail = completed.stderr.decode("utf-8", errors="replace").strip()
        detail = " ".join(detail.splitlines()) or f"exit status {completed.returncode}"
        return f"failed: {detail}"
    if not completed.stdout.startswith(PNG_SIGNATURE):
        return "failed: adb screencap did not return a PNG"
    path = Path(target)
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(completed.stdout)
    except OSError as error:
        return f"failed: {error}"
    return f"saved {path} ({len(completed.stdout)} bytes)"


def section(report: str, heading: str) -> str:
    """The body of one section, or an empty string when it is not there."""
    marker = f"== {heading} =="
    if marker not in report:
        return ""
    body = report.split(marker, 1)[1]
    return body.split("\n== ", 1)[0]


def verdict(report: str) -> list[str]:
    """Turn the report into the smallest statement that is certainly true.

    Nothing here guesses. Each line is decided by one fact in one section, and a
    report that answers none of the questions says so - which is itself the useful
    answer, because it means the guest never got far enough to have an opinion.
    """
    probes = [part for part in report.split("\n== ")[1:]
              if not part.startswith("Host camera bridge status ==")]
    failure_markers = ("the probe could not run", "the probe timed out", "the probe failed")
    unreachable = [part for part in probes
                   if any(marker in part for marker in failure_markers)]
    if probes and len(unreachable) == len(probes):
        return ["adb could not reach a usable Android device; start it, authorize adb, or pass "
                "--adb. Nothing above came from Android, so no camera stage can be diagnosed."]

    installed = section(report, "Camera provider installed in /vendor").lower()
    binder = section(report, "Camera provider binder service").lower()
    devices = section(report, "Camera devices Android knows about")
    log = section(report, "Provider and camera service log")
    bridge = section(report, "Host camera bridge status")
    source_match = re.search(r"^\s*written source:\s*(\S+)", bridge, re.MULTILINE)
    age_match = re.search(
        r"^\s*last host write age seconds:\s*([0-9]+(?:\.[0-9]+)?)", bridge, re.MULTILINE)
    write_ms_match = re.search(r"^\s*last host write unix ms:\s*(\d+)", bridge, re.MULTILINE)
    bridge_source = source_match.group(1) if source_match else "unknown"
    recent_host = (bridge_source == "host" and age_match is not None
                   and float(age_match.group(1)) <= 5.0 and write_ms_match is not None)
    host_write_seconds = (float(write_ms_match.group(1)) / 1000.0
                          if write_ms_match is not None else None)

    def has_result_after_host_write(predicate):
        if host_write_seconds is None:
            return False
        for line in log.splitlines():
            timestamp = re.match(r"^\s*(\d+\.\d+)\s", line)
            if timestamp and float(timestamp.group(1)) + 0.001 >= host_write_seconds \
                    and predicate(line):
                return True
        return False

    recent_returned = recent_host and has_result_after_host_write(
        lambda line: "returned " in line and "buffers" in line and "returned 0 buffers" not in line)
    recent_frame = recent_host and has_result_after_host_write(
        lambda line: "got a" in line and "frame" in line)

    # The installed provider is one specific file; looking for the word "camera"
    # matches the probe's own "(nothing matching)" and would hide the case.
    if installed and "camera.provider" not in installed:
        return ["the provider is not in /vendor: provision.sh installs it through the vendor "
                "overlay, so either the guest was never re-provisioned or the overlay is not "
                "mounted."]

    if binder and "camera.provider" not in binder:
        return ["the provider files are in /vendor but the camera.provider binder service is "
                "not registered: check the init service and the provider log below."]

    no_device = "Number of camera devices: 0" in devices.replace(":", ": ").replace("  ", " ")
    if no_device:
        return ["Android has no camera device. The provider is installed but cameraservice was "
                "given none: check that the init service started and that its manifest is in "
                "/vendor/etc/vintf/manifest."]

    # A failure line from earlier in the 400-line window must not override a
    # later provider result that is correlated with a recent host write.
    if recent_returned:
        return ["recent host writes reached the provider and were returned to CameraService; "
                "a visible preview in the camera app completes the end-to-end check."]
    if recent_frame:
        return ["recent host writes reached the provider; a visible preview in the camera "
                "app completes the end-to-end check."]

    if "no frame arrived from" in log:
        return ["a device exists but no frame reached the provider: camera-bridge.service is "
                "either stopped or has nothing to write to /dev/video0."]
    if "cannot lock" in log or "cannot adopt a graphics buffer" in log:
        return ["a frame reached the provider but the buffer could not be written. Check the "
                "usage flags in the configureStreams lines against what gralloc allocated."]
    if "not supported" in log.lower():
        return ["the provider refused a stream configuration: the app asked for a format or size "
                "it does not advertise, and the log line names which."]
    if "returned " in log and "buffers" in log and "returned 0 buffers" not in log:
        if bridge_source == "pattern":
            return ["the provider returned buffers, but the bridge reports the test pattern only; "
                    "this proves the HAL path, not webcam end-to-end delivery."]
        return ["the provider returned buffers to CameraService, but host source not established "
                "by this report; check the bridge status or pass --preview-port."]
    if "got a" in log and "frame" in log:
        if bridge_source == "pattern":
            return ["the provider saw frames, but the bridge reports the test pattern only; this "
                    "proves the HAL path, not webcam end-to-end delivery."]
        return ["the provider saw frames, but host source not established by this report; "
                "check the bridge status or pass --preview-port."]
    return ["a device exists and nothing in the log names a failure. The report above is what "
            "there is to go on."]


def build_report(adb: str, serial: str | None, preview_port: int | None = None) -> str:
    described = serial or "the only attached device"
    sections = [f"AndroidBox camera report\nadb: {adb}\nserial: {described}"]
    for heading, arguments, keep in PROBES:
        sections.append(f"\n== {heading} ==\n{probe(adb, serial, arguments, keep)}")
    sections.append(f"\n== Host camera bridge status ==\n{probe_preview(preview_port)}")
    return "\n".join(sections) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--adb", help="path to the adb to use")
    parser.add_argument("--save", help="write the report here as well as printing it")
    parser.add_argument("--preview-port", type=int,
                        help="host port forwarded to the camera bridge preview/status service")
    parser.add_argument("--screenshot",
                        help="save an Android screen PNG as camera-app frame evidence")
    options = parser.parse_args(argv)
    adb = find_adb(options.adb)
    preview_port = options.preview_port or find_preview_port()
    serial = adb_serial(adb)
    report = build_report(adb, serial, preview_port)
    conclusion = "\n".join(verdict(report))
    if options.screenshot:
        screenshot = capture_screenshot(adb, serial, options.screenshot)
        report += f"\n== Android screen screenshot ==\n  {screenshot}\n"
    print(report)
    print("== Conclusion ==\n" + conclusion)
    if options.save:
        Path(options.save).write_text(report + "\n== Conclusion ==\n" + conclusion + "\n",
                                      encoding="utf-8")
        print(f"saved to {options.save}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
