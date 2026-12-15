"""Run the provider's host-compilable checks on this machine.

Two translation units in ``guest/camera-hal/src`` include no Android header:
``pixels.cpp`` turns a YU12 frame into the layout of an output buffer, and
``metadata.cpp`` writes the ``camera_metadata`` blob the framework parses. Both
are exactly the kind of code whose mistakes are invisible until a preview
appears or a camera fails to open, and both can be compiled and executed here.

The tests skip where no C++ compiler is installed; the release workflow and the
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


@unittest.skipUnless(compiler(), "no C++ compiler on this machine")
class HostCompiledTests(unittest.TestCase):
    def run_host_check(self, name):
        tool = compiler()
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / f"{name}_test"
            build = subprocess.run(
                [tool, "-std=c++17", "-Wall", "-Wextra", f"-I{HAL / 'src'}",
                 str(HAL / "tests" / f"{name}_test.cpp"), str(HAL / "src" / f"{name}.cpp"),
                 "-o", str(binary)],
                capture_output=True, text=True, errors="replace")
            # These units are built with the same flags under the NDK, so a
            # warning here is a defect rather than noise.
            self.assertEqual(build.returncode, 0, build.stderr)
            self.assertEqual(build.stderr.strip(), "", f"{name}.cpp must build warning-free")
            run = subprocess.run([str(binary)], capture_output=True, text=True, errors="replace")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("all checks passed", run.stdout, run.stdout)

    def test_pixel_converters_match_the_layouts_the_framework_hands_over(self):
        """Planar and interleaved YUV, the downscale, and the RGBA path."""
        self.run_host_check("pixels")

    def test_metadata_blob_matches_the_format_the_framework_parses(self):
        """Header, entry table, inline values, spilled data, and read back."""
        self.run_host_check("metadata")


if __name__ == "__main__":
    unittest.main()
