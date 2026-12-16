"""Collect the evidence needed to tell a camera problem from a camera absence.

Diagnosing an Android camera that does not work needs four facts that live in
four different places: whether the provider is installed into the vendor overlay,
whether Android started it and found a device, whether the loopback node carries
a format the provider can read, and what the provider itself logged while frames
were being requested. Asking for them one command at a time is how a report ends
up missing the one that mattered.

This script runs all of them over adb against a running guest and prints one
report. It reads and reports only; nothing on the guest is changed.

    python scripts/camera_report.py                 # print the report
    python scripts/camera_report.py --save camera.txt

adb comes from the same places the application takes it from: the frozen bundle
when this runs beside one, the staged platform-tools directory in a checkout, or
PATH.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

REPORT_ROOT = Path(__file__).resolve().parent.parent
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
     ["shell", "getprop", "ro.build.version.release"],
     ["shell", "getprop", "ro.product.cpu.abilist"]),
    ("Camera devices Android knows about",
     ["shell", "dumpsys", "media.camera"],
     ("camera devices", "Camera 0 information", "Number of camera")),
    ("Camera provider installed in /vendor",
     ["shell", "sh", "-c", "ls -l /vendor/bin/hw | grep -i camera; "
                           "ls -l /vendor/etc/vintf/manifest | grep -i camera; "
                           "ls -l /vendor/etc/init | grep -i camera"],
     None),
    ("Camera provider process",
     ["shell", "sh", "-c", "ps -A | grep -i camera || echo 'no camera process'"],
     None),
    ("Loopback node and its format",
     ["shell", "sh", "-c", "ls -l /dev/video* 2>/dev/null || echo 'no video node'; "
                           "cat /sys/module/v4l2loopback/version 2>/dev/null"],
     None),
    ("Provider and camera service log",
     ["logcat", "-d", "-v", "time", "-s", "CameraHal:V", "androidbox-camera:V",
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


def build_report(adb: str, serial: str | None) -> str:
    described = serial or "the only attached device"
    sections = [f"AndroidBox camera report\nadb: {adb}\nserial: {described}"]
    for heading, arguments, keep in PROBES:
        sections.append(f"\n== {heading} ==\n{probe(adb, serial, arguments, keep)}")
    return "\n".join(sections) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--adb", help="path to the adb to use")
    parser.add_argument("--save", help="write the report here as well as printing it")
    options = parser.parse_args(argv)
    adb = find_adb(options.adb)
    report = build_report(adb, adb_serial(adb))
    print(report)
    if options.save:
        Path(options.save).write_text(report, encoding="utf-8")
        print(f"saved to {options.save}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
