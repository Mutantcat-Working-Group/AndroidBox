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


class StubAdb:
    """An adb that answers the device list and fails or empties everything else."""

    def __init__(self, directory, devices=("emulator-5555\tdevice",), extra=""):
        self.path = Path(directory) / "adb"
        listing = " ".join(f"'{line}'" for line in ("List of devices attached", *devices))
        self.path.write_text(
            "#!/bin/sh\n"
            f"printf '%s\\n' {listing}\n"
            "case \"$*\" in\n"
            "  devices*) exit 0;;\n"
            "esac\n"
            "case \"$*\" in\n"
            f"{extra}"
            "esac\n"
            "exit 0\n",
            encoding="utf-8",
        )
        # The device list is answered above; every other probe lands here and
        # prints nothing, which is what an empty guest produces.
        if not extra:
            self.path.write_text(
                "#!/bin/sh\n"
                f"case \"$*\" in\n"
                f"  devices*) printf '%s\\n' {listing};;\n"
                "esac\n"
                "exit 0\n",
                encoding="utf-8",
            )
        self.path.chmod(self.path.stat().st_mode | stat.S_IEXEC)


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
            adb = Path(directory) / "adb"
            adb.write_text(
                "#!/bin/sh\n"
                "case \"$*\" in\n"
                "  devices*) printf '%s\\n' 'List of devices attached' 'emulator-5555\tdevice';;\n"
                "  *dumpsys*) printf '%s\\n' 'noise line' 'Number of camera devices: 1' "
                "'more noise';;\n"
                "esac\n"
                "exit 0\n", encoding="utf-8")
            adb.chmod(adb.stat().st_mode | stat.S_IEXEC)
            text = report.build_report(str(adb), None)
        self.assertIn("Number of camera devices: 1", text.split("== Camera provider")[0])
        self.assertIn("nothing matching", text)

    def test_the_report_collects_installed_hashes_and_service_state(self):
        report = load()
        probes = {heading: arguments for heading, arguments, _keep in report.PROBES}
        self.assertIn("sha256sum /vendor/bin/hw/android.hardware.camera.provider",
                      " ".join(probes["Camera provider installed in /vendor"]))
        self.assertIn("getprop init.svc.vendor.camera-external",
                      " ".join(probes["Camera provider process"]))

    def test_the_device_listing_keeps_stream_activity_evidence(self):
        report = load()
        with tempfile.TemporaryDirectory() as directory:
            adb = Path(directory) / "adb"
            adb.write_text(
                "#!/bin/sh\n"
                "case \"$*\" in\n"
                "  devices*) printf '%s\\n' 'List of devices attached' 'emulator-5555\tdevice';;\n"
                "  *dumpsys*) printf '%s\\n' 'noise line' 'Number of camera devices: 1' "
                "'stream 0 configured' 'request 7 completed';;\n"
                "esac\n"
                "exit 0\n", encoding="utf-8")
            adb.chmod(adb.stat().st_mode | stat.S_IEXEC)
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
            adb = Path(directory) / "adb"
            adb.write_text(
                "#!/bin/sh\n"
                "case \"$*\" in\n"
                "  devices*) printf '%s\\n' 'List of devices attached';;\n"
                "  *) echo 'device offline' >&2; exit 1;;\n"
                "esac\n", encoding="utf-8")
            adb.chmod(adb.stat().st_mode | stat.S_IEXEC)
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
        response = io.BytesIO(b'{"source":"pattern","last_host_frame_age_seconds":null,'
                              b'"host_frames":0,"pattern_frames":12,"last_frame_bytes":1234}')
        with patch.object(report.urllib.request, "urlopen", return_value=response):
            text = report.probe_preview(7101)
        self.assertIn("source: pattern", text)
        self.assertIn("host frames: 0", text)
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

        def text(bridge):
            return ("AndroidBox camera report\n"
                    "\n== Camera devices Android knows about ==\n  Number of camera devices: 1\n"
                    "\n== Camera provider installed in /vendor ==\n  camera.provider\n"
                    "\n== Camera provider binder service ==\n  camera.provider\n"
                    "\n== Provider and camera service log ==\n"
                    "  CameraHal: request 7 returned 2 buffers\n"
                    f"\n== Host camera bridge status ==\n  {bridge}\n")

        self.assertIn("host frames",
                      " ".join(report.verdict(text("source: host\n  last host frame age seconds: 0.2"))))
        self.assertIn("test pattern",
                      " ".join(report.verdict(text("source: pattern\n  host frames: 0"))))
        self.assertIn("host source not established",
                      " ".join(report.verdict(text("preview port not found"))))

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

    def test_adb_is_found_where_the_application_keeps_it(self):
        report = load()
        self.assertEqual(report.ADB_CANDIDATES[0], SCRIPT.parent.parent / "build" / "platform-tools" / "adb")
        if "ANDROIDBOX_ADB" in os.environ:
            self.skipTest("ANDROIDBOX_ADB is set in this environment")


if __name__ == "__main__":
    unittest.main()
