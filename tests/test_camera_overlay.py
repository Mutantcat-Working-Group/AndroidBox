import importlib.util
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest.mock import patch


ROOT = Path(__file__).resolve().parent.parent
IMAGES_HELPER = ROOT / "tools" / "helpers" / "images.py"
CAMERA_PROVIDER = "android.hardware.camera.provider@2.4-external-service"


class CameraOverlayMountTests(unittest.TestCase):
    def load_images(self, root, mount_overlays):
        """Load the real mount helper without importing the host DBus stack."""
        calls = []
        config = types.ModuleType("tools.config")
        config.load = lambda args: {"androidbox": {"mount_overlays": mount_overlays}}
        config.save = lambda args, cfg: None
        config.defaults = {
            "rootfs": str(root / "rootfs"),
            "overlay": str(root / "overlay"),
            "overlay_rw": str(root / "overlay_rw"),
            "overlay_work": str(root / "overlay_work"),
        }
        helpers = types.ModuleType("tools.helpers")
        helpers.mount = types.SimpleNamespace(
            mount=lambda *args, **kwargs: calls.append(("mount", args, kwargs)),
            mount_overlay=lambda *args, **kwargs: calls.append(("mount_overlay", args, kwargs)),
            ismount=lambda path: False,
            bind=lambda *args, **kwargs: calls.append(("bind", args, kwargs)),
            bind_file=lambda *args, **kwargs: calls.append(("bind_file", args, kwargs)),
        )
        tools = types.ModuleType("tools")
        tools.__path__ = []
        tools.config = config
        tools.helpers = helpers
        with patch.dict(sys.modules, {"tools": tools, "tools.config": config,
                                      "tools.helpers": helpers}):
            spec = importlib.util.spec_from_file_location("images_under_test", IMAGES_HELPER)
            module = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(module)
        module.make_prop = lambda *args, **kwargs: None
        return module, calls

    def test_vendor_camera_overlay_mounts_when_global_overlays_are_disabled(self):
        # A failed system-overlay mount persists mount_overlays=False. The
        # camera provider still lives in the vendor overlay, so skipping that
        # overlay silently hides the provider from Android.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            provider = root / "overlay" / "vendor" / "bin" / "hw" / CAMERA_PROVIDER
            provider.parent.mkdir(parents=True)
            provider.write_bytes(b"\x7fELF")
            module, calls = self.load_images(root, "False")
            args = types.SimpleNamespace(work=str(root))

            module.mount_rootfs(args, str(root / "images"), {})

        def call_contains(call, text):
            values = (*call[1], *call[2].values())
            return any(text in str(value) for value in values)

        vendor_overlays = [
            call for call in calls
            if call[0] == "mount_overlay" and call_contains(call, "overlay/vendor")
        ]
        self.assertEqual(len(vendor_overlays), 1,
                         "the installed camera provider overlay must reach the vendor mount")
        system_overlays = [
            call for call in calls
            if call[0] == "mount_overlay" and call_contains(call, "overlay_rw/system")
        ]
        self.assertEqual(system_overlays, [],
                         "a disabled system overlay must stay disabled")

    def test_vendor_overlay_stays_disabled_without_a_camera_provider(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            module, calls = self.load_images(root, "False")
            args = types.SimpleNamespace(work=str(root))

            module.mount_rootfs(args, str(root / "images"), {})

        self.assertFalse([call for call in calls if call[0] == "mount_overlay"],
                         "no camera overlay means the persisted global flag still wins")

    def test_camera_overlay_failure_is_reported_as_a_camera_error(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            provider = root / "overlay" / "vendor" / "bin" / "hw" / CAMERA_PROVIDER
            provider.parent.mkdir(parents=True)
            provider.write_bytes(b"\x7fELF")
            module, calls = self.load_images(root, "False")

            def fail_overlay(*args, **kwargs):
                raise RuntimeError("overlay unsupported")

            module.helpers.mount.mount_overlay = fail_overlay
            args = types.SimpleNamespace(work=str(root))
            with self.assertRaisesRegex(RuntimeError, "camera provider vendor overlay"):
                module.mount_rootfs(args, str(root / "images"), {})


if __name__ == "__main__":
    unittest.main()
