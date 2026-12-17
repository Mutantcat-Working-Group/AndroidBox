# Verification History

This document includes historical checks with different test counts and payloads.
See the final section for the current release-workflow and installer validation.

Date: 2026-09-19. Host: macOS ARM64. Python: 3.12.10. PySide6: 6.11.2.
QEMU: Homebrew 11.1.1. PyInstaller: 6.22.3.

## Passed

- `python -m unittest discover -s tests`: 71 tests, 70 passed and one
  Windows-native DLL inheritance test skipped on this macOS host.
  Covers host IDs, preserved guest protocols, configuration, command generation,
  accelerator selection, single-display configuration, executable discovery,
  packaged Linux subprocess environment, fake QMP handshake, process cleanup
  local asset HTTP serving, and authenticated ADB installation waiting/error paths.
- `ruff check .`: no findings.
- Python AST parsing: 50 implementation/script files.
- XML parsing: four D-Bus, policy, AppStream and menu files.
- `bash -n`: six provisioning, networking, cleanup and package scripts.
- `make install install_apparmor DESTDIR=/tmp/androidbox-stage-20260919-final`:
  successful staging, with a verified relative CLI symlink. No host system installation.
- Qt smoke: initial control states, settings round trip, icon, resize and screenshot.
- Embedded noVNC smoke: real Qt WebEngine loads the bundled ES modules and reaches
  the expected disconnected state when pointed at an unused local port.
- Earlier `uv build --wheel`: built `androidbox-1.6.3-py3-none-any.whl`, with noVNC,
  vendor licenses and the application icon included.
  This predates the version update and is not a verified 1.0.20260919 wheel.
- Wheel installed without dependencies into a separate temporary directory.
- Real QEMU x86_64/TCG: authenticated noVNC connection, nonuniform canvas pixels,
  visible SeaBIOS framebuffer, QMP running state, accepted QMP Escape key command,
  QMP quit and process reaping.
- Real QEMU aarch64/HVF: same checks, visible TianoCore firmware framebuffer,
  using `/opt/homebrew/share/qemu/edk2-aarch64-code.fd`.
- PyInstaller built a macOS `dist/AndroidBox.app`; its frozen executable passed
  the Qt window/settings/resize and bundled noVNC self-test outside the checkout.
  This is not a frozen Android guest integration test.

GUI verification command:

```sh
QT_QPA_PLATFORM=offscreen QTWEBENGINE_CHROMIUM_FLAGS=--disable-gpu python scripts/smoke_desktop.py
```

The disconnected WebSocket messages are expected for this test. Offscreen
WebEngine produced GPU-context warnings without `--disable-gpu`; the software
rendering test passed without those warnings. This does not validate a guest framebuffer.

The separate real-QEMU framebuffer tests used:

```sh
QT_QPA_PLATFORM=offscreen QTWEBENGINE_CHROMIUM_FLAGS=--disable-gpu python scripts/smoke_qemu.py
QT_QPA_PLATFORM=offscreen QTWEBENGINE_CHROMIUM_FLAGS=--disable-gpu python scripts/smoke_qemu.py \
  --arch aarch64 --accel hvf --firmware /opt/homebrew/share/qemu/edk2-aarch64-code.fd
```

Both use disposable blank raw disks. The expected firmware screen reports no
bootable operating system; these checks do not establish Android compatibility.
QMP accepting a key command does not establish GUI-to-Android input delivery.
QMP quit is not an ACPI guest-shutdown test.

## Real Android Guest Integration

An Ubuntu 24.04.4 ARM64 minimal cloud guest was provisioned on this macOS host
using QEMU/HVF, kernel 6.8.0-139-generic plus its matching extra modules, and
the actual `guest/provision.sh --dedicated-guest` script. The Ubuntu base image
was checked against the official SHA256 manifest. The Android system/vendor
images are the upstream arm64_only LineageOS 20 builds dated 2026-04-03.

Camera HAL evidence (live check, 2026-10-22):

- `dumpsys media.camera` on that guest reports `Number of camera devices: 0`.
  The arm64_only vendor image declares the external camera provider in its VINTF
  manifest and ships `external_camera_config.xml`, but no provider binary: the
  `waydroid_arm64_only` channel carries none, while the `waydroid_arm64` and
  `waydroid_x86_64` channels carry one built for the 32-bit ABI only
  (`readelf` reports ELF 32-bit ARM and Intel 80386 respectively).
- The Apple Silicon guest cannot run those binaries: `execve` of the 32-bit
  `boringssl_self_test32` from the full vendor image fails with `ENOEXEC`, which
  the shell then reports as a script syntax error, so AArch32 is absent.
- The 2026-09-27 `waydroid_arm64` pair does not boot on this host either, for
  the same reason: its 32-bit `boringssl_self_test32_vendor` service has
  `reboot_on_failure` and reboots the container in a loop.
- Conclusion: Android camera apps cannot reach the webcam on an arm64_only
  guest, whatever image release is installed. The webcam still reaches the
  Ubuntu support layer, where the client preview and
  http://192.168.240.1:7101/ show it, and `guest/provision.sh` records which
  case the installed vendor image is in `/var/lib/androidbox/camera-hal.txt`.

Camera HAL replacement (2026-11-10):

- The 2026-10-22 `waydroid_arm64_only` vendor image was downloaded and
  inspected directly: it carries `etc/external_camera_config.xml` and the
  `hal_camera_default_exec` label for a provider, and still no provider
  binary under `bin/hw`. The conclusion above therefore holds for the image
  itself, not just for the 2026-04-03 build.
- `guest/camera-hal/build.sh` was run end to end on Linux/x86_64 (Debian
  stable container, NDK r26c, build-tools 33.0.2): 81 AIDL interfaces
  generated, 90 translation units compiled and linked into
  `android.hardware.camera.provider@2.4-external-service`, reported by `file`
  as `ELF 64-bit LSB pie executable, ARM aarch64, ... for Android 33`.
- The CI `images (aarch64)` job builds the same binary and the installer jobs
  carry it; the release assets for 1.0.20261110 were produced from that run.
- **Not yet verified:** whether Android's cameraservice actually enumerates
  the device once the provider is installed, because no guest has been booted
  against this build yet. The install path, VINTF declaration and init service
  are in place and were checked statically; enumeration in a live guest is the
  first thing to confirm.

Passed in the source Qt application:

- Linux boot, Binder module loading, LXC container startup, Android
  `sys.boot_completed=1`, and an actual Android launcher in embedded noVNC.
- Qt/WebEngine keyboard events reach Android: Escape, Tab and Return operate
  the Android UI and its ADB authorization dialog.
- ADB rejects an unauthenticated connection; accepting its RSA prompt changes
  the transport to `device`. Secure ADB remains enabled.
- The desktop APK action installs the signed disposable test application
  `org.mutantcat.androidbox.smoke`; package manager confirms its installed path.
  The activity launches and Qt keyboard text appears in its EditText. This
  does not certify all key layouts, modifiers, Unicode or IME behavior.
- The desktop shutdown action sends ACPI powerdown and the guest exits cleanly
  without terminating QEMU forcibly.

Android guest networking (live check, 2026-09-20):

- Android 13 reported `sys.boot_completed=1`; its `eth0` received
  `192.168.240.112/24` with gateway and DNS `192.168.240.1` from the
  `androidbox0` dnsmasq bridge. ConnectivityManager showed an Ethernet
  network with `INTERNET` capability and a default route through that gateway.
- `ping -c 3 223.5.5.5` and `ping -c 3 8.8.8.8` both returned 0% packet loss
  (about 27 ms round trip through QEMU user-mode NAT).
- DNS resolution works inside Android: `ping -c 2 www.baidu.com` resolved and
  reached the Internet address.
- TCP/HTTPS works inside Android: `curl https://www.baidu.com` returned HTTP
  200 and `curl http://www.gstatic.com/generate_204` returned 204.
- The forwarding chain was confirmed from the Linux guest: `enp0s3` holds the
  QEMU NAT address `10.0.2.15/24` with default gateway `10.0.2.2`,
  `androidbox0` holds `192.168.240.1/24`, and the ADB bridge forwards Android
  port 5555 to a host-only QEMU forward.

Known integration issues:

- Mouse clicks can hit the notification shade instead of the visible target.
  DOM coordinates are correct; the downstream guest input path needs further
  investigation. Keyboard delivery is not evidence of correct pointer input.
- SystemUI repeatedly crashes in `AppOpsControllerImpl.setListening` during the
  first roughly 35-45 seconds, then stabilizes. This is not a clean boot result.
- The client waits up to 120 seconds for authorization; timeout and retry were
  exercised. The successful real install followed completed authorization.
  ADB first rejects incremental installation, then falls back to streamed
  installation and reports Success.
- Reading a UI hierarchy from Android shared storage failed with `Transport
  endpoint is not connected`; shared-storage/MediaProvider health needs work.
- AppArmor profiles are installed, but inherited profiles use complain mode.
  This test does not establish enforced container isolation.

The local guest and disposable integration assets are ignored under
`downloads/guest-test`; they are not a redistributable guest image. Its qcow2
overlay depends on its base disk. No Linux system was installed onto macOS.

## Not Yet Verified

Windows and Linux CI jobs have been added but not run remotely in this task.
Native Linux desktop runtime, KVM and WHPX need real-host validation. Running
the Linux container backend inside a VM is not native Linux host certification.
Frozen Windows/Linux builds, frozen noVNC/QEMU integration, Windows DLL search
behavior, and distribution signing/notarization still need validation.
The wheel is a Python package and needs a separately installed runtime. Desktop
installers now bundle QEMU and ADB; a bootable guest disk remains separate.
See [Guest Image](guest-image.md).

## Release Packaging (1.0.20260919)

On the local macOS ARM64 host:

- PyInstaller built the versioned AndroidBox application successfully.
- `scripts/package_desktop.py` generated the ARM64 DMG.
- Application deep/strict code-sign verification and DMG signature verification
  succeeded. Both use ad-hoc signatures, not Developer ID/notarization.
- `hdiutil verify` passed. The DMG mounted read-only and contained AndroidBox.app
  and an Applications shortcut; the image was detached after inspection.
- Mounted Info.plist reported `CFBundleShortVersionString=1.0.20260919` and
  `CFBundleVersion=2026.9.19`; the main executable was ARM64.
- actionlint 1.7.12 validated both GitHub workflows. An earlier actionlint version
  did not recognize GitHub's `macos-15-intel` runner label.
- Qt/noVNC desktop smoke test passed after the release changes.
- All 41 unit tests and Ruff passed. Download tests verify
  checksum rejection preserves an existing packaging tool and cleans up partial
  downloads. The official AppImageTool 1.9.0 x86_64 asset was downloaded and its
  pinned SHA256 verified locally, without executing the Linux binary on macOS.
- The frozen application passed `scripts/verify_frozen.py` in 1.61 seconds.
  After regenerating and ad-hoc signing the DMG, the same test passed from its
  read-only mounted application in 1.71 seconds. The image was then detached.
  The verifier clears PYTHONPATH, uses a temporary working/state directory and
  requires a passing frozen-app JSON report plus a rendered window screenshot.
  CI now runs it on every platform and through Linux's extracted AppImage.
- A frozen macOS startup stall was traced with process sampling to
  `HTTPServer.server_bind` performing reverse DNS on 127.0.0.1 on the GUI thread.
  The loopback-only asset server now skips unused hostname resolution; a
  regression test rejects any call to `socket.getfqdn` during its construction.
- `git diff --check` passed after the code and documentation changes.
- Local NSIS compilation was not performed: installing NSIS through Homebrew
  triggered a portable-Ruby update with a failed mirror URL and slow fallback;
  the installation was stopped. The Windows build job installs NSIS via Chocolatey.

Windows/Intel macOS/Linux installers and tag-to-Release publishing have not
been executed remotely. The workflow stages all four verified filenames and
SHA256SUMS before publishing, and refuses to overwrite an already-published
Release. These initial desktop client installers were not complete Android
distributions. Later runtime bundling is documented below; a clean provisioned
guest still needs distribution.

## Bundled QEMU Experiment

The macOS ARM64 application was rebuilt using
`ANDROIDBOX_QEMU_PREFIX=/opt/homebrew/opt/qemu`. PyInstaller collected QEMU
11.1.1, its dynamic dependencies, firmware/data and QEMU license files.

- Executed the frozen application's `--qemu-test --arch aarch64 --accel hvf`
  from `/tmp` with PATH restricted to `/usr/bin:/bin`, without a configured
  QEMU binary or firmware path. The embedded noVNC canvas showed TianoCore;
  nonuniform pixels, QMP running state, key submission and QMP quit passed.
- PyInstaller initially removed QEMU's Hypervisor entitlement, producing
  `HV_NO_DEVICE`. Targeted ad-hoc signing with `com.apple.security.hypervisor`
  fixed the reproduced failure. Bundle sealing no longer recursively overwrites
  that signature; deep/strict verification still checks nested code.
- A `DYLD_PRINT_LIBRARIES=1` QEMU version run reported 659 loaded images. A
  path audit accepted only the application bundle, `/System/` and `/usr/lib/`;
  no Homebrew or other external library path was used in that run.
- 51 unit tests passed, including bundled discovery/override, automatic ARM
  firmware, payload completeness and signing order. Ruff and diff checks passed.
- The experimental DMG passed signature and image checksum verification. The
  HVF/noVNC integration test also passed from its read-only mounted application,
  still using the restricted PATH and automatic firmware discovery. The test
  terminated QEMU and the image was detached afterwards.

This verifies a bundled firmware boot on this macOS host, not a bundled Android
guest or deployment on a clean/older machine. Homebrew's local QEMU was built
for macOS 26; CI deployment targets and complete dependency license/source
distribution need review before publishing Releases. At this stage the
`dist/installers` client DMG remained separate from the experiment in
`dist/runtime-experiment`; the current installer has since been rebuilt with
the runtime payload. A production guest is not bundled.

