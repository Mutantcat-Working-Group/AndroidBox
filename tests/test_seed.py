import io
import tarfile
import tempfile
import unittest
from pathlib import Path

from androidbox import seed


# Mirrors androidbox.bundled.CAMERA_HAL without importing the frozen lookup.
seed_camera_hal_name = "android.hardware.camera.provider@2.4-external-service"
AARCH64_ELF_HEADER = b"\x7fELF\x02\x01\x01" + b"\x00" * 9 + b"\x03\x00\xb7\x00"
X86_64_ELF_HEADER = b"\x7fELF\x02\x01\x01" + b"\x00" * 9 + b"\x03\x00\x3e\x00"


class SeedTests(unittest.TestCase):
    def make_camera_payload_root(self, directory, hal_header=AARCH64_ELF_HEADER):
        root = Path(directory) / "payload"
        for entry in seed.PAYLOAD_ENTRIES:
            path = root / entry
            if entry in ("Makefile", "androidbox.py"):
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("# payload fixture\n", encoding="utf-8")
            else:
                path.mkdir(parents=True, exist_ok=True)
        camera = root / "guest/camera-hal"
        (camera / "build").mkdir(parents=True)
        (camera / "build" / seed_camera_hal_name).write_bytes(hal_header)
        (camera / "deploy").mkdir(parents=True)
        for suffix in ("xml", "rc"):
            (camera / "deploy" / f"{seed_camera_hal_name}.{suffix}").write_text(
                "fixture\n", encoding="utf-8")
        for name in ("provision.sh", "camera-bridge.py", "camera-bridge.service",
                     "camera-vivid-format.sh", "camera-vivid-format.service"):
            (root / "guest" / name).write_text("fixture\n", encoding="utf-8")
        return root

    def test_seed_path_sits_next_to_the_guest_disk(self):
        self.assertEqual(
            seed.seed_path_for("/data/guests/androidbox-aarch64.qcow2"),
            Path("/data/guests/androidbox-aarch64-seed.iso"),
        )
        self.assertEqual(seed.seed_path_for("disk.raw").name, "disk-seed.iso")

    def test_write_seed_round_trip(self):
        with tempfile.TemporaryDirectory() as directory:
            disk = Path(directory) / "androidbox-x86_64.qcow2"
            disk.write_bytes(b"QFI\xfb")
            path = seed.write_seed(seed.seed_path_for(disk), "x86_64")
            label, files = seed.read_iso(path)
            self.assertEqual(label, seed.SEED_LABEL)
            self.assertEqual(set(files), {"META-DATA", "USER-DATA",
                                         "NETWORK-CONFIG",
                                         seed.PAYLOAD_ARCHIVE.upper(),
                                         seed.VERSION_FILE.upper()})
            # The version line also carries a payload fingerprint, so two
            # builds that share a version number are still told apart.
            stamp = seed.seed_version(path)
            self.assertTrue(stamp.startswith(f"{seed.__version__}-"), stamp)
            self.assertEqual(seed.seed_matches(path, "x86_64"), True)
            # The instance-id carries the seed version so cloud-init re-runs
            # its per-instance modules whenever the seed changes.
            self.assertIn(f"instance-id: androidbox-x86_64-{stamp}",
                          files["META-DATA"].decode("utf-8"))
            user_data = files["USER-DATA"].decode("utf-8")
            self.assertIn("#cloud-config", user_data)
            self.assertIn("--autologin ubuntu", user_data)
            network = files["NETWORK-CONFIG"].decode("utf-8")
            self.assertIn("dhcp4: true", network)
            self.assertIn("name: e*", network)
            self.assertTrue(files[seed.PAYLOAD_ARCHIVE.upper()])

    def test_network_config_matches_every_virtio_ethernet_card(self):
        network = seed.network_config()
        self.assertIn("version: 2", network)
        self.assertIn("ethernets:", network)
        self.assertIn("match:", network)
        self.assertIn("name: e*", network)
        self.assertIn("dhcp4: true", network)
        self.assertIn("dhcp6: false", network)

    def test_network_config_never_blocks_boot_on_a_missing_lease(self):
        # Without optional: true, systemd-networkd-wait-online has no timeout to
        # fall back on and every boot sat at "Job .../start running" for minutes.
        network = seed.network_config()
        self.assertIn("optional: true", network)
        self.assertNotIn("critical: true", network)

    def test_network_config_carries_a_nameserver_for_the_android_container(self):
        # The Android container resolves names through this host, so a lease with
        # no DNS server leaves it with ERR_NAME_NOT_RESOLVED in every app.
        network = seed.network_config()
        self.assertIn("nameservers:", network)
        self.assertIn("10.0.2.3", network)  # QEMU user-mode resolver
        self.assertIn("use-dns: false", network)  # ignore a lease without one

    def test_write_seed_changes_instance_id_with_version(self):
        with tempfile.TemporaryDirectory() as directory:
            disk = Path(directory) / "androidbox-aarch64.qcow2"
            disk.write_bytes(b"QFI\xfb")
            path = seed.seed_path_for(disk)
            seed.write_seed(path, "aarch64")
            label, files = seed.read_iso(path)
            first = files["META-DATA"].decode("utf-8")
            self.assertIn(f"instance-id: androidbox-aarch64-{seed.__version__}", first)
            seed.write_seed(path, "aarch64", version="1.0.1")
            _, files = seed.read_iso(path)
            self.assertIn("instance-id: androidbox-aarch64-1.0.1",
                          files["META-DATA"].decode("utf-8"))

    def test_payload_archive_contains_the_provisioner(self):
        with tempfile.TemporaryDirectory() as directory:
            archive = seed.write_payload_archive(Path(directory) / seed.PAYLOAD_ARCHIVE)
            with archive.open("rb") as stream, tarfile.open(fileobj=stream, mode="r:gz") as tar:
                members = {member.name: member for member in tar.getmembers()}
        self.assertIn("androidbox/guest/provision.sh", members)
        self.assertIn("androidbox/guest/net-portal.py", members)
        self.assertIn("androidbox/guest/net-portal.service", members)
        self.assertIn("androidbox/Makefile", members)
        self.assertIn("androidbox/androidbox.py", members)
        self.assertTrue(members["androidbox/Makefile"].isfile())
        self.assertTrue(members["androidbox/androidbox.py"].isfile())
        self.assertIn("androidbox/guest/vendor/libglibutil/Makefile", members)
        self.assertIn("androidbox/guest/vendor/libgbinder/Makefile", members)
        self.assertIn("androidbox/guest/vendor/python-gbinder/setup.py", members)
        self.assertTrue(any(name.startswith("androidbox/tools/") for name in members))

    def test_payload_archive_leaves_the_hal_build_cache_behind(self):
        """The provider's NDK cache is the builder's, not the guest's.

        A machine that built the provider has guest/camera-hal/.deps next to it -
        gigabytes of downloaded toolchain - and the object files under build/.
        The seed ISO carries the payload into the guest on first boot, so shipping
        them means unpacking two gigabytes that nothing in the guest reads. The
        provider binary itself has to survive: provision.sh installs it.

        The tree is built here rather than read from this checkout, because a
        checkout that has never built the provider - which is every CI run of the
        unit tests - has no build directory to assert about, and a check that only
        passes on the machine that wrote the code checks nothing.
        """
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "payload"
            build = root / "guest" / "camera-hal" / "build"
            provider = build / seed_camera_hal_name
            provider.parent.mkdir(parents=True)
            provider.write_bytes(b"\x7fELF")
            (build / "obj" / "gen").mkdir(parents=True)
            (build / "obj" / "gen" / "jpeg.o").write_bytes(b"o")
            toolchain = root / "guest" / "camera-hal" / ".deps" / "ndk" / "toolchain.tar"
            toolchain.parent.mkdir(parents=True)
            toolchain.write_bytes(b"t")
            source = root / "guest" / "camera-hal" / "src" / "jpeg.cpp"
            source.parent.mkdir(parents=True)
            source.write_bytes(b"//")
            (root / "guest" / "provision.sh").write_bytes(b"#!/bin/sh\n")
            cached = root / "guest" / "__pycache__" / "seed.cpython-312.pyc"
            cached.parent.mkdir(parents=True)
            cached.write_bytes(b"c")
            for entry in seed.PAYLOAD_ENTRIES:
                if not (root / entry).exists():
                    (root / entry).mkdir()
            archive = seed.write_payload_archive(Path(directory) / seed.PAYLOAD_ARCHIVE, root=root)
            with archive.open("rb") as stream, tarfile.open(fileobj=stream, mode="r:gz") as tar:
                names = tar.getnames()
        self.assertFalse([name for name in names if ".deps" in name],
                         "the NDK cache belongs to the build, not to the guest")
        self.assertFalse([name for name in names if "/build/obj" in name],
                         "object files belong to the build, not to the guest")
        self.assertFalse([name for name in names if "__pycache__" in name])
        hal = [name for name in names if name.endswith(seed_camera_hal_name)]
        self.assertEqual(len(hal), 1, f"the provider binary must travel: {hal}")
        self.assertIn(f"{seed.PAYLOAD_DIRECTORY}/guest/camera-hal/src/jpeg.cpp", names,
                      "the provider's sources still travel, since provision.sh builds nothing")

    def test_verify_camera_seed_accepts_the_complete_aarch64_payload(self):
        with tempfile.TemporaryDirectory() as directory:
            root = self.make_camera_payload_root(directory)
            described = seed.verify_camera_seed(root=root)
        self.assertEqual(described["label"], seed.SEED_LABEL)
        self.assertTrue(described["stamp"].startswith(f"{seed.__version__}-"))
        self.assertEqual(described["camera_hal"]["bytes"], len(AARCH64_ELF_HEADER))
        self.assertEqual(described["entries"], len(seed.CAMERA_PAYLOAD_ENTRIES))

    def test_verify_camera_seed_rejects_a_missing_provider(self):
        with tempfile.TemporaryDirectory() as directory:
            root = self.make_camera_payload_root(directory)
            (root / "guest/camera-hal/build" / seed_camera_hal_name).unlink()
            with self.assertRaisesRegex(ValueError, "camera payload is missing"):
                seed.verify_camera_seed(root=root)

    def test_verify_camera_seed_rejects_a_top_level_file_stored_as_a_directory(self):
        # PyInstaller datas destinations are directories. Sending the root
        # Makefile to the "Makefile" destination produced Makefile/Makefile,
        # which the guest reaches as a Makefile directory and `make` rejects.
        with tempfile.TemporaryDirectory() as directory:
            root = self.make_camera_payload_root(directory)
            makefile = root / "Makefile"
            makefile.unlink()
            makefile.mkdir()
            (makefile / "Makefile").write_text("# nested fixture\n", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "wrong layout.*not a file"):
                seed.verify_camera_seed(root=root)

    def test_frozen_self_test_verifies_the_camera_seed_payload(self):
        source = (Path(__file__).resolve().parent.parent / "androidbox/selftest.py").read_text(
            encoding="utf-8")
        self.assertIn("verify_camera_seed()", source)
        self.assertIn('"camera_seed": camera_seed', source)

    def test_verify_camera_seed_rejects_a_64bit_x86_provider(self):
        with tempfile.TemporaryDirectory() as directory:
            root = self.make_camera_payload_root(directory, X86_64_ELF_HEADER)
            with self.assertRaisesRegex(ValueError, "AArch64"):
                seed.verify_camera_seed(root=root)

    def test_write_payload_archive_is_deterministic(self):
        with tempfile.TemporaryDirectory() as directory:
            first = seed.write_payload_archive(Path(directory) / "a.tar.gz")
            second = seed.write_payload_archive(Path(directory) / "b.tar.gz")
            self.assertEqual(first.read_bytes(), second.read_bytes())

    def test_ensure_seed_is_idempotent_and_refreshes_on_new_version(self):
        with tempfile.TemporaryDirectory() as directory:
            disk = Path(directory) / "androidbox-aarch64.qcow2"
            disk.write_bytes(b"QFI\xfb")
            path = seed.seed_path_for(disk)
            first = seed.ensure_seed(path, "aarch64")
            second = seed.ensure_seed(path, "aarch64")
            self.assertEqual(first, second)
            seed.write_seed(path, "aarch64", version="1.0.0")
            self.assertTrue(seed.seed_version(path).startswith("1.0.0-"))
            refreshed = seed.ensure_seed(path, "aarch64")
            self.assertTrue(seed.seed_version(refreshed).startswith(f"{seed.__version__}-"))

    def test_ensure_seed_refreshes_a_same_version_seed_with_a_different_payload(self):
        # This is the failure that shipped: an installer and a guest disk could
        # carry the same version number while the payload differed - one had
        # the camera provider, the other did not - and the seed was trusted as
        # current, so the provider never reached the guest.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "payload"
            (root / "guest").mkdir(parents=True)
            (root / "Makefile").write_text("all:\n", encoding="utf-8")
            for entry in ("androidbox.py", "androidbox", "data", "tools",
                          "dbus", "systemd"):
                (root / entry).mkdir()
            (root / "guest" / "provision.sh").write_text("echo old\n", encoding="utf-8")

            path = Path(directory) / "androidbox-aarch64-seed.iso"
            seed.write_seed(path, "aarch64", root=root)
            self.assertTrue(seed.seed_matches(path, "aarch64", root=root))
            _, first_files = seed.read_iso(path)
            first_stamp = seed.seed_version(path)
            first_user_data = first_files["USER-DATA"].decode("utf-8")
            self.assertIn(f'marker="$state/.provisioned-{first_stamp}"', first_user_data)
            self.assertIn(
                f"ConditionPathExists=!/var/lib/androidbox/.provisioned-{first_stamp}",
                first_user_data,
                "the systemd gate must use the payload stamp, not only the app version",
            )

            # Same application version, different payload.
            (root / "guest" / "provision.sh").write_text("echo new\n", encoding="utf-8")
            self.assertFalse(seed.seed_matches(path, "aarch64", root=root))

            refreshed = seed.ensure_seed(path, "aarch64", root=root)
            self.assertTrue(seed.seed_matches(refreshed, "aarch64", root=root))
            _, second_files = seed.read_iso(refreshed)
            second_stamp = seed.seed_version(refreshed)
            second_user_data = second_files["USER-DATA"].decode("utf-8")
            self.assertNotEqual(first_stamp, second_stamp)
            self.assertIn(f'marker="$state/.provisioned-{second_stamp}"', second_user_data)
            self.assertIn(
                f"ConditionPathExists=!/var/lib/androidbox/.provisioned-{second_stamp}",
                second_user_data,
            )
            self.assertNotIn(first_stamp, second_user_data)

    def test_payload_follows_symlinked_entries_instead_of_storing_the_link(self):
        # The frozen macOS bundle keeps the payload in Contents/Resources and
        # leaves a symlink to it in _MEIPASS, which is what payload_root()
        # returns. Storing that link makes the guest unpack the link first and
        # then fail every file beneath it, so first boot never provisions.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "frameworks"
            payload = Path(directory) / "resources"
            root.mkdir()
            (payload / "guest").mkdir(parents=True)
            # Bytes, not text: a text write turns the newline into CRLF on
            # Windows and the assertion below would compare against that.
            (payload / "Makefile").write_bytes(b"all:\n")
            (payload / "guest" / "provision.sh").write_bytes(b"echo hi\n")
            for entry in ("androidbox.py", "androidbox", "data", "tools", "dbus", "systemd"):
                (payload / entry).mkdir()
            for entry in seed.PAYLOAD_ENTRIES:
                (root / entry).symlink_to(payload / entry)

            archive = seed.write_payload_archive(Path(directory) / seed.PAYLOAD_ARCHIVE, root=root)
            with archive.open("rb") as stream, tarfile.open(fileobj=stream, mode="r:gz") as tar:
                members = {member.name: member for member in tar.getmembers()}
                extracted = tar.extractfile("androidbox/Makefile").read()

        self.assertFalse(members["androidbox/Makefile"].issym())
        self.assertFalse(members["androidbox/guest"].issym())
        self.assertIn("androidbox/guest/provision.sh", members)
        self.assertEqual(extracted, b"all:\n")

    def test_read_iso_rejects_garbage(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "bad.iso"
            path.write_bytes(b"\0" * 2048)
            with self.assertRaises(ValueError):
                seed.read_iso(path)
            self.assertIsNone(seed.seed_version(path))

    def test_user_data_documents_the_default_password(self):
        user_data = seed.user_data()
        self.assertIn("name: ubuntu", user_data)
        self.assertIn(f"password: {seed.DEFAULT_PASSWORD}", user_data)
        self.assertIn(f"echo 'ubuntu:{seed.DEFAULT_PASSWORD}' | chpasswd", user_data)

    def test_indent_keeps_block_scalar_line_structure(self):
        self.assertEqual(seed._indent("line one\n\n  indented\nline four", 6),
                         "      line one\n\n        indented\n      line four")

    def test_user_data_firstboot_script_survives_parsing(self):
        # Reproduce cloud-init's literal-block rules without importing a YAML
        # parser: every content line carries the indent, blank lines are blank.
        lines = self.user_data_lines()
        self.assertEqual(self.content_of(lines, "/usr/local/bin/androidbox-firstboot"),
                         seed.firstboot_script())
        runcmd = self.runcmd_items(lines)
        self.assertEqual(runcmd, ["[ systemctl, daemon-reload ]",
                                  "[ systemctl, restart, getty@tty1.service ]",
                                  "[ systemctl, enable, --now, androidbox-firstboot.service ]"])
        unit = self.content_of(lines, "/etc/systemd/system/androidbox-firstboot.service")
        self.assertIn("ConditionPathExists=!/var/lib/androidbox/.provisioned-", unit)
        # A bare marker would freeze an old first-boot result on disks that
        # already booted, so the version has to reach the unit condition.
        self.assertNotIn("ConditionPathExists=!/var/lib/androidbox/.provisioned\n", unit)
        self.assertIn("ExecStart=/usr/local/bin/androidbox-firstboot", unit)
        self.assertIn("WantedBy=multi-user.target", unit)

    @staticmethod
    def content_of(lines, path):
        entry = next(i for i, line in enumerate(lines)
                     if line == f"  - path: {path}")
        scalar = next(i for i in range(entry, len(lines))
                      if lines[i].strip() == "content: |")
        block = []
        for line in lines[scalar + 1:]:
            if line.strip() and not line.startswith(" " * 6):
                break
            block.append(line[6:] if line else "")
        # Clip chomping: the final line break survives, trailing empty lines
        # are not part of the scalar.
        while block and not block[-1]:
            block.pop()
        return "\n".join(block) + "\n"

    @staticmethod
    def user_data_lines():
        return seed.user_data().splitlines()

    @staticmethod
    def runcmd_items(lines):
        items = []
        for line in lines[lines.index("runcmd:") + 1:]:
            if line.strip() and not line.startswith("  "):
                break
            if line.startswith("  - "):
                items.append(line[4:].strip())
        return items


if __name__ == "__main__":
    unittest.main()
