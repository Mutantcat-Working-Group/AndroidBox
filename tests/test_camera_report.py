"""The camera report has to survive a device that answers badly.

The script exists so a camera problem can be described in one go, and it runs on
a machine where the guest may be half broken: adb missing, no device attached,
the provider absent so `ls` finds nothing, `dumpsys` empty because the camera
service never started. Each of those has to produce a readable section rather
than a traceback, or the report is useless exactly when it is needed.

A stub adb is used here rather than a device, so the probes, the filtering and
the single-device rule are all exercised without one.
"""

import importlib.util
import os
import stat
import tempfile
import unittest
from pathlib import Path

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
                        "Camera provider installed in /vendor", "Camera provider process",
                        "Loopback node and its format", "Provider and camera service log"):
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

    def test_adb_is_found_where_the_application_keeps_it(self):
        report = load()
        self.assertEqual(report.ADB_CANDIDATES[0], SCRIPT.parent.parent / "build" / "platform-tools" / "adb")
        if "ANDROIDBOX_ADB" in os.environ:
            self.skipTest("ANDROIDBOX_ADB is set in this environment")


if __name__ == "__main__":
    unittest.main()