## Bundled ADB and Installer Checks

The experimental ARM64 app and DMG were rebuilt with QEMU plus
`ANDROIDBOX_ADB_DIRECTORY=/Volumes/Old_Solidity/Android/sdk/platform-tools`.
The latter collects ADB, NOTICE.txt and source.properties. On Windows it also
requires AdbWinApi.dll and AdbWinUsbApi.dll; the QEMU collector gathers adjacent
DLLs. These Windows payload rules are fixture-tested, not native execution tests.

- All 64 unit tests passed, as did Ruff, actionlint 1.7.12, version-tag validation
  for `v1.0.20260919`, and `git diff --check`.
- Frozen runtime verification from `/tmp` with PATH restricted to `/usr/bin:/bin`
  passed in 1.75 seconds. Reports identify bundle-local QEMU 11.1.1 and ADB
  37.0.0 (protocol version 1.0.41), not system fallbacks.
- The rebuilt app passed aarch64/HVF authenticated noVNC framebuffer, QMP status,
  key submission and shutdown checks using a disposable blank disk.
- The rebuilt ad-hoc-signed DMG passed image and application signature checks
  and `hdiutil verify`. Its read-only mounted application passed the strict
  runtime and Qt/noVNC checks in 1.76 seconds, still with restricted PATH.
  Both reported runtime paths were inside the mounted volume; it was detached.
- `scripts/verify_frozen.py --require-runtime` rejects absent payload reports;
  the application checks native QEMU, data/ARM firmware and ADB, executing version
  commands with bounded subprocess timeouts. This does not start an ADB server.
- The workflow now tests the mounted DMG and silently installed Windows package
  as well as the previously tested extracted AppImage. Windows installation uses
  a directory with spaces and uninstalls in cleanup. Remote CI is still unrun.

Linux bundled executables retain PyInstaller's private library search path;
external executables restore the original path. Windows inherited DLL search
handling is implemented below but still requires native validation. Runtime
bundling was opt-in at this stage. The current Release workflow enables it, but
complete dependency licensing/source distribution, deployment targets, native
Windows/Linux validation and a clean production guest are still pending.

## Subprocess Portability

QEMU probes, VM launch, bundled runtime verification and ADB commands now share
the same subprocess helper. On frozen Windows builds it restores the system DLL
search policy for external executables, removes only bundle-private PATH entries
from their environment, and restores the host application's DLL directory
immediately after process creation, including failed spawns. Bundled binaries
retain their private dependencies. Windows child console windows are suppressed.
Our Python spawns are serialized around the process-global DLL directory change;
this is not isolation from unrelated native threads loading DLLs at that moment.

The command helper captures UTF-8 output, propagates nonzero exit codes and
kills/reaps timed-out children. Unit tests exercise these paths, including real
short-lived Python children. All 70 applicable tests pass locally; the additional
Windows-native test sets a real DLL directory and checks that an external child
does not inherit it. It is skipped on macOS and will run in Windows CI.
The build matrix now runs the test suite on each native packaging runner.
Ruff and actionlint pass. A source-application aarch64/HVF QEMU/noVNC test passed
after these changes, with a disposable blank disk; it does not certify Android.
The macOS application was rebuilt and ad-hoc signed after the subprocess changes;
its frozen Qt/noVNC and required bundled QEMU/ADB verification passed from `/tmp`
with restricted PATH in 1.75 seconds. The experimental DMG from the preceding
section predates this subprocess change and was not regenerated in this check.

## Current Bundled Release Validation (2026-09-20)

The four-runner Release workflow now bundles native QEMU and Android Platform
Tools. Windows uses Chocolatey QEMU 2026.8.11, macOS uses Homebrew QEMU, and Linux
uses Ubuntu's qemu-system-x86 package. Platform Tools 37.0.1 archives are pinned
per OS and checked against both SHA1 and SHA256 before replacing the target.
Missing ADB license notices reject the archive without replacing an existing
installation. Windows QEMU data layouts and Debian license paths are covered
by fixture tests.

The workflow requires bundled-runtime checks on the frozen executable and again
on the installed NSIS payload, mounted DMG or extracted AppImage. NSIS's `/D=`
and `_?=` arguments are last and unquoted, as its command-line parser requires,
including for paths containing spaces. All four installers and `SHA256SUMS`
must be present before the draft Release is published. A pushed version tag
must match the code version; manual runs only upload CI artifacts.

Fresh local results on macOS ARM64:

- Unit suite: 78 tests, 77 passed and one Windows-native test skipped.
- Ruff, actionlint 1.7.12, `v1.0.20260919` metadata validation and diff whitespace
  checks passed.
- PyInstaller rebuilt `dist/AndroidBox.app` with QEMU 11.1.1 and ADB 37.0.1.
  Required-runtime and Qt/noVNC checks passed outside the checkout with restricted
  PATH, reporting bundle-local executables rather than system fallbacks.
- The signed frozen app passed the aarch64/HVF blank-disk test: authenticated
  noVNC, nonuniform framebuffer, QMP running state, key submission and QMP quit.
  The screenshot showed TianoCore. This is a firmware test, not an Android boot.
- `dist/installers/AndroidBox-1.0.20260919-macOS-arm64.dmg` was regenerated from
  this app. Ad-hoc signatures, app deep/strict verification and `hdiutil verify`
  passed. Its read-only mounted app passed the Qt/noVNC and required QEMU/ADB
  checks in 1.76 seconds; the volume was detached successfully.

Windows, Intel macOS and Linux installers, and GitHub tag-to-Release publication,
have not been executed remotely in this task. Ad-hoc signing is not notarization;
Gatekeeper can still block downloads, Windows may show SmartScreen warnings, and
AppImage use can require executable permission or FUSE setup. The local Homebrew
QEMU targets macOS 26, so this build does not establish older-macOS compatibility.
Complete dependency license/source redistribution still needs review. A clean
bootable guest is not bundled, and the Android integration issues above remain
open: these are not yet verified one-click Android distributions.

## First-Launch Defaults (2026-09-20)

- Unit suite: 88 tests, 87 passed and one Windows-native test skipped on macOS.
  Covers host-based CPU/RAM defaults and bounds, preservation of saved settings,
  partial configuration, managed-disk discovery, unreadable managed disks,
  disk-header format detection and external ARM firmware discovery.
- Ruff and diff whitespace checks passed.
- Source Qt/noVNC smoke passed, including initially hidden logs, toolbar toggling,
  first-start disk selection and persistence. The disk picker and VM submission
  are mocked in this UI test; it does not start a guest.
- A separate real x86_64 QEMU run on the ARM64 host with automatic acceleration
  selected TCG and passed authenticated noVNC framebuffer and QMP checks. The
  screenshot shows firmware with the log panel hidden. This blank-disk test
  does not establish Android bootability or hardware-accelerator failure recovery.
- Rebuilt the bundled macOS ARM64 app and ad-hoc-signed installer at
  `dist/installers/AndroidBox-1.0.20260919-macOS-arm64.dmg`.
  Signature and image checks passed. Its read-only mounted application passed
  the updated Qt/noVNC self-test and required QEMU/ADB verification in 2.22
  seconds, with restricted PATH. The volume was detached successfully.

Automatic defaults do not download or create a guest disk. Users still need a
compatible bootable disk and must select its architecture if it differs from
the host. The platform and distribution limitations above still apply.

## Published Release 1.0.20260920 (2026-09-20)

The remote checks below supersede earlier statements that CI and publication
had not run. Tag `v1.0.20260920` points to commit `aca5dac`.

