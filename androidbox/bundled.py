"""Locate runtime payloads within a frozen application, never the working directory."""

from pathlib import Path
import platform
import sys
import threading


def runtime_root():
    if getattr(sys, "frozen", False) and hasattr(sys, "_MEIPASS"):
        return Path(sys._MEIPASS) / "runtime"
    return None


def binary(name):
    root = runtime_root()
    if root is not None:
        suffix = ".exe" if platform.system() == "Windows" else ""
        path = root / "bin" / (name + suffix)
        if path.is_file():
            return str(path)
    return None


IMAGES_DISK = "androidbox-images.raw"
IMAGES_PACKAGE = "androidbox-images.pkg"
MINIMUM_IMAGE_BYTES = 64 << 20

_materialize_lock = threading.Lock()


def images_directory(arch):
    """Return the bundled Android image directory for a guest architecture."""
    root = runtime_root()
    if root is None:
        return None
    path = root / "images" / arch
    return path if path.is_dir() else None


def images_disk(arch):
    """Return the bundled read-only Android image disk for a guest architecture.

    Release builds may ship the guest images per architecture; the block
    device is attached read-only so first boot can install them without
    reaching the OTA channels.
    Windows installers carry the disk as a compressed package beside the
    runtime directory, because a disk of this size cannot travel inside the
    NSIS database.
    """
    directory = images_directory(arch)
    if directory is not None:
        candidate = directory / IMAGES_DISK
        if candidate.is_file():
            return str(candidate)
        disk = materialize_images_disk(directory)
        if disk is not None:
            return str(disk)
    return None


def materialize_images_disk(directory):
    """Expand a packaged image disk the client has not seen yet, once."""
    disk = Path(directory) / IMAGES_DISK
    package = Path(directory) / IMAGES_PACKAGE
    with _materialize_lock:
        if disk.is_file() and disk.stat().st_size > 0:
            return disk
        if not package.is_file():
            return None
        from . import imagesstore

        imagesstore.extract(package, disk)
    try:
        # The expanded disk replaces the package it came from.
        package.unlink()
    except OSError:
        pass
    return disk


def qemu_data(executable):
    root = runtime_root()
    if root is not None and contains_binary(executable):
        path = root / "share/qemu"
        if path.is_dir():
            return path
    return None


def contains_binary(executable):
    root = runtime_root()
    return root is not None and bool(executable) and Path(executable).resolve().parent == (root / "bin").resolve()


def arm_firmware():
    root = runtime_root()
    if root is not None:
        # Distros ship the AArch64 UEFI firmware under different basenames; the
        # payload stage keeps whichever name it collected under share/qemu.
        for name in ("edk2-aarch64-code.fd", "AAVMF_CODE.fd", "QEMU_EFI.fd"):
            path = root / "share/qemu" / name
            if path.is_file():
                return str(path)
    return ""


def verify_runtime():
    from .process import run
    from .runtime import normalize_arch

    arch = normalize_arch(platform.machine())
    programs = {"qemu": (binary(f"qemu-system-{arch}"), "--version"),
                "adb": (binary("adb"), "version")}
    for name, (executable, _) in programs.items():
        if not executable:
            raise ValueError(f"Missing bundled {name}")
    if not qemu_data(programs["qemu"][0]):
        raise ValueError("Missing bundled QEMU data")
    if arch == "aarch64" and not arm_firmware():
        raise ValueError("Missing bundled ARM firmware")
    result = {}
    for name, (executable, argument) in programs.items():
        completed = run([executable, argument], timeout=10, check=True)
        version = completed.stdout.strip()
        if not version:
            raise ValueError(f"Bundled {name} returned no version")
        result[name] = {"path": executable, "version": version}
    return result


