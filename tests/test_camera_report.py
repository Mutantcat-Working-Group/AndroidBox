"""The camera report has to survive a device that answers badly.

The script exists so a camera problem can be described in one go, and it runs on
a machine where the guest may be half broken: adb missing, no device attached,
the provider absent so `ls` finds nothing, `dumpsys` empty because the camera
service never started. Each of those has to produce a readable section rather
than a traceback, or the report is useless exactly when it is needed.

A stub adb is used here rather than a device, so the probes, the filtering and
the single-device rule are all exercised without one.
"""

import contextlib
import importlib.util
import io
import os
import stat
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

SCRIPT = Path(__file__).resolve().parent.parent / "scripts" / "camera_report.py"


def load():
    spec = importlib.util.spec_from_file_location("camera_report", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def write_stub_adb(directory, devices=("emulator-5555\tdevice",), dumpsys_lines=(), fail=False):
    """Create an executable adb stand-in on POSIX and Windows alike."""
    listing = ["List of devices attached", *devices]
    body = (
        "import sys\n"
        "args = sys.argv[1:]\n"
        f"listing = {listing!r}\n"
        f"dumpsys_lines = {tuple(dumpsys_lines)!r}\n"
        f"fail = {fail!r}\n"
        "if args and args[0] == 'devices':\n"
        "    print('\\n'.join(listing))\n"
        "elif fail:\n"
        "    print('device offline', file=sys.stderr)\n"
        "    sys.exit(1)\n"
        "elif 'dumpsys' in args:\n"
        "    if dumpsys_lines:\n"
        "        print('\\n'.join(dumpsys_lines))\n"
        "sys.exit(0)\n"
    )
    if os.name == "nt":
        script = Path(directory) / "adb_stub.py"
        script.write_text(body, encoding="utf-8")
        path = Path(directory) / "adb.cmd"
        path.write_text(f'@echo off\r\n"{sys.executable}" "{script}" %*\r\n',
                        encoding="utf-8")
    else:
        path = Path(directory) / "adb"
        path.write_text(f"#!{sys.executable}\n" + body, encoding="utf-8")
        path.chmod(path.stat().st_mode | stat.S_IEXEC)
    return path


class StubAdb:
    """An adb that answers the device list and fails or empties everything else."""

    def __init__(self, directory, devices=("emulator-5555\tdevice",)):
        self.path = write_stub_adb(directory, devices=devices)


class CameraReportTests(unittest.TestCase):
    def test_the_report_answers_every_question_even_when_the_guest_is_empty(self):
        report = load()
        with tempfile.TemporaryDirectory() as directory:
            adb = str(StubAdb(directory).path)
            text = report.build_report(adb, None)
        for heading in ("Android version and ABI", "Camera devices Android knows about",
                        "Camera provider installed in /vendor", "Camera provider binder service",
                        "Camera provider process", "Loopback node and its format",
                        "Provider and camera service log"):
            self.assertIn(f"== {heading} ==", text)
        self.assertIn("(empty)", text)

    def test_a_failing_probe_is_reported_rather_than_raised(self):
        report = load()
        # An adb path that does not exist makes every probe fail the same way.
        with tempfile.TemporaryDirectory() as directory:
            missing = str(Path(directory) / "not-adb")
            text = report.build_report(missing, None)
        self.assertIn("the probe could not run", text)
        self.assertNotIn("Traceback", text)

    def test_a_single_attached_device_is_pinned_and_several_are_not(self):
        report = load()
        with tempfile.TemporaryDirectory() as directory:
            one = str(StubAdb(directory).path)
            self.assertEqual(report.adb_serial(one), "emulator-5555")
        with tempfile.TemporaryDirectory() as directory:
            two = str(StubAdb(directory, devices=("emulator-5555\tdevice",
                                                  "R58M12345\tdevice")).path)
            self.assertIsNone(report.adb_serial(two),
                              "two devices means the caller has to choose, not this helper")

    def test_the_device_listing_is_filtered_to_the_answer(self):
        report = load()
        with tempfile.TemporaryDirectory() as directory:
            # A stub that prints the two lines a real dumpsys prints among many.
            adb = write_stub_adb(
                directory,
                dumpsys_lines=("noise line", "Number of camera devices: 1", "more noise"))
            text = report.build_report(str(adb), None)
        self.assertIn("Number of camera devices: 1", text.split("== Camera provider")[0])
        self.assertNotIn("noise line", text)
        self.assertIn("(empty)", text)

    def test_the_report_collects_installed_hashes_and_service_state(self):
        report = load()
        probes = {heading: arguments for heading, arguments, _keep in report.PROBES}
        self.assertIn("sha256sum /vendor/bin/hw/android.hardware.camera.provider",
                      " ".join(probes["Camera provider installed in /vendor"]))
        self.assertIn("getprop init.svc.vendor.camera-external",
                      " ".join(probes["Camera provider process"]))
        self.assertIn("service check android.hardware.camera.provider",
                      " ".join(probes["Camera provider binder service"]))

    def test_compound_shell_probes_reach_the_remote_shell(self):
        # adb joins argv with spaces, so `sh -c "a; b"` arrives as `sh -c a; b`
        # and runs only `a`. Compound probes must be one shell argument.
        report = load()
        probes = {heading: arguments for heading, arguments, _keep in report.PROBES}
        self.assertIn("ro.product.cpu.abilist",
                      " ".join(probes["Android version and ABI"]))
        for heading in ("Camera provider installed in /vendor",
                        "Camera provider binder service",
                        "Camera provider process",
                        "Loopback node and its format"):
            arguments = probes[heading]
            self.assertEqual(arguments[:1], ["shell"], heading)
            self.assertEqual(len(arguments), 2, heading)
            self.assertNotIn("-c", arguments, heading)

    def test_the_device_listing_keeps_stream_activity_evidence(self):
        report = load()
        with tempfile.TemporaryDirectory() as directory:
            adb = write_stub_adb(
                directory,
                dumpsys_lines=("noise line", "Number of camera devices: 1",
                               "stream 0 configured", "request 7 completed"))
            text = report.build_report(str(adb), None)
        self.assertIn("stream 0 configured", text)
        self.assertIn("request 7 completed", text)

    def test_the_conclusion_names_the_stage_that_failed(self):
        """Each verdict is decided by one fact, not by the absence of others."""
        report = load()

        def text(vendor="android.hardware.camera.provider@2.4-external-service",
                 devices="Number of camera devices: 1", log="CameraHal: got a 640x480 frame",
                 binder="android.hardware.camera.provider.ICameraProvider/external/0"):
            return ("AndroidBox camera report\n"
                    f"\n== Camera devices Android knows about ==\n  {devices}\n"
                    f"\n== Camera provider installed in /vendor ==\n  {vendor}\n"
                    f"\n== Camera provider binder service ==\n  {binder}\n"
                    f"\n== Provider and camera service log ==\n  {log}\n")

        self.assertIn("not in /vendor", " ".join(report.verdict(text(vendor="(empty)"))))
        self.assertIn("not registered",
                      " ".join(report.verdict(text(binder="no camera provider service"))))
        self.assertIn("no camera device",
                      " ".join(report.verdict(text(devices="Number of camera devices: 0"))))
        self.assertIn("no frame reached",
                      " ".join(report.verdict(text(log="no frame arrived from /dev/video0"))))
        self.assertIn("could not be written",
                      " ".join(report.verdict(text(log="cannot lock the 3 plane graphics buffer"))))
        self.assertIn("host source not established", " ".join(report.verdict(text())))
        self.assertIn("returned buffers",
                      " ".join(report.verdict(text(log="CameraHal: request 7 returned 2 buffers"))))

    def test_an_unreachable_guest_says_so_instead_of_guessing(self):
        report = load()
        text = report.build_report("/nonexistent/adb", None)
        self.assertIn("adb could not reach", " ".join(report.verdict(text)))

    def test_all_probe_failures_are_not_reported_as_a_missing_hal(self):
        report = load()
        with tempfile.TemporaryDirectory() as directory:
            adb = write_stub_adb(directory, devices=(), fail=True)
            text = report.build_report(str(adb), None)
        conclusion = " ".join(report.verdict(text))
        self.assertIn("could not reach", conclusion)
        self.assertNotIn("not in /vendor", conclusion)

    def test_the_preview_port_is_discovered_from_the_qemu_command_line(self):
        report = load()
        completed = SimpleNamespace(returncode=0, stdout=(
            "/path/qemu-system-aarch64 -netdev user,id=n0,"
            "hostfwd=tcp:127.0.0.1:43117-:7101,hostfwd=tcp:127.0.0.1:43118-:7100\n"),
            stderr="")
        with patch.object(report.subprocess, "run", return_value=completed):
            self.assertEqual(report.find_preview_port(), 43117)

    def test_the_preview_status_probe_formats_the_bridge_source(self):
        report = load()
        response = io.BytesIO(b'{"source":"pattern","written_source":"pattern",'
                              b'"last_host_frame_age_seconds":null,'
                              b'"last_host_write_age_seconds":null,'
                              b'"last_host_write_unix_ms":null,'
                              b'"host_frames":0,"host_writes":0,'
                              b'"pattern_frames":12,"pattern_writes":12,"last_frame_bytes":1234}')
        with patch.object(report.urllib.request, "urlopen", return_value=response):
            text = report.probe_preview(7101)
        self.assertIn("source: pattern", text)
        self.assertIn("written source: pattern", text)
        self.assertIn("last host write unix ms: unknown", text)
        self.assertIn("host frames: 0", text)
        self.assertIn("host writes: 0", text)
        self.assertIn("pattern frames: 12", text)

    def test_the_report_includes_the_host_bridge_status(self):
        report = load()
        with tempfile.TemporaryDirectory() as directory:
            adb = str(StubAdb(directory).path)
            with patch.object(report, "probe_preview", return_value="  source: host"):
                text = report.build_report(adb, None, preview_port=7101)
        self.assertIn("== Host camera bridge status ==", text)
        self.assertIn("source: host", text)

    def test_the_conclusion_separates_host_frames_from_the_test_pattern(self):
        report = load()

        def text(bridge, log="1700000000.500 123 456 D CameraHal: request 7 returned 2 buffers"):
            return ("AndroidBox camera report\n"
                    "\n== Camera devices Android knows about ==\n  Number of camera devices: 1\n"
                    "\n== Camera provider installed in /vendor ==\n  camera.provider\n"
                    "\n== Camera provider binder service ==\n  camera.provider\n"
                    "\n== Provider and camera service log ==\n"
                    f"  {log}\n"
                    f"\n== Host camera bridge status ==\n  {bridge}\n")

        self.assertIn("host writes",
                      " ".join(report.verdict(text(
                          "source: host\n  written source: host\n"
                          "  last host write age seconds: 0.2\n"
                          "  last host write unix ms: 1700000000000"))))
        self.assertIn("test pattern",
                      " ".join(report.verdict(text(
                          "source: pattern\n  written source: pattern\n  host writes: 0"))))
        self.assertIn("host source not established",
                      " ".join(report.verdict(text("preview port not found"))))
        self.assertIn("host source not established",
                      " ".join(report.verdict(text(
                          "source: host\n  last host frame age seconds: 0.2"))),
                      "network receipt alone must not certify encoder delivery")
        self.assertIn("host source not established",
                      " ".join(report.verdict(text(
                          "source: host\n  written source: host\n"
                          "  last host write age seconds: 0.2\n"
                          "  last host write unix ms: 1700000000000",
                          log="1699999999.500 123 456 D CameraHal: request 6 returned 2 buffers"))),
                      "a provider result from before the host write is not E2E evidence")
        self.assertIn("host writes",
                      " ".join(report.verdict(text(
                          "source: host\n  written source: host\n"
                          "  last host write age seconds: 0.2\n"
                          "  last host write unix ms: 1700000000000",
                          log="1699999999.000 123 456 E androidbox-camera: no frame arrived from /dev/video0\n"
                              "  1700000000.500 123 456 D CameraHal: request 7 returned 2 buffers"))),
                      "a stale failure line must not override later correlated success")

    def test_the_saved_report_includes_the_conclusion(self):
        report = load()
        with tempfile.TemporaryDirectory() as directory:
            adb = str(StubAdb(directory).path)
            saved = Path(directory) / "camera.txt"
            with contextlib.redirect_stdout(io.StringIO()), \
                    contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(report.main(["--adb", adb, "--save", str(saved)]), 0)
            text = saved.read_text(encoding="utf-8")
        self.assertIn("== Conclusion ==", text)
        self.assertIn("Camera provider binder service", text)

    def test_screenshot_capture_writes_the_android_screen(self):
        report = load()
        png = b"\x89PNG\r\n\x1a\nscreen"
        completed = SimpleNamespace(returncode=0, stdout=png, stderr=b"")
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / "camera-screen.png"
            with patch.object(report.subprocess, "run", return_value=completed) as run:
                status = report.capture_screenshot("adb path", "emulator-5554", target)
            self.assertEqual(target.read_bytes(), png)
            self.assertIn("saved", status)
            run.assert_called_once_with(
                ["adb path", "-s", "emulator-5554", "exec-out", "screencap", "-p"],
                capture_output=True, timeout=30)

    def test_screenshot_capture_rejects_non_png_output(self):
        report = load()
        completed = SimpleNamespace(returncode=0, stdout=b"not a png", stderr=b"")
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / "camera-screen.png"
            with patch.object(report.subprocess, "run", return_value=completed):
                status = report.capture_screenshot("adb", None, target)
            self.assertIn("did not return a PNG", status)
            self.assertFalse(target.exists())

    def test_screenshot_failure_is_recorded_without_losing_the_report(self):
        report = load()
        with tempfile.TemporaryDirectory() as directory:
            adb = str(StubAdb(directory).path)
            saved = Path(directory) / "camera.txt"
            screen = Path(directory) / "camera-screen.png"
            with contextlib.redirect_stdout(io.StringIO()), \
                    contextlib.redirect_stderr(io.StringIO()):
                code = report.main(["--adb", adb, "--save", str(saved),
                                    "--screenshot", str(screen)])
            text = saved.read_text(encoding="utf-8")
        self.assertEqual(code, 0)
        self.assertIn("== Android screen screenshot ==", text)
        self.assertIn("did not return a PNG", text)
        self.assertIn("== Conclusion ==", text)

    def test_adb_is_found_where_the_application_keeps_it(self):
        report = load()
        self.assertEqual(report.ADB_CANDIDATES[0], SCRIPT.parent.parent / "build" / "platform-tools" / "adb")
        if "ANDROIDBOX_ADB" in os.environ:
            self.skipTest("ANDROIDBOX_ADB is set in this environment")


if __name__ == "__main__":
    unittest.main()
