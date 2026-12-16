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
    # A unit that leans on another one says so here rather than having the test
    # guess: the JPEG encoder turns the picture itself, so it needs the pixel
    # helpers that do the turning.
    EXTRA_SOURCES = {"jpeg": ("pixels.cpp",)}

    def run_host_check(self, name, extra_args=()):
        tool = compiler()
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / f"{name}_test"
            sources = [str(HAL / "src" / f"{name}.cpp")]
            sources += [str(HAL / "src" / extra) for extra in self.EXTRA_SOURCES.get(name, ())]
            build = subprocess.run(
                [tool, "-std=c++17", "-Wall", "-Wextra", f"-I{HAL / 'src'}",
                 str(HAL / "tests" / f"{name}_test.cpp"), *sources, "-o", str(binary)],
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

    def test_colour_conversion_agrees_with_an_independent_implementation(self):
        """The matrix the HAL applies, recomputed here from the same standard.

        The C++ checks compare the code against numbers worked out from the
        formulas it implements, which cannot catch a formula that is wrong for
        every input - a swapped U and V, or the coefficients of another standard.
        This one reads the frame and the conversion the provider wrote, recomputes
        the conversion in floating point here, and compares pixel by pixel.
        """
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory) / "converted"
            self.run_host_check("pixels", extra_args=(str(base),))
            width, height = 64, 48
            frame = base.with_suffix(".yu12").read_bytes()
            converted = base.with_suffix(".rgba").read_bytes()
            self.assertEqual(len(frame), width * height * 3 // 2)
            self.assertEqual(len(converted), width * height * 4)

            luma = frame[:width * height]
            uPlane = frame[width * height:width * height + width * height // 4]
            vPlane = frame[width * height + width * height // 4:]

            def expected(y, u, v):
                # Limited range BT.601, the matrix every camera YUV buffer is in.
                c = (y - 16) * 1.164
                return (c + 1.596 * (v - 128), c - 0.391 * (u - 128) - 0.813 * (v - 128),
                        c + 2.018 * (u - 128))

            worst = 0
            spread = 0
            for row in range(height):
                for column in range(width):
                    y = luma[row * width + column]
                    u = uPlane[(row // 2) * (width // 2) + column // 2]
                    v = vPlane[(row // 2) * (width // 2) + column // 2]
                    wanted = [max(0, min(255, value)) for value in expected(y, u, v)]
                    index = (row * width + column) * 4
                    got = converted[index:index + 3]
                    self.assertEqual(converted[index + 3], 255, "alpha is opaque")
                    for channel, want in zip(got, wanted):
                        # The provider works in fixed point; a unit either way is
                        # rounding, anything more is a different formula.
                        worst = max(worst, abs(channel - want))
                    spread = max(spread, max(got) - min(got))
            self.assertLessEqual(worst, 2, f"largest channel difference was {worst}")
            self.assertGreater(spread, 150, "the frame should visit saturated colours")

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

            # The bridge's yuv420p is limited range, while JFIF JPEG is full
            # range. Without expansion, legal black/white become 16/235 instead
            # of 0/255 and every photograph has crushed contrast.
            range_path = output.with_name(output.name + ".range.jpg")
            range_image = Image.open(range_path)
            range_image.load()
            range_luma = range_image.convert("L")
            self.assertLess(range_luma.getpixel((2, 8)), 10, "limited black must reach JPEG black")
            self.assertGreater(range_luma.getpixel((13, 8)), 245,
                               "limited white must reach JPEG white")


if __name__ == "__main__":
    unittest.main()
