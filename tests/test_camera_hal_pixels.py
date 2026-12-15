"""Run the provider's pixel converters on this machine.

``guest/camera-hal/src/pixels.cpp`` includes no Android header, so unlike the
rest of the provider it can be compiled and executed here. That is worth doing
because the layouts it writes are invisible until a preview appears: a wrong
chroma stride shows up as a colour cast and a wrong plane offset shows up as
noise, and both look like "the camera is broken" rather than "one multiplier is
off by two".

The test skips where no C++ compiler is installed; the release workflow and the
development machines all have one.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

HAL = Path(__file__).resolve().parent.parent / "guest" / "camera-hal"


def compiler():
    for name in ("c++", "clang++", "g++"):
        found = shutil.which(name)
        if found:
            return found
    return None


class PixelConverterTests(unittest.TestCase):
    def test_converters_agree_with_the_layouts_the_framework_hands_over(self):
        tool = compiler()
        if tool is None:
            self.skipTest("no C++ compiler on this machine")
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "pixels_test"
            build = subprocess.run(
                [tool, "-std=c++17", "-Wall", "-Wextra", f"-I{HAL / 'src'}",
                 str(HAL / "tests" / "pixels_test.cpp"), str(HAL / "src" / "pixels.cpp"),
                 "-o", str(binary)],
                capture_output=True, text=True, errors="replace")
            # A warning here is a defect in its own right: the provider is built
            # with the same flags under the NDK.
            self.assertEqual(build.returncode, 0, build.stderr)
            self.assertEqual(build.stderr.strip(), "", "the converters must build warning-free")
            run = subprocess.run([str(binary)], capture_output=True, text=True, errors="replace")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("all checks passed", run.stdout)


if __name__ == "__main__":
    unittest.main()
