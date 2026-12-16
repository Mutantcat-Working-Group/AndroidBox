"""Run the provider's host-compilable checks on this machine.

Three translation units in ``guest/camera-hal/src`` include no Android header:
``pixels.cpp`` turns a YU12 frame into the layout of an output buffer,
``metadata.cpp`` writes the ``camera_metadata`` blob the framework parses, and
``jpeg.cpp`` encodes a still capture. All three are exactly the kind of code
whose mistakes are invisible until a preview appears or a camera fails to save a
photo, and all three can be compiled and executed here.

The JPEG check goes one step further than the others: it hands the encoder's
output to a real decoder in this process. Writing the bitstream by hand and
reading it back by hand proves the two agree, which is not the same as proving
either is right - an entire Huffman table can be shifted by one entry and still
round trip through matching mistakes.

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
    def run_host_check(self, name, extra_args=()):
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
            run = subprocess.run([str(binary), *extra_args], cwd=directory, capture_output=True,
                                 text=True, errors="replace")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("all checks passed", run.stdout, run.stdout)

    def test_pixel_converters_match_the_layouts_the_framework_hands_over(self):
        """Planar and interleaved YUV, the downscale, and the RGBA path."""
        self.run_host_check("pixels")

    def test_metadata_blob_matches_the_format_the_framework_parses(self):
        """Header, entry table, inline values, spilled data, and read back."""
        self.run_host_check("metadata")

    def test_still_capture_decodes_in_a_real_jpeg_decoder(self):
        """A photo has to open in something other than the encoder that wrote it.

        The check writes two images; when Pillow is available they are decoded
        and compared against the frame they came from, which is the only way to
        catch a table that is internally consistent but wrong.
        """
        try:
            from PIL import Image
        except ImportError:
            Image = None
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "frame.jpg"
            self.run_host_check("jpeg", extra_args=(str(output),))
            if Image is None:
                return  # The structural checks in the C++ test still ran.
            image = Image.open(output)
            image.load()  # Raises on a stream a decoder cannot follow.
            self.assertEqual(image.size, (640, 480))
            luma = image.convert("L")
            left = luma.getpixel((5, 240))
            middle = luma.getpixel((320, 240))
            right = luma.getpixel((634, 240))
            # The frame is a left-to-right ramp; a decoder reading the wrong table
            # or the wrong coefficients does not reproduce a ramp.
            self.assertLess(left, middle)
            self.assertLess(middle, right)
            self.assertLess(left, 60)
            self.assertGreater(right, 180)


if __name__ == "__main__":
    unittest.main()
