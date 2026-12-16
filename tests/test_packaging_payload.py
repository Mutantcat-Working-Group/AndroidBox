"""The guest payload a package carries, and what it must not carry.

The frozen client writes the in-guest provisioning payload into the seed ISO on
every launch, so anything that travels with it is unpacked inside the guest. The
camera provider's build directory is the one place where a checkout holds
gigabytes that belong to the machine that built it, and a packaging run there
would otherwise ship them.
"""

import tempfile
import unittest
from pathlib import Path

from scripts.runtime_payload import stage_guest_tree


class GuestPayloadTests(unittest.TestCase):
    def test_staging_drops_build_caches_and_keeps_the_provider(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "repo"
            build = root / "guest" / "camera-hal" / "build"
            (build / "obj").mkdir(parents=True)
            (root / "guest" / "camera-hal" / ".deps").mkdir(parents=True)
            (build / "obj" / "session.o").write_text("object")
            (root / "guest" / "camera-hal" / ".deps" / "ndk.zip").write_text("toolchain")
            provider = build / "android.hardware.camera.provider@2.4-external-service"
            provider.write_text("\\x7fELF")
            (root / "guest" / "provision.sh").write_text("#!/bin/bash")

            staged, destination = stage_guest_tree(root, Path(directory) / "staging")

            self.assertEqual(destination, "guest")
            names = {path.relative_to(staged).as_posix()
                     for path in Path(staged).rglob("*")}
            # The provider sits where the spec and provision.sh expect it, one
            # path below the staged guest tree.
            self.assertIn(f"camera-hal/build/{provider.name}", names,
                          "the provider binary is what provision.sh installs")
            self.assertIn("provision.sh", names)
            self.assertNotIn("camera-hal/.deps", names)
            self.assertNotIn("camera-hal/build/obj", names)

    def test_the_spec_bundles_the_staged_tree_not_the_checkout(self):
        spec = (Path(__file__).resolve().parent.parent / "packaging" / "desktop.spec").read_text(
            encoding="utf-8")
        self.assertIn("stage_guest_tree", spec,
                      "the checkout's guest tree carries the provider's build cache")
        # "guest" must not be shipped straight from the repository root.
        self.assertNotIn('("Makefile", "androidbox.py", "guest"', spec)


if __name__ == "__main__":
    unittest.main()
