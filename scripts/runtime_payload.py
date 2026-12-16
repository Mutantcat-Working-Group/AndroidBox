"""Collect a native QEMU prefix for PyInstaller dependency analysis."""

import os
from pathlib import Path
import platform
import shutil

from androidbox.bundled import IMAGES_DISK


def _qemu_license(prefix, windows=False):
    candidates = [prefix / name for name in ("COPYING", "COPYING.txt", "LICENSE", "LICENSE.txt")]
    for path in candidates:
        if path.is_file():
            return path
    # Debian/Ubuntu install the license as share/doc/<package>/copyright.
    docs = prefix / "share" / "doc"
    if docs.is_dir():
        for path in sorted(docs.rglob("copyright")):
            if path.is_file() and "qemu" in path.parent.name.lower():
                return path
    if windows:
        for pattern in ("COPYING*", "LICENSE*"):
            for path in sorted(prefix.rglob(pattern)):
                if path.is_file():
                    return path
    raise ValueError("QEMU prefix must include a COPYING, LICENSE or share/doc/<qemu>/copyright file")


def _qemu_data(prefix, windows):
    if not windows:
        return prefix / "share/qemu"
    for candidate in (prefix / "share/qemu", prefix / "share"):
        if candidate.is_dir():
            return candidate
    raise ValueError("QEMU prefix must contain a share or share/qemu data directory")


def collect_qemu(prefix, arch, system=None):
    prefix = Path(prefix).resolve(strict=True)
    if arch not in {"x86_64", "aarch64"}:
        raise ValueError(f"Unsupported QEMU architecture: {arch}")
    windows = (system or platform.system()) == "Windows"
    executable = prefix / f"qemu-system-{arch}.exe" if windows else prefix / "bin" / f"qemu-system-{arch}"
    data = _qemu_data(prefix, windows)
    license_file = _qemu_license(prefix, windows)
    if not executable.is_file() or not data.is_dir():
        raise ValueError("QEMU prefix must contain the qemu-system-ARCH executable and share/qemu data")
    extra = []
    if arch == "aarch64":
        firmware = _arm_firmware(prefix, data)
        if firmware is None:
            raise ValueError("QEMU ARM64 payload is missing its UEFI firmware")
        # Distros ship the AArch64 UEFI firmware under several names and
        # locations; stage it into runtime/share/qemu under its own basename so
        # the client can find it next to the bundled QEMU data.
        if firmware.parent != data:
            extra.append((str(firmware), "runtime/share/qemu"))
    binaries = [(str(executable), "runtime/bin")]
    if windows:
        binaries += [(str(path), "runtime/bin") for path in sorted(prefix.glob("*.dll"))]
    files = [(str(data), "runtime/share/qemu"), (str(license_file), "licenses/qemu"), *extra]
    for name in ("COPYING.LIB", "LICENSE"):
        if (prefix / name).is_file():
            files.append((str(prefix / name), "licenses/qemu"))
    return binaries, files


def _arm_firmware(prefix, data):
    for candidate in (data / "edk2-aarch64-code.fd",
                      prefix / "share/AAVMF/AAVMF_CODE.fd",
                      prefix / "share/edk2/aarch64/QEMU_EFI.fd",
                      prefix / "share/qemu-efi-aarch64/QEMU_EFI.fd"):
        if candidate.is_file():
            return candidate
    return None


def collect_adb(directory, system=None):
    directory = Path(directory).resolve(strict=True)
    windows = (system or platform.system()) == "Windows"
    names = ["adb.exe", "AdbWinApi.dll", "AdbWinUsbApi.dll"] if windows else ["adb"]
    for name in [*names, "NOTICE.txt"]:
        if not (directory / name).is_file():
            raise ValueError(f"ADB payload is missing {name}")
    binaries = [(str(directory / name), "runtime/bin") for name in names]
    data = [(str(directory / "NOTICE.txt"), "licenses/adb")]
    if (directory / "source.properties").is_file():
        data.append((str(directory / "source.properties"), "licenses/adb"))
    libraries = directory / "lib"
    if libraries.is_dir():
        # A distribution ADB needs its shared libraries beside it, and the
        # staged binary carries an $ORIGIN/lib runpath so it finds them there.
        data.append((str(libraries), "runtime/lib"))
    return binaries, data


def stage_guest_tree(root, staging):
    """Copy the in-guest payload without the caches of whoever built it.

    The guest tree carries provision.sh, the vendored binder sources and the
    camera provider binary. It can also carry the provider's NDK download cache
    and its object files, which belong to the machine that built it: a packaging
    run on a machine where the provider was built would otherwise ship gigabytes
    of toolchain the guest never reads, and the seed ISO built from that payload
    would spend minutes unpacking it on first boot.
    """
    source = Path(root) / "guest"
    staged = Path(staging) / "guest"

    def ignored(directory, names):
        skipped = set()
        for name in names:
            if name in {"__pycache__", ".deps"}:
                skipped.add(name)
            elif name in {"obj", "gen"} and Path(directory).name == "build":
                skipped.add(name)
        return skipped

    if staged.exists():
        shutil.rmtree(staged)
    shutil.copytree(source, staged, ignore=ignored, symlinks=True)
    return str(staged), "guest"


def stage_images_disk(images_raw, arch, staging):
    """Return the (source, destination) pair that ships the guest image disk.

    PyInstaller keeps only the basename of a data source and appends it to the
    destination directory, so the disk has to sit under its canonical name
    before the analysis sees it: pointing straight at the downloaded artifact
    nests ``androidbox-images.raw`` as a directory below ``runtime/images`` and
    the frozen client then finds no disk to attach to the guest.
    """
    source = Path(images_raw).resolve(strict=True)
    if arch not in {"x86_64", "aarch64"}:
        raise ValueError(f"Unsupported guest image architecture: {arch}")
    staged = Path(staging) / arch / IMAGES_DISK
    staged.parent.mkdir(parents=True, exist_ok=True)
    staged.unlink(missing_ok=True)
    try:
        os.link(source, staged)
    except OSError:
        # A hard link cannot cross filesystems and Windows blocks them for
        # unprivileged callers; the copy is the same bytes and always works.
        shutil.copyfile(source, staged)
    return str(staged), f"runtime/images/{arch}"