def verify_images():
    """Describe the bundled guest image disk the client attaches at boot."""
    from .runtime import normalize_arch

    arch = normalize_arch(platform.machine())
    disk = images_disk(arch)
    if disk is None:
        raise ValueError(f"Missing bundled Android image disk for {arch}")
    size = Path(disk).stat().st_size
    if size <= 0:
        raise ValueError(f"Bundled Android image disk is empty: {disk}")
    return {"path": disk, "arch": arch, "bytes": size}


# The 64-bit external camera provider guest/provision.sh installs into the
# vendor overlay. The arm64_only Android image ships no provider of its own, so a
# package without this file leaves every Android camera app without a device.
CAMERA_HAL = "android.hardware.camera.provider@2.4-external-service"
# ELF byte 4 is EI_CLASS, where 2 means 64-bit and 1 means 32-bit.
_ELF_CLASS_64 = 2
# e_machine at bytes 18-19: EM_AARCH64. A 64-bit x86_64 provider is just as
# unrunnable on Apple Silicon as a 32-bit one, so class alone is not enough.
_ELF_MACHINE_AARCH64 = 183


def verify_camera_hal_header(header, path):
    """Validate the ELF identity of the bundled AArch64 camera provider."""
    if len(header) < 20 or header[:4] != b"\x7fELF":
        raise ValueError(f"Bundled camera provider is not an ELF binary: {path}")
    if header[4] != _ELF_CLASS_64:
        raise ValueError(f"Bundled camera provider is not 64-bit: {path}")
    if header[5] != 1:
        raise ValueError(f"Bundled camera provider is not a little-endian AArch64 ELF: {path}")
    machine = int.from_bytes(header[18:20], "little")
    if machine != _ELF_MACHINE_AARCH64:
        raise ValueError(
            f"Bundled camera provider is not AArch64 (e_machine={machine}): {path}")


def camera_hal():
    """Return the bundled external camera provider, or None outside a package."""
    root = getattr(sys, "_MEIPASS", None)
    if root is None:
        return None
    path = Path(root) / "guest" / "camera-hal" / "build" / CAMERA_HAL
    return path if path.is_file() else None


def verify_camera_hal():
    """Prove the package carries a 64-bit provider this guest CPU can run.

    The whole reason this provider exists is that the image's own one is 32-bit
    and Apple Silicon has no AArch32, so a provider that is present but still
    32-bit would pass an existence check and then fail exactly the way the
    missing one did.
    """
    path = camera_hal()
    if path is None:
        raise ValueError("Missing bundled external camera provider "
                         f"(guest/camera-hal/build/{CAMERA_HAL})")
    with path.open("rb") as stream:
        header = stream.read(20)
    verify_camera_hal_header(header, path)
    return {"path": str(path), "bytes": path.stat().st_size}


def verify_images_ready():
    """Describe the bundled guest image without expanding a packaged disk.


    Expanding a multi-gigabyte package takes far longer than a self-test may
    run, so a package is trusted through its trailer instead: the offset and
    length prove the disk rides attached and whole, and the first real boot
    expands it on its own time.
    """
    from . import imagesstore
    from .runtime import normalize_arch

    arch = normalize_arch(platform.machine())
    directory = images_directory(arch)
    if directory is not None:
        disk = Path(directory) / IMAGES_DISK
        if disk.is_file():
            size = disk.stat().st_size
            if size <= 0:
                raise ValueError(f"Bundled Android image disk is empty: {disk}")
            return {"path": str(disk), "arch": arch, "bytes": size}
        package = Path(directory) / IMAGES_PACKAGE
        if package.is_file():
            located = imagesstore.locate(package)
            if located is None:
                size = package.stat().st_size
                raise ValueError(f"Bundled image package has no readable disk trailer: "
                                 f"{package} ({size} bytes)")
            _, _, raw_size = located
            if raw_size < MINIMUM_IMAGE_BYTES:
                raise ValueError(f"Bundled Android image package is truncated: {package}")
            return {"path": str(package), "arch": arch, "packaged": True,
                    "bytes": package.stat().st_size, "image_bytes": raw_size}
    raise ValueError(f"Missing bundled Android image disk for {arch}")
