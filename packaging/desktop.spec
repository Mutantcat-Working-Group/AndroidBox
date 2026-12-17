# Build on each target OS: python -m PyInstaller packaging/desktop.spec --noconfirm
import os
import platform
import sys
from pathlib import Path

from PyInstaller.utils.hooks import collect_data_files


root = Path(SPECPATH).parent
sys.path.insert(0, str(root))
from scripts.release_metadata import validate_versions, windows_version
from scripts.runtime_payload import (collect_adb, collect_qemu, stage_guest_tree,
                                      stage_images_disk)

version = validate_versions(root)
version_resource = None
if sys.platform == "win32":
    from PyInstaller.utils.win32.versioninfo import (
        FixedFileInfo, StringFileInfo, StringStruct, StringTable,
        VarFileInfo, VarStruct, VSVersionInfo,
    )
    version_resource = VSVersionInfo(
        ffi=FixedFileInfo(filevers=windows_version(version), prodvers=windows_version(version),
                          mask=0x3f, flags=0, OS=0x40004, fileType=1, subtype=0, date=(0, 0)),
        kids=[StringFileInfo([StringTable("040904B0", [
            StringStruct("CompanyName", "Mutantcat"),
            StringStruct("FileDescription", "AndroidBox"),
            StringStruct("FileVersion", version),
            StringStruct("ProductName", "AndroidBox"),
            StringStruct("ProductVersion", version),
            StringStruct("OriginalFilename", "AndroidBox.exe"),
        ])]), VarFileInfo([VarStruct("Translation", [1033, 1200])])],
    )
if not (root / "androidbox/web/novnc/core/rfb.js").is_file():
    raise SystemExit("Run python scripts/fetch_novnc.py before building the desktop application")

runtime_binaries, runtime_data = [], []
runtime_arch = {"arm64": "aarch64", "amd64": "x86_64"}.get(platform.machine().lower(), platform.machine().lower())
images_data = []
if os.environ.get("ANDROIDBOX_IMAGES_RAW"):
    # The guest Android images ride beside the QEMU payload under a per-guest
    # architecture directory, so first boot installs them without reaching the
    # OTA channels. The disk is attached read-only by the running client.
    images_data = [stage_images_disk(os.environ["ANDROIDBOX_IMAGES_RAW"], runtime_arch,
                                     root / "build" / "bundled-images")]
if os.environ.get("ANDROIDBOX_QEMU_PREFIX"):
    runtime_binaries, runtime_data = collect_qemu(os.environ["ANDROIDBOX_QEMU_PREFIX"], runtime_arch)
if os.environ.get("ANDROIDBOX_ADB_DIRECTORY"):
    adb_binaries, adb_data = collect_adb(os.environ["ANDROIDBOX_ADB_DIRECTORY"])
    runtime_binaries += adb_binaries
    runtime_data += adb_data

analysis = Analysis(
    [str(root / "scripts/desktop_entry.py")],
    pathex=[str(root)],
    binaries=runtime_binaries,
    # certifi ships the CA bundle the guest disk download verifies against: the
    # QEMU payload pulls in an OpenSSL whose compiled-in CA directory does not
    # exist on the user's machine.
    # The seed ISO also needs the in-guest provisioning payload beside the
    # frozen bundle so first boot can install the Android container.
    datas=collect_data_files("androidbox") + collect_data_files("certifi")
    # The guest tree is staged rather than shipped from the checkout: the
    # provider's NDK cache and object files live under guest/camera-hal and
    # belong to the machine that built it, not to the guest.
    + [stage_guest_tree(root, root / "build" / "staged-payload")]
    # PyInstaller's second tuple item is a destination directory, not a file
    # path. Sending a top-level file to "Makefile" therefore creates
    # Makefile/Makefile; the seed then contains a Makefile directory and the
    # guest's first boot dies at `make`. Copy top-level files into the bundle
    # root and keep only real directories addressed by name.
    + [(str(root / entry), ".") for entry in ("Makefile", "androidbox.py")]
    + [(str(root / entry), entry) for entry in
       ("data", "tools", "dbus", "systemd")]
    + [(str(root / "LICENSE"), "licenses/androidbox")] + runtime_data
   + images_data,
    # The desktop draws an APK's adaptive icon through Qt's SVG renderer, so
    # the frozen bundle needs that Qt library even though the import lives one
    # module away from the entry point.
    hiddenimports=["PySide6.QtSvg"],
    hookspath=[],
    runtime_hooks=[],
    excludes=["tools", "tkinter"],
    noarchive=False,
)
archive = PYZ(analysis.pure)
executable = EXE(
    archive,
    analysis.scripts,
    [],
    exclude_binaries=True,
    name="AndroidBox",
    debug=False,
    bootloader_ignore_signals=False,
    strip=False,
    upx=False,
    console=False,
    version=version_resource,
    icon=str(root / "packaging/icons/AndroidBox.ico") if sys.platform == "win32" else None,
)
distribution = COLLECT(
    executable,
    analysis.binaries,
    analysis.datas,
    strip=False,
    upx=False,
    name="AndroidBox",
)
if sys.platform == "darwin":
    application = BUNDLE(
        distribution,
        name="AndroidBox.app",
        icon=str(root / "packaging/icons/AndroidBox.icns"),
        bundle_identifier="org.mutantcat.androidbox",
        version=version,
        info_plist={"NSHighResolutionCapable": True,
                   "NSCameraUsageDescription": "AndroidBox forwards the webcam to the Android camera app running inside the guest.",
                   "NSMicrophoneUsageDescription": "AndroidBox forwards the microphone to the Android system running inside the guest.",
                   "CFBundleShortVersionString": version,
                    "CFBundleVersion": ".".join(str(int(part)) for part in
                                               (version[-8:-4], version[-4:-2], version[-2:]))},
    )
