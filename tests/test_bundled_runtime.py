from pathlib import Path
import json
import platform
import tempfile
import unittest
from unittest.mock import patch

from androidbox import bundled
from androidbox.runtime import VMConfig, build_command, executable, normalize_arch
from androidbox.adb import executable as adb_executable


AARCH64_ELF_HEADER = b"\x7fELF\x02\x01\x01" + b"\x00" * 9 + b"\x03\x00\xb7\x00"
X86_64_ELF_HEADER = b"\x7fELF\x02\x01\x01" + b"\x00" * 9 + b"\x03\x00\x3e\x00"


class BundledRuntimeTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.patch = patch("sys._MEIPASS", str(self.root), create=True)
        self.patch.start()
        self.addCleanup(self.patch.stop)
        self.frozen = patch("sys.frozen", True, create=True)
        self.frozen.start()
        self.addCleanup(self.frozen.stop)
        self.binary = self.root / "runtime/bin/qemu-system-aarch64"
        self.binary.parent.mkdir(parents=True)
        self.binary.touch()
        self.binary.chmod(0o755)
        self.firmware = self.root / "runtime/share/qemu/edk2-aarch64-code.fd"
        self.firmware.parent.mkdir(parents=True)
        self.firmware.touch()
        self.disk = self.root / "test.raw"
        self.disk.touch()

    def test_bundled_qemu_precedes_path(self):
        with patch("androidbox.runtime.platform.system", return_value="Darwin"):
            self.assertEqual(executable(VMConfig(arch="aarch64")), str(self.binary))

    def test_bundled_adb_precedes_path(self):
        adb = self.binary.parent / "adb"
        adb.touch()
        with patch("androidbox.bundled.platform.system", return_value="Darwin"), \
                patch("androidbox.adb.shutil.which", return_value="/system/adb"):
            self.assertEqual(adb_executable(), str(adb))

    def test_adb_falls_back_to_system(self):
        with patch("androidbox.adb.shutil.which", return_value="/system/adb"):
            self.assertEqual(adb_executable(), "/system/adb")

    def test_explicit_binary_still_wins(self):
        with patch("androidbox.runtime.shutil.which", return_value="/custom/qemu"):
            self.assertEqual(executable(VMConfig(qemu="/custom/qemu")), "/custom/qemu")

    def test_bundled_arm_firmware_and_data_are_automatic(self):
        config = VMConfig(disk=str(self.disk), arch="aarch64", disk_format="raw")
        command = build_command(config, str(self.binary), "tcg", 5900, 5901, 5902)
        self.assertEqual(command[command.index("-bios") + 1], str(self.firmware.resolve()))
        self.assertEqual(command[command.index("-L") + 1], str(self.firmware.parent))
        self.assertEqual(config.firmware, "")

    def test_external_qemu_does_not_inherit_bundled_data(self):
        config = VMConfig(disk=str(self.disk), firmware=str(self.firmware))
        command = build_command(config, "/custom/qemu", "tcg", 5900, 5901, 5902)
        self.assertNotIn("-L", command)

    def test_bundled_guest_images_are_attached_read_only(self):
        images = self.root / "runtime/images/aarch64/androidbox-images.raw"
        images.parent.mkdir(parents=True)
        images.write_bytes(b"\x00" * 1024)
        self.assertEqual(bundled.images_disk("aarch64"), str(images))
        # A guest of another architecture never sees the foreign image disk.
        self.assertIsNone(bundled.images_disk("x86_64"))
        config = VMConfig(disk=str(self.disk), arch="aarch64", disk_format="raw")
        command = build_command(config, str(self.binary), "tcg", 5900, 5901, 5902)
        marker = "virtio-blk-pci,drive=androidbox-images,bootindex=2"
        self.assertIn(marker, command)
        device = command.index(marker)
        self.assertEqual(command[device - 3], "-blockdev")
        self.assertEqual(command[device - 1], "-device")
        blockdev = json.loads(command[device - 2])
        self.assertIs(blockdev["read-only"], True)
        self.assertEqual(blockdev["file"]["filename"], str(images.resolve()))

    def write_camera_hal(self, header):
        path = self.root / "guest/camera-hal/build" / bundled.CAMERA_HAL
        path.parent.mkdir(parents=True)
        path.write_bytes(header)
        return path

    def test_verify_camera_hal_accepts_aarch64(self):
        path = self.write_camera_hal(AARCH64_ELF_HEADER)
        described = bundled.verify_camera_hal()
        self.assertEqual(described["path"], str(path))
        self.assertEqual(described["bytes"], len(AARCH64_ELF_HEADER))

    def test_verify_camera_hal_rejects_a_64bit_x86_provider(self):
        self.write_camera_hal(X86_64_ELF_HEADER)
        with self.assertRaisesRegex(ValueError, "AArch64"):
            bundled.verify_camera_hal()

    def test_verify_images_requires_the_bundled_disk(self):
        with self.assertRaisesRegex(ValueError, "Missing bundled Android image disk"):
            bundled.verify_images()

    def test_verify_images_describes_the_bundled_disk(self):
        arch = normalize_arch(platform.machine())
        images = self.root / "runtime/images" / arch / bundled.IMAGES_DISK
        images.parent.mkdir(parents=True)
        images.write_bytes(b"\x00" * 2048)
        described = bundled.verify_images()
        self.assertEqual(described["arch"], arch)
        self.assertEqual(described["path"], str(images))
        self.assertEqual(described["bytes"], 2048)

    def package_images(self, arch, content):
        """Compress a guest image the way the Windows installer ships one."""
        from androidbox import imagesstore

        directory = self.root / "runtime/images" / arch
        directory.mkdir(parents=True, exist_ok=True)
        source = self.root / f"{arch}-source.raw"
        source.write_bytes(content)
        package = directory / bundled.IMAGES_PACKAGE
        package.touch()
        return imagesstore.append(package, source)

    def test_a_packaged_image_disk_is_expanded_on_first_use(self):
        package = self.package_images("aarch64", b"\x11" * 4096)
        disk = Path(bundled.images_disk("aarch64"))
        self.assertEqual(disk.name, bundled.IMAGES_DISK)
        self.assertEqual(disk.read_bytes(), b"\x11" * 4096)
        # The expanded disk replaces the package it came from.
        self.assertFalse(package.exists())

    def test_an_expanded_image_disk_is_never_expanded_again(self):
        directory = self.root / "runtime/images/aarch64"
        directory.mkdir(parents=True)
        disk = directory / bundled.IMAGES_DISK
        disk.write_bytes(b"already expanded")
        package = directory / bundled.IMAGES_PACKAGE
        package.write_bytes(b"not a package")
        self.assertEqual(Path(bundled.images_disk("aarch64")), disk)
        # A package is only consumed when the disk beside it is missing.
        self.assertTrue(package.exists())

    def test_an_architecture_without_any_image_disk(self):
        directory = self.root / "runtime/images/aarch64"
        directory.mkdir(parents=True)
        self.assertIsNone(bundled.images_disk("aarch64"))
        self.assertIsNone(bundled.materialize_images_disk(directory))

    def test_verify_images_expands_a_packaged_disk(self):
        arch = normalize_arch(platform.machine())
        self.package_images(arch, b"\x22" * 2048)
        described = bundled.verify_images()
        self.assertEqual(described["arch"], arch)
        self.assertEqual(described["bytes"], 2048)
        self.assertEqual(Path(described["path"]).name, bundled.IMAGES_DISK)

    def test_a_broken_package_is_reported_instead_of_halving_a_disk(self):
        directory = self.root / "runtime/images/aarch64"
        directory.mkdir(parents=True)
        package = directory / bundled.IMAGES_PACKAGE
        package.write_bytes(b"ANDBOX01" + b"\x00" * 64)
        with self.assertRaises(Exception):
            bundled.materialize_images_disk(directory)
        self.assertFalse((directory / bundled.IMAGES_DISK).exists())
        self.assertFalse((directory / f"{bundled.IMAGES_DISK}.part").exists())
        # A failure leaves the package for another attempt.
        self.assertTrue(package.exists())

    def test_verify_images_ready_does_not_expand_a_packaged_disk(self):
        arch = normalize_arch(platform.machine())
        package = self.package_images(arch, b"\x33" * 4096)
        with patch.object(bundled, "MINIMUM_IMAGE_BYTES", 1024):
            described = bundled.verify_images_ready()
        self.assertEqual(described["arch"], arch)
        self.assertTrue(described["packaged"])
        self.assertEqual(described["path"], str(package))
        self.assertEqual(described["image_bytes"], 4096)
        # The self-test runs under a short timeout and must not expand the disk.
        self.assertTrue(package.exists())
        directory = self.root / "runtime/images" / arch
        self.assertFalse((directory / bundled.IMAGES_DISK).exists())
        self.assertFalse((directory / f"{bundled.IMAGES_DISK}.part").exists())

    def test_verify_images_ready_rejects_a_truncated_package(self):
        arch = normalize_arch(platform.machine())
        self.package_images(arch, b"\x44" * 4096)
        with patch.object(bundled, "MINIMUM_IMAGE_BYTES", 1 << 20):
            with self.assertRaisesRegex(ValueError, "truncated"):
                bundled.verify_images_ready()
        directory = self.root / "runtime/images" / arch
        self.assertFalse((directory / bundled.IMAGES_DISK).exists())

    def test_verify_images_ready_rejects_an_unreadable_package(self):
        arch = normalize_arch(platform.machine())
        directory = self.root / "runtime/images" / arch
        directory.mkdir(parents=True)
        (directory / bundled.IMAGES_PACKAGE).write_bytes(b"ANDBOX01" + b"\x00" * 64)
        with self.assertRaisesRegex(ValueError, "no readable disk trailer"):
            bundled.verify_images_ready()
        # Reading the trailer must never leave a partial disk behind.
        self.assertFalse((directory / bundled.IMAGES_DISK).exists())

    def test_verify_images_ready_reports_an_expanded_disk(self):
        arch = normalize_arch(platform.machine())
        images = self.root / "runtime/images" / arch / bundled.IMAGES_DISK
        images.parent.mkdir(parents=True)
        images.write_bytes(b"\x00" * 2048)
        described = bundled.verify_images_ready()
        self.assertEqual(described["path"], str(images))
        self.assertEqual(described["bytes"], 2048)
        self.assertNotIn("packaged", described)

    def test_verify_images_ready_requires_the_bundled_disk(self):
        with self.assertRaisesRegex(ValueError, "Missing bundled Android image disk"):
            bundled.verify_images_ready()

    def test_source_checkout_does_not_use_meipass(self):
        with patch("sys.frozen", False), patch("androidbox.runtime.shutil.which", return_value="/system/qemu"):
            self.assertEqual(executable(VMConfig()), "/system/qemu")