- [Tag-triggered installer workflow](https://github.com/Mutantcat-Working-Group/AndroidBox/actions/runs/35481871760):
  validation, all four native build jobs and publication succeeded.
- Windows Server 2022: NSIS compilation with warnings treated as errors passed.
  Installation to a path containing spaces, correctly quoted registry uninstall
  commands, installed application Qt/noVNC and bundled-runtime checks, and
  silent uninstall passed.
- macOS 15 ARM64 and Intel: frozen application checks, ad-hoc app/DMG signing
  and verification, and read-only mounted DMG application checks passed.
- Ubuntu 22.04 x86_64: frozen application checks, AppImage creation, extraction
  and extracted AppRun Qt/noVNC and bundled QEMU/ADB checks passed.
- [Regular CI on the release commit](https://github.com/Mutantcat-Working-Group/AndroidBox/actions/runs/35481871722):
  portable tests and real QEMU display tests on Windows, macOS and Linux, lint
  and CodeQL all passed. QEMU tests use blank disks, not Android guest images.
- [Release v1.0.20260920](https://github.com/Mutantcat-Working-Group/AndroidBox/releases/tag/v1.0.20260920)
  was published at 2026-09-20 01:46:53 UTC, not as a draft or prerelease.
  It contains the Windows x86_64 NSIS installer, macOS ARM64 and x86_64 DMGs,
  Linux x86_64 AppImage and SHA256SUMS. The downloaded manifest's four hashes
  match GitHub's reported SHA256 asset digests.

The previous missing Release was caused by pushing only the branch: installer
publication requires a matching `v*` version tag. Manual dispatch builds
artifacts without publishing. Release commands explicitly target this fork
through `GH_REPO`, not the upstream repository.

## Real-Guest Performance Measurements (2026-09-20)

A live guest was started from the verified example disk
`downloads/guest-test/androidbox-test.qcow2` (Ubuntu 24.04 + Waydroid,
Android 13 arm64_only) with HVF, 4 vCPUs, 4096 MiB RAM, VNC and ADB on
127.0.0.1. The guest reported a 1280x800 display at 74 Hz and identified its
graphics pipeline as Skia/OpenGL, which confirms software rendering inside
Waydroid with no host GPU involvement.

- Notification shade animation over a 5 second continuous swipe: 331 frames at
64.9 fps, and 321 frames at 63.8 fps on a second run. Janky frames 1.3-3.1%,
frame time p50 5 ms, p90 7-9 ms, p99 69-113 ms. This is measured on the guest
display, so the VNC encoding path does not lower it.
- The host QEMU process consumed about 1.5 cores and 4.5 GiB RSS during that
animation, and idle Android used under 1% guest CPU.
- Launcher-drawer and smoke-app traces were inconclusive because those surfaces
were not animating during the capture window.

## Performance Options Boot Test

The new CPU model, disk cache and TCG thread options were exercised on a blank
ARM64 disk with every knob set to its most aggressive value
(`-accel tcg,thread=multi`, `-cpu max`, `cache none`). QEMU 11.1.1 accepted the
command line, QMP served requests for the full observation window, and the
ARM64 serial console showed edk2 firmware executing: it read the TPM, reported
the X64 image as unsupported on AARCH64 and stopped with no bootable image on a
disk that has no EFI partition, which is the expected result for a blank disk.

On the hardware-accelerated guest the same options are inert: KVM, HVF and WHPX
ignore the TCG thread setting, and `host` remains the CPU model whenever
passthrough is available.

These checks validate bundled desktop clients on CI runners. They do not
certify clean end-user machines, all hardware accelerators or full Android
compatibility. No bootable Linux/Android guest is included. The Android input,
SystemUI and shared-storage issues documented above remain open. macOS ad-hoc
signatures are not notarization; Gatekeeper and Windows SmartScreen warnings
remain possible, and AppImage may require executable permission or FUSE.
Complete dependency license/source redistribution still needs review.

## AArch64 Linux Bundled ADB (2026-09-20)

`scripts/fetch_platform_tools.py` selected its archive by operating system
only, so the Linux ARM64 build downloaded `platform-tools_r37.0.1-linux.zip`,
which is an x86_64 ELF build. The frozen application then failed its runtime
check with `[Errno 8] Exec format error` on the bundled `adb`, because a
bundled runtime takes precedence over the system `adb` on `PATH`.

Google publishes Platform Tools for macOS and Windows only; the repository
manifest at `dl.google.com/android/repository` carries no AArch64 Linux asset,
so there is nothing to pin for that host. Registering `qemu-user-static` with
`update-binfmts` was tried instead and also failed: `adb version` exited 255
under user-mode emulation, and the approach would still have shipped an x86_64
binary that end users could not execute.

The Linux ARM64 build now installs the distribution's `adb` package plus
`patchelf`, and `install_distribution()` stages that executable together with
the shared libraries `ldd` reports, skipping the loader and libc so those still
come from the host. `set_runpath()` gives the staged binary an `$ORIGIN/lib`
runpath so it resolves those libraries wherever the AppImage is extracted, and
`collect_adb()` stages them into `runtime/lib`. `require_runnable()` executes
`adb version` before the payload replaces the previous one, so a build fails
instead of shipping an ADB the host cannot run. Unit tests cover the archive
selection, the staging layout, the host-library exclusions and both
`require_runnable()` outcomes.

This makes the bundled ADB architecture-correct on all five release targets.
The AppImage still depends on the host for QEMU's kernel modules and for the
caveats listed under Not Yet Verified, which continue to apply.

## macOS Intel Disk Image (2026-09-21)

The `macos-15-intel` build of run 35511627755 reached `Create NSIS or signed
DMG` and failed there with `hdiutil: create failed - Resource busy`, while the
identical `macos-15` arm64 step succeeded minutes earlier on another runner.
Nothing in the application changed between the two jobs, so the failure came
from the runner state rather than the payload.

`scripts/package_desktop.py` now builds the image through `create_dmg()`, which
detaches any volume already claiming the `AndroidBox` name before it starts and
retries the create once after a short settle. The retry runs through the checked
`run()` helper, so a failure that persists still aborts the build with the
command output visible instead of being swallowed. `tests/test_dmg_packaging.py`
covers the mount-table parsing, the detach, both create outcomes and the staging
layout `package_mac()` hands to the helper.

## Linux Qt XCB Plugin Libraries (2026-09-21)

The `ubuntu-22.04` job of run 35542708425 finished every step, but its
PyInstaller analysis reported nine `Library not found` warnings, all of them
from Qt's xcb stack rather than from the bundled QEMU:

```text
WARNING: Library not found: could not resolve 'libxkbcommon-x11.so.0',
  dependency of '.../PySide6/Qt/plugins/platforms/libqxcb.so'.
WARNING: Library not found: could not resolve 'libxcb-shape.so.0',
  dependency of '.../PySide6/Qt/plugins/platforms/libqxcb.so'.
WARNING: Library not found: could not resolve 'libxcb-xkb.so.1',
  dependency of '.../PySide6/Qt/plugins/platforms/libqxcb.so'.
```

PyInstaller only bundles a dependency it can resolve on the analysis host, so
an AppImage built without those three libraries carries an xcb platform plugin
that cannot load. The result is the exact opposite of "click and it runs": on a
Linux machine that does not already provide `libxkbcommon-x11-0`,
`libxcb-shape0` and `libxcb-xkb1`, the frozen application aborts before its
first window appears.

No QEMU dependency was among the missing entries, which settles a question this
document previously answered the wrong way. PyInstaller's `Analysis` runs
`find_binary_dependencies()` over the collected binaries and resolves ELF
imports recursively through `ldd`, excluding only the loader and libc pieces.
QEMU's shared libraries are therefore bundled already, and the AppImage does not
lean on the host for them.

The fix is confined to the Linux prerequisite step of `.github/workflows/desktop.yaml`,
which now installs `libxkbcommon-x11-0`, `libxcb-shape0` and `libxcb-xkb1` in
both the x86_64 and the AArch64 branches. Note the Debian package that ships
`libxcb-xkb.so.1` is named `libxcb-xkb1`, not `libxcb-xkb0`; the library soname
and the package name diverge, and none of the three took the `t64` suffix that
`libasound2` and `libminizip1` picked up on Ubuntu 24.04 ARM. All three are
present under the same name for `amd64` and `arm64` in both jammy and noble.

Run 35542708425 built all five installers successfully, so this gap did not
block a release; it would have surfaced as a runtime failure on a minimal Linux
desktop instead.

## Installer Workflow Consolidation (2026-09-21)

The build job in `.github/workflows/desktop.yaml` had reached 24 steps, and most
of the growth was one step per operating system for the same action: three
prerequisite installs, two bundled-ADB path exports, three frozen-application
verifications and two packaging invocations. Each group differed only in the
path or flag it passed, so the file was describing five targets five times.

Those groups now run under `shell: bash` with a `case` on `runner.os`, or as a
single unconditional command. The job is 15 steps and does exactly what it did
before. Bash is present on all three runners, which is what makes the collapse
possible.

Two details were worth confirming rather than assuming. GitHub sets
`GITHUB_WORKSPACE` as a Windows path, so bash expands it with backslashes and
the ADB export ends up as `D:\a\AndroidBox\AndroidBox/build/platform-tools` with
mixed separators; `pathlib` normalises those when `desktop.spec` resolves the
directory, and the frozen self-test reports its ADB version, so the value is
usable as written. And `choco install` under Git Bash honours `set -e`, so a
failed package still aborts the step instead of being swallowed the way the
previous `$LASTEXITCODE` guards had to check explicitly.

The build job also no longer repeats the unit tests and the Qt smoke test on all
five runners. Those are pure Python and platform independent, and the
per-platform proof a build actually needs is `verify_frozen.py
--require-runtime`, which already fails when the frozen window does not render
or when the bundled QEMU and ADB do not report a version. The Windows-only DLL
inheritance test still runs in `check.yaml`, which covers all three operating
systems. The AppImage extraction step gained `set -euo pipefail` so a failed
extract aborts at the extract instead of leaning on the following `test` to
notice.

Run 35544783411 confirmed the result: `validate` in 39s, then all five build
jobs green, with `release` skipped as expected for a `workflow_dispatch`. The
artifact names are unchanged, so the ten-artifact contract in
`scripts/release_metadata.py` still holds.

## Guest Disk Preparation TLS Failure (2026-09-21)

A user installed `AndroidBox-1.0.20260921-macOS-arm64.dmg`, clicked **Prepare
example guest disk**, and got:

```text
Cannot reach https://cloud-images.ubuntu.com/minimal/releases/noble/release/SHA256SUMS:
<urlopen error [SSL: CERTIFICATE_VERIFY_FAILED] certificate verify failed:
unable to get local issuer certificate (_ssl.c:1010)>
```

The host could reach that URL directly with both `curl` and `urllib`, so this was
not a network problem.

### Root Cause

`strings` on the bundled `libcrypto.3.dylib` showed `OPENSSLDIR:
"/opt/homebrew/etc/openssl@3"`, sourced from Homebrew's
`openssl@3/3.6.3`. The library is not a direct dependency: it is dragged in by
the QEMU payload through `libgnutls` -> `libnettle`/`libhogweed` -> `libp11-kit`
-> `libcrypto`. That directory exists on the build machine but not on the user's
machine, so `SSL_CTX_set_default_verify_paths()` loaded zero CAs and every
verification failed with an issuer error. The bundle also shipped no CA
certificates of its own, so there was nothing to fall back to. The Windows build
has the same shape with the MSYS2 OpenSSL path.

### Fix

`guestdisk.ssl_context()` now builds its context with an explicit
`cafile=certifi.where()`. This is decisive rather than incidental: with `cafile`
set, CPython's `create_default_context` calls only `load_verify_locations` and
skips `load_default_certs()` entirely, so verification is anchored exclusively to
the bundled bundle and never consults the host OpenSSL configuration. `certifi`
joined the `desktop` extra and `packaging/desktop.spec` now collects its data
files, so the frozen application carries its own CA store.

Reproduced the failure mode by overriding OpenSSL's search path with
`SSL_CERT_FILE`/`SSL_CERT_DIR` pointing at nonexistent locations, which is what
the user's machine effectively sees:

```text
host store CAs: 0                    <- the user's failure
certifi-anchored CAs: 121
HTTPS with certifi: 200 2174 bytes
```

Also confirmed the mechanism survives freezing: a throwaway PyInstaller build
reported `CERTIFI_WHERE: .../\_internal/certifi/cacert.pem`, `EXISTS: True`,
`CA_COUNT: 121` and a 200 response, and its `certifi` data layout (only
`cacert.pem` and `py.typed` on disk, the module in the PYZ) is identical to the
rebuilt `AndroidBox.app`.

### Supporting Changes

- Mirror fallback to `mirrors.ustc.edu.cn` and `mirror.nju.edu.cn`, both verified
  to publish a manifest byte-identical to the official one (same 2174-byte
  `SHA256SUMS`, digest `2d430162ceddeea4...`), so the digest still comes from
  Ubuntu.
- Retries with backoff, and resumable transfers via HTTP `Range`; a partial file
  survives a failed attempt and is discarded only on a checksum mismatch.
- A **Use a local image** entry point wired to the `local_image` parameter that
  `ensure_base_image()` already accepted.
- Failures now report through a details-enabled dialog, since one line per mirror
  does not fit a plain message label.

An end-to-end run of `guestdisk.prepare("aarch64", ...)` against the live network
produced the managed `androidbox-aarch64.qcow2` (197120 bytes) plus a verified
base image, with 219 progress reports whose totals matched the manifest size.

### Bundling An Image Was Measured And Rejected

The image is effectively incompressible (229,113,856 bytes gzip to 225,597,382),
so shipping one inside each installer would roughly double installer size, about
+1.2 GiB across the five installers. The mirror fallback and the local-image path
cover the restricted-network and offline cases at no size cost.
Bundling an image was measured and rejected: it is effectively incompressible (229
MB gzips to 226 MB), so each installer would roughly double in size for about
+1.2 GiB across the five installers. The mirror fallback and the local-image path
cover the restricted-network and offline cases at no size cost.

## Published Release 1.0.20260924 (2026-09-21)

Tag `v1.0.20260924` points at `c4b1bec`. Run
[35585959790](https://github.com/Mutantcat-Working-Group/AndroidBox/actions/runs/35585959790)
passed all seven jobs: `validate`, the five platform builds and `release`. The
published release carries the ten installers plus `SHA256SUMS`.

| Asset | Size |
| --- | --- |
| `AndroidBox-1.0.20260924-Windows-x86_64-Setup.exe` | 215 MiB |
| `AndroidBox-1.0.20260924-macOS-arm64.dmg` | 252 MiB |
| `AndroidBox-1.0.20260924-macOS-x86_64.dmg` | 263 MiB |
| `AndroidBox-1.0.20260924-Linux-x86_64.AppImage` | 225 MiB |
| `AndroidBox-1.0.20260924-Linux-aarch64.AppImage` | 219 MiB |

Each platform also ships a portable `tar.gz` alongside its installer. This
release attaches a NoCloud `cidata` seed to prepared guest disks. On first boot
the seed creates the `ubuntu` account with default password `androidbox`
(passwordless sudo), enables virtual-console autologin, installs the Binder
modules, extracts the bundled provisioning payload, and runs
`guest/provision.sh --dedicated-guest` before rebooting into the Android
session. The seed ISO was parsed with pycdlib and mounted on macOS to confirm
the `cidata` label, cloud-config files and provisioning payload.

## Published Release 1.0.20260923 (2026-09-21)

Tag `v1.0.20260923` points at `806b0b9`. Run
[35565520650](https://github.com/Mutantcat-Working-Group/AndroidBox/actions/runs/35565520650)
passed all seven jobs: `validate`, the five platform builds and `release`. The
published release carries the ten installers plus `SHA256SUMS`.

| Asset | Size |
| --- | --- |
| `AndroidBox-1.0.20260923-Windows-x86_64-Setup.exe` | 214 MiB |
| `AndroidBox-1.0.20260923-macOS-arm64.dmg` | 258 MiB |
| `AndroidBox-1.0.20260923-macOS-x86_64.dmg` | 263 MiB |
| `AndroidBox-1.0.20260923-Linux-x86_64.AppImage` | 224 MiB |
| `AndroidBox-1.0.20260923-Linux-aarch64.AppImage` | 218 MiB |

Each platform also ships a portable `tar.gz` alongside its installer. This
release records the QCOW2 backing format of Ubuntu minimal cloud images when
creating an overlay and repairs a mismatched header in place before QEMU
starts, so prepared example disks boot into the guest instead of the UEFI
Shell. The repaired overlay on the local ARM64 host booted Ubuntu 24.04 to the
serial login prompt in a headless HVF run.

## Published Release 1.0.20260922 (2026-09-21)

Tag `v1.0.20260922` points at `4f859bd`. Run
[35550816996](https://github.com/Mutantcat-Working-Group/AndroidBox/actions/runs/35550816996)
passed all seven jobs: `validate`, the five platform builds and `release`. The
published release carries the ten installers plus `SHA256SUMS`.

| Asset | Size |
| --- | --- |
| `AndroidBox-1.0.20260922-Windows-x86_64-Setup.exe` | 214 MiB |
| `AndroidBox-1.0.20260922-macOS-arm64.dmg` | 257 MiB |
| `AndroidBox-1.0.20260922-macOS-x86_64.dmg` | 264 MiB |
| `AndroidBox-1.0.20260922-Linux-x86_64.AppImage` | 224 MiB |
| `AndroidBox-1.0.20260922-Linux-aarch64.AppImage` | 218 MiB |

Each platform also ships a portable `tar.gz` alongside its installer. The two
macOS images grew by roughly 5-7 MiB against 1.0.20260921, which is the bundled
`certifi` CA store plus the local-image dialog.

The two macOS builds spent about 25 minutes queued for a runner before
executing, inside the 45 minute job timeout, so the release took roughly 40
minutes end to end. The queue wait is GitHub runner capacity, not a build
regression.

## Published Release 1.0.20260925 (2026-09-21)

Tag `v1.0.20260925` points at the commit that fixes first-boot provisioning
visibility: the in-guest `androidbox-firstboot` script now writes progress to
`/dev/console` (which the VNC display shows) instead of only to a log file, so
the user sees "Downloading and installing Android..." and similar messages on the
virtual console while images download. The `runcmd` now runs
`systemctl daemon-reload` and `restart getty@tty1.service` so the autologin
drop-in takes effect and the default password `androidbox` works on the `ubuntu`
account. Failures now surface on the console with a `FAILED:` prefix and a
pointer to the full log at `/var/log/androidbox-firstboot.log`.

## Published Release 1.0.20260926 (2026-09-22)

Tag `v1.0.20260926` fixes the regression that made release 1.0.20260925 land on
a bare `ubuntu@androidbox:~$` prompt. Root cause: `seed._indent` joined the
first-boot script's lines with `""` instead of newlines when embedding it in the
cloud-config block scalar, so the guest received a single-line file starting
`#!/bin/bash   # Install ...`. Bash treated the entire script as one comment,
the first-boot script exited 0 without doing anything, and no `.provisioning`
marker ever appeared. `write_files` still ran (which is why autologin worked),
but `runcmd`'s provisioning step was a silent no-op.

The indenter now keeps the line structure (`"\n".join`), cloud-init writes the
real 82-line script to `/usr/local/bin/androidbox-firstboot`, and the guest runs
it on every boot via `runcmd` until `.provisioned` exists. Progress messages are
written to both `/dev/console` and `/dev/tty1` because the launcher runs QEMU
with `-serial none`; the Ubuntu cloud image's `console=ttyS0` would otherwise
discard them. A regression test (`tests/test_seed.py`) parses the generated
`user_data` YAML and asserts the script survives the block scalar with its line
breaks intact.

## Published Release 1.0.20260927 (2026-09-23)

Tag `v1.0.20260927` addresses the case where a fixed seed still landed the guest
on `ubuntu@androidbox:~$`. Two facts line up against cloud-init semantics:

1. `runcmd` belongs to cloud-init's per-instance set, so it only runs when the
   NoCloud `instance-id` changes. `meta-data` emitted a version-less
   `androidbox-{arch}`, so a disk that had already booted once kept the result
   of its first (broken) provisioning sequence forever. `instance-id` now
   carries the seed version, and every app version refreshes the whole
   sequence. The test `test_write_seed_changes_instance_id_with_version` pins
   that.
2. `runcmd` also re-ran `systemctl restart getty@tty1.service` on the earlier
   boot, which is exactly why autologin kept working while provisioning stayed
   dead -- a red herring that made the bug look like "the script ran but did
   nothing".

`write_files` now installs `/etc/systemd/system/androidbox-firstboot.service`
(Type=oneshot, `ConditionPathExists=!/var/lib/androidbox/.provisioned`,
`WantedBy=multi-user.target`) and runcmd only enables it. That gives one
executor per boot, retries automatically when a download fails, and leaves the
older `runcmd -> script` path behind. The literal-block round trip is covered by
`test_user_data_firstboot_script_survives_parsing`, which now also asserts the
unit file and the enable command.

## Bundled Android Images (2026-09-22)

Installed builds stopped at `ubuntu login:` for three stacked reasons. The seed
and cloud-init work of 1.0.20260926/27 fixed the first two; the third only
appeared after a reboot and is fixed here.

1. The seed could not provision the guest at all (block-scalar indentation,
   version-less `instance-id`) -- already addressed.
2. The guest could not build the gbinder stack: Ubuntu noble has no
   `python3-gbinder` package. `guest/provision.sh` now installs
   `python3-setuptools` and compiles the vendored `libglibutil`,
   `libgbinder` and `python-gbinder` sources (`guest/vendor/`), best-effort with
   a warning so a failed build degrades instead of blocking the boot.
3. `modprobe binder_linux devices=binder,hwbinder,vndbinder` is not persistent.
   After a reboot the module loaded with its default names (`anbox-binder` and
   friends), so `/dev/binder` did not exist and the container logged
   `[gbinder] ERROR: Can't open /dev/binder: No such file or directory` forever.
   `guest/provision.sh` now writes
   `/etc/modprobe.d/androidbox.conf` with the same options, and the live guest
   confirmed the fix: after the reboot `/dev/binder -> /dev/binderfs/binder`
   exists, the container is RUNNING, and `androidbox status` reports
   `Session: RUNNING`, `IP 192.168.240.112` with `cage`, `zygote64` and
   `com.android.systemui` in the process list. The Android launcher renders.

Because first boot could still not reach `ota.waydro.id` on a locked-down host
(the bundled CA bundle rejected the chain:
`[SSL: CERTIFICATE_VERIFY_FAILED] unable to get local issuer certificate`), the
Android archives are now shipped inside every installer. The earlier "measured
and rejected" note above was wrong about the requirement: the Android system is
the product, so it cannot be an optional download.

`scripts/build_system_images.py` reads the same Waydroid OTA channels the client
used (`lineage/waydroid_{arch}/VANILLA.json` for the system and
`waydroid_{arch}/MAINLINE.json` for the vendor image), refuses any entry whose
SHA256 does not match the published `id`, stages `system.zip`, `vendor.zip`,
`SHA256SUMS` and `manifest.json`, and packs them onto an ext4 filesystem. The
disk is then shrunk with `resize2fs -M` and verified with `e2fsck -fn`, so it is
attached read-only by `androidbox/runtime.py` (`bootindex=2`, after the guest
disk and the NoCloud seed). A local build was inspected with `dumpe2fs` and
`debugfs`: the label survives, the filesystem is clean and the archives sit at
the filesystem root where the guest expects them.

Two host details worth remembering:

- ext4 keeps only 16 bytes of label. `androidbox-images` is 17 characters and
  `mke2fs` silently truncated it to `androidbox-image`, which would have broken
  `blkid -L` in the guest. The label is now `androidbox-img`, and
  `tests/test_branding.py` pins the guest side of that contract.
- `resize2fs` prints `... is now N (4k) blocks long.`, so the block count is
  parsed with a regex over both streams rather than the last token.

On the guest side `install_preinstalled_images()` polls `blkid -L androidbox-img`
for up to 30 seconds, mounts it read-only, runs `sha256sum --status -c
SHA256SUMS`, and unzips both archives into
`/usr/share/androidbox-extra/images`. `tools/config/__init__.py` already lists
that directory in `preinstalled_images_paths`, so `androidbox init` skips the
channel downloads entirely. Any failure falls back to the OTA path, and disks
provisioned earlier are migrated from `/var/lib/androidbox/images`.

The frozen self-test reports the bundled disk, and every CI installer check
(`--require-runtime --require-images`) now proves the images actually reached the
package: the built executable, the mounted DMG, the installed Windows copy and
the extracted AppImage.

## Camera HAL In A Live Guest (2026-11-20)

The replacement provider from `guest/camera-hal/` was installed into a real
guest and exercised from a camera app, instead of the static checks that closed
the 2026-11-10 entry above.

Observed:

- `dumpsys media.camera` reports `Number of camera devices: 1`, so the provider
  process starts, registers with `cameraserver` and enumerates its one external
  device. This is the enumeration the 2026-11-10 entry left open, and it works.
- Aperture connects to that device, `open()` succeeds and its CameraActivity
  opens, but the preview stays completely black.
- logcat is flooded with
  `Camera3-Device: Camera 0: checkInflightMapLengthLocked: In-flight list too large: <number>`.
  The reported number is far larger than any plausible request depth, which
  means the framework is counting requests and buffers that the HAL never
  completed rather than reporting real backpressure.
- CPU during the black preview: `cameraserver` about 46%, the provider process
  about 24%. Both busy, neither making progress.
- The provider's own log tag `androidbox-camera` produced no entries at all in
  that logcat window. Every `__android_log_print` call in
  `cameradevice.cpp`, `cameradevicesession.cpp` and `framesource.cpp` uses that
  tag, so either the provider binary running in the guest is not the one in
  this tree, or its logging is reaching a different buffer. Until that is
  explained, no HAL-side conclusion can be drawn from logcat alone.

Root-cause hypotheses from a code review of this tree, not yet confirmed by a
live test:

1. `flush()` returns without telling the framework anything.
   `CameraDeviceSession::flush()` (`guest/camera-hal/src/cameradevicesession.cpp:267`)
   only clears `pending_` and returns `ok()`. Camera3 requires a flush to be
   followed by an `ERROR_REQUEST` notification for every request that was in
   flight; clearing the queue silently leaves each of those requests counted as
   still in flight forever, which is exactly the shape of a growing in-flight
   list.
2. `signalStreamFlush()` does the same with a narrower scope.
   `guest/camera-hal/src/cameradevicesession.cpp:351` erases the pending
   requests for the named streams without emitting a shutter, a result or an
   error for them.
3. A failed buffer request is reported at the wrong level.
   When `requestStreamBuffer()` fails
   (`guest/camera-hal/src/cameradevicesession.cpp:392`, called from the worker
   at line 611), the session reports `ErrorCode::ERROR_BUFFER` through
   `reportBufferError()` (line 528). Camera3 counts buffers on a request and
   closes the request only on `ERROR_REQUEST`; an `ERROR_BUFFER` leaves the
   request in flight, so `numBuffersLeft` never reaches zero and the request
   never leaves the in-flight map.
4. The `CameraDevice` constructor interrupts whoever is writing the device.
   `CameraDevice::CameraDevice()` (`guest/camera-hal/src/cameradevice.cpp:18`)
   opens the loopback node with a throwaway `FrameSource` to read the sensor
   size, and `FrameSource::start()` runs `VIDIOC_STREAMON`
   (`guest/camera-hal/src/framesource.cpp:177`) before `stop()` tears it down.
   On v4l2loopback that stream-on/off pair makes the node drop its queued state
   under the live ffmpeg writer, which can leave the device formatless or the
   writer stalled for the rest of the session.
5. `keep_format` was never applied on this guest.
   `keep_device_format()` (`guest/camera-bridge.py:130`) shells out to
   `v4l2-ctl` from `v4l-utils`. `guest/provision.sh:19` now installs `v4l-utils`,
   but a guest provisioned before that line existed has no `v4l2-ctl`; the
   `OSError` is caught and only printed to stderr, so the node keeps no format
   across writer restarts. A non-zero `v4l2-ctl` exit (for example an unknown
   control) is silent for the same reason, since the call is made with
   `check=False`.

Still to be verified:

- Which provider binary the guest actually runs, and why the `androidbox-camera`
  tag is absent from logcat: check the installed `bin/hw` binary hash and the
  `logcat` buffers (`-b all`) rather than the default view.
- Whether the flood starts at the first `flush()`/`signalStreamFlush()` (Aperture
  and camera2 close and reopen streams often) or at the first failed
  `requestStreamBuffers()`; the entry that precedes the first
  `checkInflightMapLengthLocked` line decides between hypotheses 1-2 and 3.
- Whether the provider's `requestStreamBuffers` calls are being refused by
  `cameraserver` (buffer count, buffer sizes, or `ANDROID_JPEG_MAX_SIZE`), which
  would be visible on the framework side and is not visible on the HAL side.
- Whether the black preview survives a rebuild that defers the characteristics
  probe to after `configureStreams`, i.e. removing the constructor's
  stream-on/off (hypothesis 4).
- Whether `v4l2loopback` on this kernel exposes `keep_format` at all, and
  whether setting it before the first ffmpeg write keeps the format across an
  encoder restart (hypothesis 5).

## The Camera HAL After The Frame-Batch Fix (2026-11-20, later)

The provider was rebuilt with the changes that follow from the first live run and
installed into the same guest; the test that matters is whether an app's preview
shows the host webcam.

Measured after the fix:

- `dumpsys media.camera` reports the preview stream producing frames
  (`Frames produced` climbing) and a `Latest received frame` carrying
  `sensor.timestamp`, so the framework is receiving complete capture results and
  the buffers are being dequeued and handed back.
- The HAL's own log pairs one `request N got a 640x480 frame` with one
  `request N returned 1 buffers`, and no request is dropped, refused or reported
  as failed.
- The provider process stays up across app restarts with no JNI abort, and
  `Number of camera devices: 1` holds.

Changes in this build:

1. One frame now answers every request waiting for it instead of one request.
   The loopback device runs at the bridge's frame rate, which is below the rate
   the framework submits requests at; serving one request per frame left the rest
   queued, and every dropped request made the framework submit another.
2. `CachedBuffer` duplicates the descriptors in the framework's reply before
   caching them and closes its own copies, so a cached handle never outlives the
   descriptor it was built from.
3. `flush()` and `signalStreamFlush()` answer every request they drop with
   `ERROR_REQUEST`; `flush()` used to clear the queue silently.
4. `AHardwareBuffer_createFromHandle` takes the handle over on success
   (`semantics = 2`, GraphicBuffer's `TAKE_UNREGISTERED_OWNERSHIP`), so the
   `free(handle)` that followed it was a double free and now only happens on the
   failure path.
5. RGBA rows are written with `description.stride * 4` bytes of pitch: `stride`
   is in pixels and a mapped RGBA row is four bytes per pixel.
6. `FrameSource::queryFormat()` waits for the writer's format instead of
   treating `EINVAL` as fatal, and `CameraDevice` reads the size with
   `VIDIOC_G_FMT` only, so its probe no longer starts and stops the stream under
   the bridge.
7. The init service declares no capability set and no RT ioprio, both of which
   init cannot resolve in this image and which made it refuse to start the
   service.
8. `v4l2loopback` loads with `exclusive_caps=0` and the bridge pins
   `keep_format=1`, so the node announces capture before a writer opens it and
   keeps its format across an encoder restart.

Still not working, stated plainly: the preview does not show the webcam. With
the provider painting a stream that the framework reports as produced, the
remaining suspect is the path from the HAL's buffer to the compositor, not the
capture path. The `checkInflightMapLengthLocked` warnings also continue, which
means the framework still counts requests the provider considers answered; that
discrepancy has to be understood before the preview can be called fixed.

One more finding from the same run, fixed in this build: `Camera3-Stream:
returnBuffer: Stream 0: timestamp ... is not increasing` repeated for every
frame. A single captured frame answers several requests, so all of them carried
the frame's own timestamp and Camera3 refused every buffer after the first. Each
delivered result now advances the sensor timestamp by 1 ms and the shutter and
`sensor.timestamp` metadata carry the same value; the error is gone from logcat,
but the preview is still black, so it was a real defect rather than the only one.

## The Camera HAL Buffer Path (2026-12-15)

The entries above measured a provider that reported frames and still showed a
black preview, with `checkInflightMapLengthLocked: In-flight list too large`
filling logcat. A rewrite of the buffer path, traced through the framework side
of Android 13 (`frameworks/av/services/camera/libcameraservice/device3`), says
why, and this entry records what changed and how far it is verified.

What the framework does, and why this HAL was on the wrong branch of it:

- `AidlCamera3Device::initialize()` sets `mUseHalBufManager` from
  `ANDROID_INFO_SUPPORTED_BUFFER_MANAGEMENT_VERSION` in the static
  characteristics. The session did not advertise that tag, so the framework kept
  managing the buffers itself and attached them to every `CaptureRequest`; the
  session ignored those handles and called
  `ICameraDeviceCallback::requestStreamBuffers` instead, which the framework
  answers with `FAILED_ILLEGAL_ARGUMENTS` in that mode. No buffer was ever
  filled, no `CaptureResult` was ever sent, and every request stayed in the
  framework's in-flight map — which is exactly the flood above.
- Advertising the tag (the first attempt at a fix) moves the framework onto the
  HAL buffer manager, and that path has a worse failure mode: the framework
  answers `requestStreamBuffers` by dequeuing the app's surface
  (`Camera3OutputStream::getBufferLockedCommon` → `Surface::dequeueBuffer`) on
  the *HAL's* binder thread, with no timeout, so a client that holds its buffers
  leaves the HAL blocked inside a binder transaction. Backtraces of both
  processes in a live guest confirmed it: the provider's worker sat in
  `BpCameraDeviceCallback::requestStreamBuffers`, and `cameraserver` sat in
  `BpGraphicBufferProducer::dequeueBuffer`; the client's disconnect then hung in
  `Camera3Device::waitUntilDrained`, which held `CameraService::mServiceLock` and
  made every later `open()` fail with `Too many other clients connecting`.

What the session does now:

1. The characteristics no longer advertise HAL buffer management, so the
   framework attaches the buffers to each request.
2. `processCaptureRequest()` duplicates the descriptors of every attached
   `outputBuffers` entry into the queued request (`CachedBuffer`), and
   `fillStreamBuffer()` fills that handle — JPEG for a BLOB stream, RGBA for the
   rest — exactly as `CaptureRequest.aidl` specifies. AOSP's own external camera
   HAL fills request buffers the same way.
3. The acquire fence is carried into `AHardwareBuffer_lock()`, which takes it
   over, and a fence no lock consumed is closed with the queued request.
4. The result returns each buffer with `bufferId = 0` and no handle, because in
   this mode the framework matches a returned buffer by frame number and stream.
5. `requestStreamBuffers` is gone from the session; a request that arrives with
   no buffers at all is answered with `ERROR_REQUEST`.

Packaging: `guest/provision.sh` already installed the three files this needs
(binary, VINTF manifest, init `.rc`), and the release workflow already built the
provider on an aarch64 runner and carried it into every aarch64 package. Two
gaps in that chain are closed here: the manifest declared AIDL version 2 (the
HIDL version the binary's file name comes from) instead of the version 1
`build.sh` generates, and nothing verified that the provider reached the
installer at all. `androidbox/bundled.py` now checks the bundled provider's ELF
class, and every aarch64 job in the desktop workflow passes
`--require-camera-hal` to `scripts/verify_frozen.py`, so a package that loses the
provider — or ships a 32-bit one — fails the build instead of shipping.

Verification status, stated plainly: the HAL compiles cleanly (90 translation
units, only two pre-existing `-Wsign-compare` warnings in `jpeg.cpp`), the unit
suite and `ruff` pass, and the buffer-path contract is pinned by
`tests/test_camera_hal.py`. **The end-to-end behaviour in a live guest is not yet
measured for this build**; that now happens by installing a CI package and
looking at a camera app, rather than by booting a scratch VM on the build host.

## The Camera HAL Fill Path Follows the Buffer, Not the Stream (2026-12-16)

The entry above put the session on the framework's attached buffers. Reading the
fill path against what the framework allocates turned up three defects that would
have survived that fix and shown up as a broken picture rather than a missing one.

1. Every non-BLOB stream was filled as if its buffer were RGBA8888. An
   IMPLEMENTATION_DEFINED stream - which is what the framework uses for a preview
   surface - does not say what its buffer holds; the framework picks the gralloc
   format, and for a camera stream that is usually YUV. Writing an RGBA image into
   a YUV buffer produces colour noise, and no amount of correct buffer plumbing
   makes that preview work. The fill path now reads the layout from the buffer
   itself with `AHardwareBuffer_describe()` and dispatches on it: BLOB becomes
   JPEG, YUV 4:2:0 (both `AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420` and gralloc's YV12)
   is written plane by plane through `AHardwareBuffer_lockPlanes`, RGBA keeps the
   existing row-wise copy, and anything else is refused with a log line naming the
   format instead of being filled with the wrong layout.
2. The static characteristics advertised `YCbCr_420_888` while
   `streamIsSupported()` refused it, so an app that asked for the format the HAL
   advertised got a configure failure. `convertYu12ToYuv420()` now writes all three
   planes through the per-plane row and pixel strides the lock reports, so the
   format is accepted and filled. A test holds the two lists together: every format
   the characteristics advertise must be accepted by `streamIsSupported()`.
3. Both lock calls were handed the fence the queued request owns.
   `AHardwareBuffer_lock` and `AHardwareBuffer_lockPlanes` close the fence they are
   given, so the request's own descriptor number was closed underneath it and the
   request's destructor then closed whatever descriptor had reused the number. A
   duplicate is handed to each lock instead, and a lock that refuses the buffer
   closes its own duplicate.

Two smaller guards came with it: a BLOB stream is filled as JPEG even if its
buffer describes as something else (the stream's declared format is authoritative
there), and a handle that carries no format metadata at all - it describes as
format 0 - falls back to the stream's declared format and says so in the log,
rather than leaving every buffer empty.

Verification for this change is static and structural: the HAL builds warning-free
under the NDK (`-Wsign-compare` warnings remain only in `jpeg.cpp`, as before), and
`tests/test_camera_hal.py` pins the format contract in both directions. **The
behaviour in a live guest is still unmeasured for this build**, as recorded in the
entry above; it is being checked by installing a CI package.

## The Pixel Converters Run On The Build Host (2026-12-16)

Every other part of the provider needs a booted guest to mean anything, but
`guest/camera-hal/src/pixels.cpp` includes no Android header: it turns a YU12
frame into the layout of an output buffer. `guest/camera-hal/tests/pixels_test.cpp`
compiles it with the host compiler and checks the bytes it writes, and
`tests/test_camera_hal_pixels.py` runs that check as part of the unit suite (it
skips where no C++ compiler exists).

What it pins, and why each one is a defect that would otherwise only be visible
as a bad picture:

- a planar copy is exact, including the last row and column, so a row-stride
  mistake cannot silently drop them;
- chroma written into an interleaved (NV12-shaped) plane lands on the correct
  bytes for a pixel stride of two, and the padding past the end of each row is
  left untouched;
- an eight by eight frame into a four by four buffer averages two by two luma
  blocks, which is what makes a downscaled preview look like a picture instead
  of a mosaic of one pixel in four;
- the RGBA path returns the value the limited-range conversion actually
  produces for neutral input, with an opaque alpha;
- a missing plane or an empty frame is refused rather than written through.

The first run of the test found two things: the interleaved plane in the test was
exactly full, so its "padding" assertion was reading real samples (the buffer now
has a stride wider than its samples need, as a gralloc buffer does), and the RGBA
expectation was off by one - luma 126 converts to 128, not 127, because the
conversion adds 128 before shifting. The converter was right both times; the
expectations were not, which is exactly what a test written from the other side
of the arithmetic is for.

## The Provider Builds Warning-Free (2026-12-16)

The previous entries recorded two `-Wsign-compare` warnings in `jpeg.cpp` as
pre-existing and left them alone. They are gone: the block position is cast to
unsigned before it is compared against the valid size, so the comparison is
between two unsigned values instead of converting the int into a huge unsigned
one. The unused `sensorWidth_`/`sensorHeight_` fields are now used for what they
were collected for - one line at session start naming the size the
characteristics report and the size the loopback device actually carries, which
is the difference that shows up as a stretched preview.

`./build.sh` now produces zero warnings, and
`tests/test_camera_hal.py::test_pixel_converters_build_without_warnings` keeps it
that way for the translation units that compile on the host.

## The Metadata Blob Is Checked On The Build Host (2026-12-16)

`guest/camera-hal/src/metadata.cpp` writes the `camera_metadata` blob the
framework parses with libcamera_metadata - a 48 byte header, a 16 byte entry
table, and a data region for values wider than four bytes. Like the converters it
includes no Android header, so `guest/camera-hal/tests/metadata_test.cpp` builds
it on the host and checks the bytes (run by
`tests/test_camera_hal_host.py`).

What it pins: an empty blob is a header and nothing else; a value of four bytes
or fewer stays inside its entry and spills nothing; three int32 values spill into
the data region at an eight byte boundary with the entry holding the offset; the
table is sorted by tag; every value comes back out of a `MetadataView` unchanged
and a tag read as the wrong type answers with the caller's fallback rather than
reading the payload at another type's stride; `copyTo` preserves both the value
and the type, which is what lets a capture result echo the settings the framework
sent; and a truncated blob is refused or at worst still safe to query.

One assertion in the first version of the test was itself wrong - a loop that
claimed to check an entry's type while comparing a tag it had already ruled out -
and it was removed rather than made to pass.

## Declared Keys And Written Keys (2026-12-16)

Two cross-checks between what the provider writes and what it advertises turned
up three real defects, all of the same shape: a tag that travels in a blob the
framework validates against a list the provider publishes, and that the list did
not contain.

- `ANDROID_CONTROL_AE_STATE`, `ANDROID_CONTROL_AWB_STATE` and
  `ANDROID_JPEG_SIZE` were written into every `CaptureResult` without being
  listed in `ANDROID_REQUEST_AVAILABLE_RESULT_KEYS`. Camera3 checks each result
  entry against that list and rejects the whole result when one is missing from
  it, so those three tags were enough to lose every frame the HAL produced while
  its own log said the frames had been delivered. `ANDROID_JPEG_SIZE` also had to
  leave the request list, where it had been put by mistake: it is a result key,
  the HAL is never asked for it.
- `ANDROID_CONTROL_AE_TARGET_FPS_RANGE` is set in the default request settings
  but was not listed in `ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS`, so the template
  the HAL hands out advertised a key the provider never said it understood.

`tests/test_camera_hal.py` now holds both directions: every tag the session
writes (including the settings it echoes into the result) has to be a declared
result key, every tag it echoes has to be a declared request key, and the
characteristics and default settings have to stay within the lists they publish.

One deviation is left alone deliberately, and recorded here so it is a decision
rather than an oversight: `ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS`
contains an entry for the BLOB format, which the CDD describes as list-of-non-JPEG
territory, and the stall durations carry a zero for the non-JPEG formats. The
framework currently accepts all of it - a live guest enumerated the camera and
parsed all 54 metadata entries - so changing layout the camera initialisation
already accepts is not worth the risk of a regression that would be invisible
without a guest to test in. It is the first thing to revisit if frame rate
handling turns out to be wrong.

## Request Templates (2026-12-16)

A third defect of the same family, found by reading the settings builder against
the templates the framework asks for: only `STILL_CAPTURE` got a capture intent
of its own, so a `VIDEO_RECORD` request was answered with the preview intent and
a `MANUAL` one was answered with it too. 3A treats a recording differently from a
viewfinder, so the intent is now derived per template, with `PREVIEW` as the
default and `ZERO_SHUTTER_LAG` - a capability this provider does not advertise -
left on that default rather than claimed.

## Per-Frame Logging Is Thinned Out (2026-12-16)

The provider logged two debug lines per request. At a preview's thirty frames a
second that is sixty lines a second, which rolls logcat's ring buffer inside a
minute and buries the one line that matters when no picture appears - the app's
or the framework's own error. Both per-frame lines now share a counter: the first
five frames are logged one by one, because that is where an opening failure
shows, and after that one line every sixty frames reports that the session is
still delivering without the flood. An error from `processCaptureResult` is not
throttled; failures are always worth a line.

## One Rule For "Can You Do This Stream?" (2026-12-16)

`ICameraDevice::isStreamCombinationSupported` is what the framework asks before
it configures anything, and it answers on the app's behalf: a yes there lets the
framework pick a size, and no lets it pick another. It returned `true` for every
combination, so an unsupported size travelled on to `configureStreams`, which
refused it with `EX_ILLEGAL_ARGUMENT` - surfacing to the app as a configure error
with nothing to act on.

The rule now lives in one place (`guest/camera-hal/src/streamsupport.{h,cpp}`):
an output stream, unrotated, in an advertised format, at an advertised size, in
NORMAL_MODE. The session configures by it and the device answers the framework's
question by it, so the two can no longer disagree. The format constants the
session used to keep privately moved there with it; the one it still needs for
the fill path stayed behind, and the dead copy the compiler pointed at was
removed rather than silenced.

## The Build Cache Is Not The Guest's (2026-12-16)

The provider's build directory holds two things that belong to the machine that
built it: the NDK download cache under `.deps`, which is gigabytes, and the
object files and generated AIDL stubs under `build/`. Both used to travel.

- `packaging/desktop.spec` collected the checkout's `guest` tree directly, so a
  packaging run on a machine where the provider had been built bundled the NDK
  cache into the application: the local DMG came out at 2.2 GB against the
  273 MB it is without it. The tree is now staged through
  `scripts/runtime_payload.stage_guest_tree`, which drops `.deps`, `obj`, `gen`
  and `__pycache__` and keeps everything `provision.sh` installs.
- `androidbox/seed.py` writes the same tree into the seed ISO on every launch,
  and its filter only dropped `__pycache__`. With the cache present the payload
  took minutes to build - a hang, from the caller's side - and the guest then
  unpacked gigabytes it never reads. The filter now prunes the same paths, and
  building the payload archive went from over five minutes to under a second on
  the machine that had built the provider.

CI never showed either symptom only because its packaging job downloads the
provider binary as an artifact and never has a `.deps` directory to ship. That is
a coincidence of the pipeline, not a property of the code.

`tests/test_packaging_payload.py` holds the staging helper to that shape and
`tests/test_seed.py` checks the archive leaves the caches behind while keeping
the provider binary.

With those two fixed, the locally built Apple Silicon installer was produced with
the CI recipe and the bundled provider verified inside the mounted image:
`AndroidBox-1.1.20261120-macOS-arm64.dmg`, 273 MB, ELF class 2, built from
`211b9a4`.

## Three Contracts Re-Read Rather Than Assumed (2026-12-16)

Before hunting further, three things the provider depends on were checked against
the checked-in AIDL and the guest's own mount code instead of being remembered:

- **The vendor overlay is consumed.** `provision.sh` installs the provider into
  `/var/lib/androidbox/overlay/vendor`, and `tools/helpers/images.py` mounts an
  overlay with `overlay/vendor` as a lower directory over the container's
  `rootfs/vendor`. The paths line up because `tools.config.defaults["work"]` is
  `/var/lib/androidbox`, so the install is not inert - worth confirming, because
  a provider that lands nowhere looks exactly like a provider that is broken.
- **`CaptureResult.result` carries only serialized metadata.** `CameraMetadata`
  has a single `metadata` byte array in this AIDL version; there is no `settings`
  field to fill in and the result the session builds is complete.
- **A missing release fence is legal.** `StreamBuffer.aidl` says the HAL must
  either set a valid release fence or leave it null to transfer ownership
  immediately on `processCaptureResult`. The session fills buffers with CPU
  writes and unlocks them before returning the result, so null is right rather
  than an omission.

One diagnostic was added instead of a fix: the first time a stream is filled, the
provider logs what was asked for against what the framework actually allocated -
`stream 0: asked for 640x480 format 0x23; the buffer is 640x480 format 0x23
stride 640, 1 layer(s)`. A black preview is nearly always those two disagreeing,
and until now neither side of the comparison was in the log.

## Still Capture Was Producing A File No Decoder Would Open (2026-12-16)

The JPEG encoder had never been decoded by anything but itself. Compiling
`jpeg.cpp` on this machine and handing its output to Pillow - a real libjpeg -
found three defects in the bitstream, in increasing order of severity:

- **The quantisation table segment was one byte short.** Its length field said
  sixty-six bytes while sixty-seven were written, because the table-info byte was
  not counted. A decoder that trusts the length lands in the middle of the next
  marker.
- **The DC luminance table described eleven codes but carried twelve values**, so
  the twelfth difference category had no code at all.
- **Both AC tables were shifted by one entry.** They were written without the
  unused first slot, which moved every count down a length and left the final
  count describing fifteen-bit codes. That is an invalid prefix code, and
  libjpeg rejected the whole image rather than decode it.

Each is invisible to a round trip through the encoder's own tables: the writer
and reader agreed with each other and disagreed with the format. The check in
`tests/test_camera_hal_host.py` therefore decodes the encoder's output with
Pillow and asserts that a left-to-right ramp survives as one; the C++ test alone
only proves the segment structure is walkable. After the fixes a real decoder
returns the frame with its quadrants and gradient intact.

## The Colour Matrix Against A Second Opinion (2026-12-16)

The same discipline the JPEG work forced: a check that only compares the code
with numbers derived from the formulas it implements cannot see a formula that is
wrong for every input. The RGBA conversion accepted a flat grey frame and every
colour matrix produces grey from neutral chroma, so a swapped U and V would have
passed.

`pixels.cpp` now writes a 64x48 frame and the conversion it produced, and
`tests/test_camera_hal_host.py` recomputes the conversion in floating point from
the limited range BT.601 formulas and compares all 3,072 channels. The largest
difference allowed is one unit - the provider works in fixed point - and the
frame has to visit saturated colours, so a conversion that quietly greyed the
image would fail too.

The test was checked against a deliberate defect rather than trusted: swapping U
and V in `yuvToRgba` makes both the C++ colour cases and the independent
comparison fail, and restoring it makes them pass again.

## Two Required Characteristics Were Missing (2026-12-16)

An application reading the advertised characteristics of a backward compatible
camera is entitled to assume a fixed set of them exists. Nothing enforces it at
runtime: the framework simply reports nothing for a key the provider never wrote,
and `CameraCharacteristics.getFocalLengths()` or `.getSensorPhysicalSize()`
returns null. Two of them were missing here - the focal lengths and the physical
size - along with the minimum focus distance and the colour filter arrangement,
which third party camera applications read for the field of view and for the
demosaic they assume.

All four are now written, and `tests/test_camera_hal.py` carries the list of
characteristics a backward compatible camera must provide and asserts every one
of them is written. Removing any single one fails that check; the list is the
documentation of what the provider promises.

## A Starved Frame Source Failed One Request Per Second (2026-12-16)

When the loopback device has nothing to give, the worker timed out after a second
and failed the request it was holding. Everything queued behind that request was
going to fail in the same second anyway, but each one waited its own second for
its own timeout. The framework keeps submitting while a queue drains at one
request per second, so its in-flight list grows until it is full and the camera
application is left talking to a device that has stopped answering - which looks
like a hung camera rather than a missing frame.

The timeout branch now fails the whole backlog at once, with one WARN naming the
count and the newest frame number. `tests/test_camera_hal.py` asserts the branch
takes the queue and reports every request in it.

Also confirmed while looking: `set_permissions()` in `tools/actions/container_manager.py`
chmods `/dev/video*` to 777 before the container session is created, so the
provider - which runs as `system`, not as `cameraserver` - can open the loopback
node, and `configureStreams` advertises `CPU_READ_OFTEN | CPU_WRITE_OFTEN` as the
producer usage, which is what lets a CPU-filled buffer be locked at all.

## One Command For The Evidence (2026-12-16)

Telling a camera that does not work from a camera that was never installed needs
four facts from four places: whether the provider landed in the vendor overlay,
whether Android started it and enumerated a device, whether the loopback node
carries a format the provider can read, and what the provider logged while
requests were being served. Asking for them one command at a time is how a
report loses the one that mattered.

`scripts/camera_report.py` collects all four over adb against a running guest and
prints one report; `--save` writes it to a file. On a machine with the packaged
application the adb it ships is used automatically, so the command is

    python3 scripts/camera_report.py --save camera.txt

It only reads. Each probe is allowed to fail on its own - no adb, no device, no
provider, an empty `dumpsys` - and reports why instead of raising, because the
script is most needed when the guest is half broken. `tests/test_camera_report.py`
drives it against a stub adb for exactly those cases.

## The Report Also Says What It Means (2026-12-16)

A pile of evidence still leaves the reader to decide which line explains the
others. `scripts/camera_report.py` now ends with a conclusion built from one
deciding fact per stage of the pipeline, in the order the pipeline can fail:

- the provider is absent from `/vendor` - it is looked for by the name of the
  file that has to be there, not by the word "camera", so the probe's own
  "(nothing matching)" cannot be mistaken for a provider;
- Android enumerates no device - the provider is installed but cameraservice was
  given nothing, which points at the init service or the VINTF manifest;
- no frame reached the provider - the loopback node is not being written;
- a frame arrived but the buffer could not be written - the usage flags the
  stream was configured with against what gralloc allocated;
- a device exists and frames are being delivered - the pipeline carries data, so
  a black preview is the application.

When adb cannot reach the guest at all it says that instead of reporting five
guesses, and when nothing in the log names a failure it says so rather than
inventing one. Each rule is decided by one section, so the conclusion can be
checked against the evidence above it.

## A Fixed Focus Lens That Claimed To Focus (2026-12-16)

`ANDROID_CONTROL_AF_AVAILABLE_MODES` offered OFF and AUTO while every result
reported `AF_STATE_INACTIVE`. An application reads the advertised modes, picks
one, and waits for the matching state: with AUTO selected and INACTIVE reported
forever, an app that keeps the shutter disabled until
`AF_STATE_FOCUSED_LOCKED` arrives never lets a picture be taken.

The loopback camera has no lens to move, so OFF is now the only mode offered -
which is also what the reference external camera HAL advertises for exactly this
kind of device - and INACTIVE is the state the documentation pairs with it. The
test asserts the two agree, so a future mode cannot be added without the state
that goes with it.

AE and AWB were already consistent: both report CONVERGED, so an application that
waits for exposure and white balance to settle before capturing proceeds.

## Requests Left Over From The Previous Configuration (2026-12-16)

`configureStreams` replaced the stream table and left the queue alone. Requests
still queued at that moment carry the ids and buffers of the configuration that
just went away: delivered against the new table they would be matched to streams
that no longer exist, or - worse - written into a buffer sized for the old stream
with the geometry of the new one. They are now answered with ERROR_REQUEST, which
is also what keeps them out of the framework's in-flight list when the camera is
reopened.

The same call sites turned up a second habit worth removing: answering those
requests while holding the session's own mutex. `flush()`, `signalStreamFlush()`,
`configureStreams()` and the drop-oldest path in `processCaptureRequest()` all
reported from inside the critical section, so the session's lock waited on the
framework. All four now empty the queue under the lock and answer it after
releasing it, and a test asserts no `reportRequestError` call can appear inside a
`std::lock_guard` block in those functions - checked by mutation as well as by
passing.

## A Stream That Ended Was Never Reconnected (2026-12-16)

The frame worker left its loop on the first `DQBUF`, `QBUF` or `poll` failure and
returned. Nothing restarted it. The loopback device is torn down and recreated
whenever the bridge restarts its encoder - which happens every time it reconnects
to the host - so the reader was left holding descriptors for a node that no longer
existed, the session stayed alive, and the preview stayed black until the
application closed and reopened the camera. The writer was healthy again by then
with nobody reading it, so nothing in the log pointed at the cause.

The worker now pumps, tears the stream down, waits a second and reconnects, and
says so in the log. A failed reconnect waits before trying again rather than
spinning in a vendor process. The test asserts the order - disconnect before
connect - and that the failure path waits, and was checked against a mutation
that removes the reconnect and one that retries without waiting.

## Photographs Were Stored On Their Side (2026-12-16)

`ANDROID_JPEG_ORIENTATION` was read by nobody. The result always echoed zero, and
the encoder always wrote the frame exactly as it arrived. The tag is the way an
application says how the sensor was held; the provider, not the application, is
what turns the picture. A phone held upright produces frames whose memory is
landscape, so every portrait photograph came out rotated ninety degrees in a
gallery - and no log line anywhere would have suggested it.

The request's orientation is now read once, snapped to a quarter turn, applied by
the encoder (`rotateYu12`, luma and both chroma planes, dimensions swapped for
odd quarter turns) and echoed back in the result. The pixel test checks all four
rotations against a frame that is asymmetric in size and content - a quarter turn
that goes the wrong way looks correct on a square test frame - and the JPEG test
checks that the stored dimensions follow the rotation. Both were checked against
mutations: dropping the rotation and leaving it unsnapped are each caught.

## An Error Closed The Frame But Kept Every Buffer (2026-12-16)

`reportRequestError()` sent `notify(ERROR_REQUEST)` and nothing else. The AIDL
contract for a request that never produced a frame is explicit: the notification
closes the frame, and then **all** of its output buffers must be returned with
`BufferStatus.ERROR`. Without them the framework never returns storage to the
application's surface queue, so after the first starved request there is nothing
for the next request to submit - which looks like a camera that worked for a
moment and then stopped.

Errored requests now return every attached buffer, with empty metadata and
`partialResult = 0` because the result contains buffers only. A buffer that was
never written carries its acquire fence out as the release fence; returning a
null fence would let the framework reuse storage that the previous writer may
still own. The same helper covers a stream id that is no longer configured and a
buffer the fill path could not produce, so no branch can drop a buffer silently.

The request template was also incomplete against its own advertisement:
`ANDROID_CONTROL_EFFECT_MODE`, `ANDROID_CONTROL_SCENE_MODE` and
`ANDROID_SCALER_CROP_REGION` were in `AVAILABLE_REQUEST_KEYS` but absent from
`buildDefaultRequestSettings()`. They are present now, with the crop set to the
full active array, and a test compares the advertised keys with the template so a
new key cannot be advertised without a default. Both fixes were checked against
mutations that remove the error result and the crop default.

Finally, the provider's empty `getCameraIdList()` was checked against the AIDL
contract rather than memory: external cameras must be announced through the
status-change callback **and must not be listed** - only BACK and FRONT cameras
belong in that list. The implementation was already right; a test now pins the
rule and reads the contract to say so.

## A Second Open Stole The Camera, And Targetless Requests Invented Buffers (2026-12-16)

Two more contract mismatches came out of reading the device/session AIDL rather
than guessing at what the framework would tolerate.

`CameraDevice::open()` closed the previous session when the camera was already
open. The contract says `CAMERA_IN_USE`; closing the live session instead takes
the camera away from an application that is still using it, which is exactly what
the framework's resource arbitration exists to prevent. A second open now fails
without touching the first session, and the weak session handle still allows a
new open once the old session is gone.

`processCaptureRequest()` turned a request with no output targets into one buffer
per configured stream, with empty handles. Applications legitimately submit such
requests to run 3A before a capture; the result was an `ERROR_BUFFER` for every
stream, for buffers the framework had never submitted. Targetless requests now go
through the normal shutter-and-metadata path with no output buffers. Both were
checked against mutations that restore the old behavior.

## Errors The Camera Service Can Actually Classify (2026-12-16)

Several AIDL methods answered with a generic binder exception where the contract
names a service-specific camera status. `getCameraDeviceInterface()` returned
success with a null interface for an unknown name, which tells the framework a
camera exists and leaves it holding nothing it can call; it now returns
`ILLEGAL_ARGUMENT`, including for a device name left over from a hotplug.
`setCallback()` now rejects a null callback the same way.

The device and session methods were converted as a group: physical
characteristics on a non-logical camera, unsupported torch/injection/offline
operations and malformed stream configurations now return the
`ILLEGAL_ARGUMENT` or `OPERATION_NOT_SUPPORTED` that CameraService dispatches on,
instead of an unknown binder exception. `processCaptureRequest()` distinguishes a
request made before configuration (`ILLEGAL_ARGUMENT`) from one made after close
(`INTERNAL_ERROR`, the only method the contract still allows to succeed).

A test keeps the AIDL-facing sources free of generic exceptions, so a future
method cannot quietly reintroduce an error the camera service cannot classify.

## The External Camera Contract, End To End (2026-12-16)

A read-only audit of the checked-in AIDL found defects that only appear when the
framework reuses a buffer, flushes a session, changes a stream, or asks for a
non-default photograph. They were fixed together because they share the same
request lifecycle:

- `StreamBuffer.bufferId` references are now cached by `(streamId, bufferId)`.
  The first handle is retained, later id-only requests copy it, per-request
  acquire fences are still honoured, `cachesToRemove` is applied, and removing a
  stream or closing the session retires its cache.
- The worker is now the only thread that calls `processCaptureResult`. Normal
  results and errors therefore cannot race or overtake an older frame. Queue
  overflow marks the backlog failed in place instead of reporting a newer error
  ahead of the request the worker already owns.
- `flush()`, `configureStreams()` and `close()` mark both queued and worker-owned
  requests failed, wake an interrupted frame wait, and wait for the worker to
  return every accepted request and buffer. A cancellation generation is captured
  before the worker checks request state, closing the lost-wakeup window where a
  flush could otherwise still sleep for the full frame timeout.
- `signalStreamFlush()` ignores stale configuration generations. It no longer
  turns a hint about one stream into `ERROR_REQUEST` for every stream in the
  request; `configureStreams()` is the ordered quiescence point.
- Empty request settings repeat the last submitted settings, the first empty
  request after configuration is rejected, nonzero FMQ settings are rejected
  because this session offers no FMQ, and targetless errors stop after
  `ERROR_REQUEST` instead of emitting an empty result.
- Every session method except `close()` and `repeatingRequestEnd()` rejects calls
  after close with `INTERNAL_ERROR`. Unsupported MANUAL, ZSL and vendor templates
  now return `ILLEGAL_ARGUMENT` instead of automatic preview defaults.
- The stream-combination query and `configureStreams()` share one rule again. It
  enforces the advertised normal-mode limit of three total outputs and one BLOB.
  `ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS` is `[3, 0, 1]`: three normal-mode
  outputs, no constrained-high-speed outputs, one stalling stream.

The frame path was hardened at the same time. V4L2 `bytesperline` is carried in
`Frame::stride` and used by JPEG, YUV and RGBA conversion. Any width, height,
fourcc or stride change requeues the dequeued buffer and reconnects before it is
converted; a smaller format is just as unsafe as a larger one. Non-YU12, odd, short
and out-of-range frames are rejected instead of being read as planar YU12.
`munmap()` uses each buffer's queried length rather than zero, and reconnecting
retires an unpublished frame so old planes cannot be relabelled with a new format.

Still capture now reads `ANDROID_JPEG_QUALITY` as the byte tag it is, scales to the
configured BLOB stream dimensions before encoding, and writes the CameraBlob
transport header. The bridge's `yuv420p` is limited-range BT.601 while JFIF JPEG is
full-range, so the encoder expands Y 16..235 and Cb/Cr 16..240 before the DCT; a
decoded black/white check guards against crushed contrast. The characteristics
advertise only the zero thumbnail size, because the encoder has no thumbnail path.
JPEG request controls are echoed in the result, and `CONTROL_MODE_OFF` reports
AE/AWB INACTIVE rather than CONVERGED.

YUV output no longer merely relabels the webcam's limited-range BT.601 bytes. It
converts through RGB to the requested BT.601/BT.709 matrix and full/limited range;
UNKNOWN uses the dataspace recommendation of BT.709 at 720p and above. Host C++
checks cover the primary colours in BT.601, BT.709 and limited range. RGB_888 is
no longer accepted by the four-byte RGBA writer, which would overrun it.

Finally, upscaling no longer leaves black stripes: when several output pixels map
to one source pixel, the source range is forced to contain at least one sample in
both the YUV and RGBA converters.

Verification for this round:

- `QT_QPA_PLATFORM=offscreen .venv/bin/python -m unittest discover -s tests -p
  "test_*.py"`: 545 tests, OK (one Windows-only test skipped).
- `tests.test_camera_hal_host` plus `tests.test_camera_hal`: 68 tests, OK; this
  compiles and runs the host-side pixel, metadata and JPEG checks.
- `ANDROIDBOX_HAL_SKIP_DOWNLOADS=1 bash guest/camera-hal/build.sh`: NDK r26c build
  succeeded with no reported compiler warnings.
- `.venv/bin/python -m ruff check .`: no findings.

No guest was booted for these checks. Live provider enumeration and a real camera
application receiving frames remain the acceptance test; the command for that
evidence is still `python3 scripts/camera_report.py --save camera.txt`.

## Reopening The Camera And Reentrant Provider Callbacks (2026-12-16)

Two lifecycle defects remained after the request/buffer audit. `CameraDevice`
kept a weak reference to its session and treated every live weak reference as an
owner. A closed session whose binder proxy the framework had not dropped yet
therefore made the next `open()` return `CAMERA_IN_USE`, breaking applications
that pause, close and resume the camera. The device now asks the session for its
closed state and replaces only a closed session; a genuinely open one still
returns `CAMERA_IN_USE` without being stolen.

`CameraProvider::setCallback()` also announced the external camera while holding
the provider mutex. The announcement is a synchronous binder call into
CameraService, which may re-enter the provider before returning. The callback is
now copied under the lock and invoked after releasing it; only the small
"announced" bookkeeping step takes the lock again.

`scripts/camera_report.py` gained a binder-service probe. Installed files alone
cannot distinguish a provider that init never started from one that registered
but announced no device, so the report now checks `service list` for
`android.hardware.camera.provider.ICameraProvider/external/0` and says explicitly
when the files are present but the service is not registered.

Verification for this round:

- Full unittest suite: 547 tests, OK (one skipped).
- Camera host/contract tests: 70 tests, OK.
- NDK r26c HAL build: exit 0, no reported warnings.
- Ruff: no findings.

No guest was booted. The end-to-end acceptance evidence is still outstanding.

## Buffer Safety And Non-Blocking Camera Open (2026-12-16)

The next audit found one startup-latency defect and several buffer-lifecycle
defects. `CameraDeviceSession::start()` called `FrameSource::start()` on the
CameraService binder thread, and the frame source synchronously polled
`VIDIOC_G_FMT` for up to 30 seconds while waiting for the bridge to publish a
format. A normal boot/open race could therefore stall camera open for half a
minute. Frame-source startup now launches its worker immediately; the worker owns
connect/retry, `queryFormat()` performs one non-blocking attempt, and the worker
waits one second between retries. The running flag is atomic because `stop()`
writes it from the session thread. Session startup is single-use, rejects calls
after close, and stops the frame source if creating the session worker fails.

The JPEG path also locked a BLOB buffer and returned it without calling
`AHardwareBuffer_unlock`, which could prevent the framework from consuming a
captured image. BLOB buffers are now unlocked after the JPEG and transport header
are written. A successful lock with a null mapping is released without closing
the already-consumed acquire fence, and a successful YUV lock with too few planes
is unlocked rather than treating the fence as still owned by the caller.

Before writing, the fill path now rejects gralloc descriptors smaller than the
requested stream, RGBA rows shorter than the requested width, and YUV planes
whose data pointers, luma pixel stride, or row/pixel strides cannot hold the
requested layout. A BLOB stream given a non-BLOB buffer fails instead of writing
the JPEG transport header into pixel memory.

`scripts/camera_report.py --save` now appends its verdict to the saved report, so
a downloaded `camera.txt` includes both the raw probes and the conclusion.

Verification for this round:

- Full unittest suite: 558 tests, OK (one skipped).
- Camera host/contract tests: 80 tests, OK.
- NDK r26c HAL build: exit 0, no reported warnings.
- Ruff: no findings.
- Fresh AIDL/framework and frame/provisioning/packaging audits: no remaining
  concrete P0/P1 findings after the startup-latency fix.

No guest was booted. Enumeration in `dumpsys media.camera` and frames in a real
camera application remain the outstanding end-to-end acceptance evidence.

## Bridge Startup Grace Period (2026-12-16)

Asynchronous frame-source startup removed the 30-second `open()` stall, but it
also exposed a second startup race: the first preview request could arrive before
the bridge had published its first frame and fail after the steady-state
one-second timeout. The session now gives its first request a five-second grace
period. Later requests use the one-second timeout, so a permanently missing
bridge still fails promptly instead of stalling every retry. A successful
`configureStreams()` resets the grace period for the new stream configuration.

Verification for this round:

- Full unittest suite: 559 tests, OK (one skipped).
- Camera host/contract tests: 81 tests, OK.
- NDK r26c HAL build: exit 0, no reported warnings.
- Ruff: no findings.
- GitHub desktop workflow `49726056515`: `validate` and both image builds passed;
  the macOS arm64 build was again cancelled before acquiring a runner.

No guest was booted. The clean local DMG remains the macOS test artifact until
GitHub hands the arm64 job a runner. End-to-end acceptance still requires
`dumpsys media.camera` enumeration and frames in a real camera application.

## Stream Flush Contract And Reproducible NDK Selection (2026-12-16)

A fresh result-contract audit found that `signalStreamFlush()` only checked the
configuration generation and then returned. The checked-in AIDL contract requires
the HAL to return every buffer for the designated streams promptly, before
CameraService sends `configureStreams()`. The session now marks requests that own
a designated stream for failure and wakes the worker, which returns their buffers
as ERROR through the normal FIFO result path. Empty, stale, and unmatched signals
do not cancel unrelated requests. If a targeted request is queued behind an
unrelated active frame wait, that active request is failed too so the worker can
reach the designated stream promptly; unrelated queued requests remain intact. A
cancelled flush wait is also distinguished from genuine frame starvation, so it
no longer fails the whole backlog.

The same round audited the actual CI toolchain. The aarch64 image log showed the
runner's preinstalled NDK `27.3.13750724`, while the local build used the intended
r26c archive, whose `source.properties` revision is `26.2.11394342` (the revision
Google's repository metadata associates with `android-ndk-r26c-*.zip`). The build
now accepts only that exact revision, ignores newer SDK installations, removes a
stale extraction before unpacking, and logs the selected revision. A synthetic
r27 override was rejected and the pinned r26c build completed successfully.

Verification for this round:

- Full unittest suite: 563 tests, OK (one skipped).
- Camera host/contract tests: 85 tests, OK.
- NDK r26c HAL build: exit 0, no reported warnings; selected revision
  `26.2.11394342`.
- Mismatched NDK override check: r27 candidate skipped, pinned r26c selected.
- Ruff: no findings.
- GitHub desktop workflow `49726981436`: `validate`, both image builds, and the
  Ubuntu aarch64 desktop build passed; the macOS arm64 build was again cancelled
  before acquiring a runner.

No guest was booted. End-to-end acceptance still requires `dumpsys media.camera`
enumeration and frames in a real camera application.

## JPEG Transport, Capture, And Evidence Audits (2026-12-16)

Fresh framework and provisioning audits found four remaining end-to-end risks.
The bridge now reassembles complete JPEG SOI/EOI frames from the TCP stream, so
fragmented or coalesced socket writes cannot publish partial pictures and queue
overflow drops only whole frames. The vivid fallback now rewrites the provider's
`--device=` argument to the same selected node as the bridge, preventing a
`/dev/video1` bridge from feeding a `/dev/video0` provider.

The HAL's BLOB descriptor now uses one row of `stream.bufferSize` bytes. Android
13 rejects `AHARDWAREBUFFER_FORMAT_BLOB` descriptors whose height is not one, so
the previous image-width/image-height description made every JPEG output fail
buffer adoption even though preview worked.

Diagnostics now distinguish webcam delivery from the built-in test pattern. The
bridge exposes `/status` on its existing preview server with the current source,
last host-frame age and frame counters. `camera_report.py` discovers the forwarded
preview port from QEMU (or accepts `--preview-port`), records the installed HAL
hash and init service state, keeps stream/request/frame lines from `dumpsys`, and
only certifies host-camera delivery when the bridge reports a recent host frame.
All-probe adb failures are reported as missing Android evidence rather than a
missing `/vendor` provider.

Packaging now refuses an arm64/aarch64 PyInstaller output whose bundled camera
HAL is absent or differs from the source build. This prevents a stale
`dist/AndroidBox.app` from being packaged after the HAL changes.

Verification for this round:

- Full unittest suite: 586 tests, OK (one skipped).
- Camera/bridge/report/HAL/packaging suites: 156 tests, OK.
- NDK r26c HAL build: exit 0, no reported warnings.
- Ruff: no findings.
- CI run `49729308875`: `validate`, both image builds, Ubuntu x86_64 and Ubuntu
  aarch64 desktop builds passed; its aarch64 log selected NDK revision
  `26.2.11394342` and its frozen verification included the camera HAL. The macOS
  arm64 job was again cancelled before acquiring a runner.
- Follow-up CI run `49733637898` exposed two host-portability defects in the
  portable Windows tests: MinGW does not declare the non-standard `M_PI`, and
  shell-script adb stubs are not executable there. The encoder now uses a local
  `constexpr` pi value, and the report tests use a Python stub with a `.cmd`
  launcher on Windows.

No guest was booted. End-to-end acceptance still requires `dumpsys media.camera`
enumeration, a recent host-frame status, and frames in a real camera application.

## Capture Fallback, Encoder Evidence, And Stream Flush Audits (2026-12-16)

Fresh delivery-path and Camera3 contract audits found three remaining
end-to-end blockers. Provisioning now selects a node only after `v4l2-ctl`
reports both the expected card label and `Video Capture`; the vivid fallback
must also establish and verify `YU12` before the provider is installed. Vivid
keeps its own generator and explicitly disables the webcam bridge, so ffmpeg
cannot be pointed at a capture-only node. Re-provisioning removes stale
loopback module options, disables an old bridge service, and removes an old
provider overlay when no usable capture node remains. Because the seed always
reboots after provisioning and vivid forgets `S_FMT`, an enabled oneshot now
reapplies and verifies YU12 after udev settles and before the Android container
starts. That unit is enabled only for the vivid fallback. Re-provisioning also
stops the bridge/container and unloads v4l2loopback before applying module
options, so an already-loaded stale module cannot make setup remove a working
provider just before the reboot that would have corrected it.

Bridge status now separates network receipt from encoder delivery. A complete
JPEG arriving over TCP still updates the preview immediately, but
`written_source`, `host_writes`, `pattern_writes`, and the last host-write
timestamps advance only after ffmpeg accepts the frame. Encoder completion no
longer republishes an older queued host frame over newer network-preview data,
so a slow encoder cannot make the client preview move backward; pattern
fallback still replaces a disconnected host preview. `camera_report.py`
uses epoch-formatted logcat timestamps and requires a provider frame/result
after that host write; a recent TCP frame plus a historical provider line is
no longer accepted as webcam end-to-end evidence, and a stale failure line no
longer overrides later correlated success. A camera-listener bind failure now
exits nonzero so systemd's `Restart=on-failure` can recover it.

`signalStreamFlush()` now records failure per designated stream instead of
failing every output in a multi-stream request. The worker returns only the
targeted buffers as ERROR without an individual `ERROR_BUFFER` notification,
keeps the other buffers inflight, and delivers their normal metadata and frame
result. This avoids sending `ERROR_BUFFER` before a later whole-request
`ERROR_REQUEST`, which the callback contract forbids. A whole-request
`ERROR_REQUEST` is reserved for flush/close/queue pressure or a signal that
targets every output. The worker also retries a cancelled wait instead of
mistaking a stream flush for frame starvation, and atomically commits a
request to normal delivery so a late signal cannot race the buffer fill, and
rechecks whole-request failure after that claim so an all-output flush cannot
become a silent buffer-only result.

Verification for this round:

- Full unittest suite: 596 tests, OK (one skipped).
- Camera/bridge/report/HAL/packaging suites: 166 tests, OK.
- NDK r26c HAL build: exit 0, no reported warnings; selected revision
  `26.2.11394342`. The final binary is ELF64 AArch64, 793,080 bytes, SHA-256
  `afcae286cf3380e26288943fec5d46d7b99e42c4c0198f6e7184b928699b14aa`.
- Ruff, Python compilation, `bash -n`, and `git diff --check`: clean.

No guest was booted. End-to-end acceptance still requires `dumpsys media.camera`
enumeration above zero, recent host-written frame evidence correlated with a
provider result, and frames in a real camera application.

## Camera App Screenshot Evidence (2026-12-16)

`camera_report.py --screenshot camera-screen.png` now captures the current
Android screen through `adb exec-out screencap -p` while collecting `camera.txt`.
The PNG is optional, best-effort evidence of what a real camera app displayed;
open the camera app before running the command. The command validates the PNG
signature, records capture failures in the report without discarding the camera
probes, and uses an argument list rather than a shell so adb paths with spaces
and Windows remain supported.

Verification for this round:

- Full unittest suite: 599 tests, OK (one skipped).
- Camera/bridge/report/HAL/packaging suites: 169 tests, OK.
- Screenshot tests cover PNG bytes and device pinning, non-PNG rejection, and
  preserving the report when capture fails.
- Ruff, Python compilation, and `git diff --check`: clean.

No guest was booted. The screenshot makes the remaining real-app frame evidence
collectable in one command; it does not replace the user's camera test.

## Client Recognition Of The 64-Bit Provider (2026-12-16)

The desktop camera probe now distinguishes AndroidBox's
`android.hardware.camera.provider@*-external-service` from the legacy upstream
provider. An arm64-only guest with the external provider installed but zero
cameras is reported as waiting for Android to expose it, not as permanently
unable to run a 32-bit HAL. A missing provider now tells the user to re-provision
and reboot so the 64-bit external provider is installed. Legacy guests that only
have the upstream provider keep the ABI-specific explanation.

Verification for this round:

- Full unittest suite: 600 tests, OK (one skipped).
- Media/camera client suite: 48 tests, OK.
- Regression tests cover external-provider name detection, the zero-device
  arm64-only message, the legacy 32-bit-only message, and the streamer's
  one-shell-call probe.
- Ruff, Python compilation, and `git diff --check`: clean.

No guest was booted. This removes a client-side false diagnosis; real-app frame
acceptance still requires the user's `camera.txt` and screenshot.

## Same-Version Re-provisioning And Camera Overlay Mounting (2026-12-16)

A provisioning audit found two reachable reasons a rebuilt camera payload could
still be absent from an existing guest:

- The seed's meta-data and version file carried the payload fingerprint, but
  `user-data` put only the application version in `.provisioned-*` and the
  systemd `ConditionPathExists`. Every camera fix in this same-version series
  could therefore be skipped by a guest that had already provisioned. `write_seed`
  now passes the complete `version-fingerprint` stamp to `user_data`, so the
  marker, unit condition, cloud-init instance id, and version file all change
  together.
- A failed system-overlay mount persists `mount_overlays=False`. The vendor
  camera-provider overlay was then skipped as well, even though provision had
  installed the provider and reported success. `mount_rootfs` now mounts the
  vendor overlay whenever the actual external-provider binary exists in it,
  independent of the disabled system overlay. Guests without that file keep the
  old behavior, and a failed required vendor overlay now reports a camera-specific
  error instead of silently starting without a provider.

The desktop camera probe also retries a zero-camera result for up to one minute
while the external provider starts. Retries cross from the adb worker thread to
the GUI thread through a signal before arming `QTimer.singleShot`, and repeated
identical waiting notes are suppressed.

Verification for this round:

- Full unittest suite: 605 tests, OK (one skipped).
- Camera/bridge/report/HAL/packaging/media/seed/overlay suites: 238 tests, OK.
- The same-version seed regression asserts that both the first-boot marker and
  systemd condition contain the payload stamp and change with the payload.
- Overlay tests load the real `mount_rootfs` with a stubbed host DBus stack and
  cover disabled global overlays, no-provider guests, and clear mount failure.
- The media suite has 50 tests, including a real worker-thread probe proving the
  retry timer is armed on the GUI thread.
- Ruff, Python compilation, and `git diff --check`: clean.

No guest was booted. These fixes make the next package re-provision existing
same-version guests and make the installed provider overlay reach Android even
when system overlays are disabled. Real-app frame acceptance still requires the
user's `camera.txt` and screenshot.

## Android 13 Stream And JPEG Metadata Contracts (2026-12-16)

A framework-contract audit found two blocking HAL metadata defects:

- `ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS` was emitted as `{3, 0, 1}` under the
  old `[normal, high-speed, stalling]` interpretation. Android 13 defines
  `[raw, processed non-stalling, processed stalling]`, so the provider advertised
  zero normal preview outputs and CameraService rejected preview stream
  combinations before configuration. It now emits `{0, 3, 1}`.
- `ANDROID_JPEG_SIZE` was emitted as one int32 containing the encoded byte count.
  Android 13 requires `int32[2]` containing the JPEG width and height; the invalid
  count caused Camera3 to reject the whole CaptureResult. The HAL now tracks the
  BLOB stream dimensions, emits both with count 2, and swaps them for 90-degree
  and 270-degree JPEG orientation to match the encoder.

The same hardening pass fixes five confirmed camera-path issues: the bridge now
has `PartOf=androidbox-container.service` so container restarts restart frame
flow; every critical provider install step fails explicitly and the provisioned
marker is not committed after a partial install; stale modules-load configuration
is removed with the modprobe configuration; the vivid boot formatter rewrites the
provider rc to the node it actually formatted; and frozen/package verification
now requires ELF `EM_AARCH64`, not merely a 64-bit ELF class.

The HAL was rebuilt with the pinned NDK r26c (`26.2.11394342`). The binary remains
793,080 bytes and its new SHA-256 is
`938e70003eb61d14c7fd1e55338fa28306da12074469e3f339cddddf4a6de571`.

Verification for this round:

- Full unittest suite: 611 tests, OK (one skipped).
- Complete focused camera/bridge/report/HAL/packaging/media/seed/overlay/runtime
  suites: 264 tests, OK.
- Camera HAL contract suite: 91 tests, OK.
- Bundled runtime and packaging suites: 39 tests, OK.
- The preview-limit and JPEG-cardinality regressions failed before their fixes.
- Ruff, Python compilation, `bash -n`, and `git diff --check`: clean.

No guest was booted. These are static/compile-time contract fixes; real-app frame
acceptance still requires the user's `camera.txt` and screenshot.

## Frozen Camera Seed Verification (2026-12-16)

The package verifier now checks the payload the guest actually receives, not only
the provider file somewhere in the app bundle. `verify_camera_seed()` builds the
NoCloud ISO from the active payload root, reads it back, and verifies that the
compressed archive contains the AArch64 provider, its VINTF manifest and init rc,
the provisioner, bridge, and vivid formatter. It validates the provider ELF
machine, compares its hash with the bundled binary, and checks that meta-data,
user-data, the first-boot marker, and the version file share one payload stamp.

The frozen `--require-camera-hal` self-test now reports this as `camera_seed`, and
`scripts/verify_frozen.py` rejects an arm64 package that does not provide a
verified seed report.

Verification for this round:

- Full unittest suite: 616 tests, OK (one skipped).
- Focused camera/bridge/report/HAL/packaging/media/seed/overlay/runtime/frozen
  suites: 275 tests, OK.
- Ruff, Python compilation, and `git diff --check`: clean.
- A seed generated from the delivered frozen app contained all eight required
  camera entries and the expected 793,080-byte AArch64 provider.

No guest was booted; real-app frame acceptance still requires the user's
`camera.txt` and screenshot.

## Live Guest Debugging And Frozen Seed Layout Fix (2026-12-17)

The frozen seed was corrupt even though every camera file it named was present.
`packaging/desktop.spec` passed top-level files such as `Makefile` and
`androidbox.py` to PyInstaller's `datas` list with the file name as the second
tuple item. PyInstaller treats that item as a destination directory, so the
frozen app contained `Resources/Makefile/Makefile` and
`Resources/androidbox.py/androidbox.py`. First boot reached
`/opt/androidbox-src/androidbox` and then failed with:

```text
make: *** Makefile: Is a directory.  Stop.
```

That left the guest unprovisioned. The spec now sends top-level files to `.`
and still sends only real directories (`data`, `tools`, `dbus`, `systemd`) to
their own names. `verify_camera_seed()` now checks every `PAYLOAD_ENTRIES` entry
is a file or directory of the expected shape, and `guest/provision.sh` refuses a
payload with no top-level `Makefile`/`androidbox.py` before running `make`.

A source-seed guest was then booted and provisioned with stamp
`1.1.20261120-11aae6f58aa1`. The external provider started, CameraService
reported one external camera, and LineageOS Aperture opened it and displayed
the moving vivid test pattern. The live run produced:

- `dumpsys media.camera`: `Number of camera devices: 1`, provider
  `android.hardware.camera.provider.ICameraProvider/external/0`, camera device
  open by `org.lineageos.aperture`, two output streams configured.
- Provider log: repeated `request N got a 640x480 frame (N delivered)` and
  `request N returned 1 buffers`, more than 16,000 requests during the session.
- [camera.txt](../camera.txt) and [camera-screen.png](../camera-screen.png)
  captured from the running Android screen with the camera preview visible.
  The report's bridge status says `source: pattern`, so this proves the HAL and
  CameraService path with the bridge test pattern, not a host webcam transfer.
- `scripts/camera_report.py` compound shell probes were fixed during this run:
  `adb shell sh -c "..."` passes `sh`, `-c`, and the script as separate argv
  items, and adb joins them so the remote shell runs only the first bare command.
  The probes now pass one shell argument each, the binder check uses fast
  `service check`, and `tests/test_camera_report.py` guards the layout.

Still capture was not made to work on this guest. The framework calculates a
640x480 JPEG BLOB buffer of 703,533 bytes (from `ANDROID_JPEG_MAX_SIZE` and the
available JPEG resolutions), then `GraphicBufferAllocator` fails to allocate
width `703533`, height 1, format 33 (BLOB), usage 0x33 with error 3. A direct
`AHardwareBuffer_allocate()` test on the guest fails the same way for every BLOB
width tested, including 640 and 1920, so this is the Waydroid minigbm gralloc
BLOB limitation rather than a HAL buffer-size error. Preview frames work; JPEG
capture is an open platform limitation.

The frozen app was rebuilt from the fixed spec and packaged into
`dist/installers/AndroidBox-1.1.20261120-macOS-arm64.dmg` (clean, no image
disk). `scripts/verify_frozen.py` passed both on `dist/AndroidBox.app` and on
the read-only mounted DMG with `--require-runtime --require-camera-hal`:

- `Resources/Makefile` and `Resources/androidbox.py` are regular files; the
  corrupt `Makefile/Makefile` layout is gone.
- `camera_seed` stamp `1.1.20261120-145d5a6381d8`, payload 1,155,545 bytes,
  8 entries, provider 793,080 bytes SHA-256
  `938e70003eb61d14c7fd1e55338fa28306da12074469e3f339cddddf4a6de571`.
- DMG SHA-256:
  `58b3277070eb8ef2341ffc168096c8260892851b39639299cc20582132e896f3`.
- `hdiutil verify`, ad-hoc app deep/strict verification, and frozen Qt/noVNC
  self-test passed.

Verification commands:

```sh
QT_QPA_PLATFORM=offscreen .venv/bin/python -m unittest discover -s tests -p "test_*.py"
.venv/bin/python -m ruff check .
.venv/bin/python scripts/verify_frozen.py dist/AndroidBox.app/Contents/MacOS/AndroidBox \
  --require-runtime --require-camera-hal
.venv/bin/python scripts/verify_frozen.py --dmg \
  dist/installers/AndroidBox-1.1.20261120-macOS-arm64.dmg \
  --require-runtime --require-camera-hal
```

This verifies the frozen payload layout and the live preview path. A host webcam
transfer and JPEG still capture remain unverified/open as described above.

Local results for this round: full unittest suite 618 tests, OK (one Windows
native test skipped); focused camera-report/seed/HAL suites 135 tests, OK; Ruff,
Python compilation, and `git diff --check` clean. The DMG checksum is recorded
beside the installer as `AndroidBox-1.1.20261120-macOS-arm64.dmg.sha256`.
