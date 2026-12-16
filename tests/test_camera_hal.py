"""Checks on the external camera provider that ships with the guest.

The provider itself is native code built by ``guest/camera-hal/build.sh`` and
cannot be run on the build host, so these tests pin the contracts between the
pieces that are easy to let drift:

* the binary name ``build.sh`` produces, the init service that starts it and
  the VINTF declaration that makes ``cameraserver`` look for it have to agree,
  because a mismatch shows up only as "no camera" inside a booted guest;
* the provider must register the instance its manifest declares, or the
  framework never starts it;
* provisioning has to install all three files together.
"""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HAL = ROOT / "guest" / "camera-hal"
PROVISION = ROOT / "guest" / "provision.sh"

BINARY_NAME = "android.hardware.camera.provider@2.4-external-service"


class CameraHalDeployTests(unittest.TestCase):
    def setUp(self):
        self.rc = HAL / "deploy" / f"{BINARY_NAME}.rc"
        self.manifest = HAL / "deploy" / f"{BINARY_NAME}.xml"
        self.build_script = (HAL / "build.sh").read_text(encoding="utf-8")

    def test_build_script_links_the_binary_the_deploy_files_name(self):
        self.assertIn(f'OUTPUT="${{BUILD_DIR}}/{BINARY_NAME}"', self.build_script)

    def test_build_uses_the_pinned_ndk_revision(self):
        """A runner's preinstalled NDK must not silently replace the pinned toolchain."""
        self.assertIn('NDK_VERSION="r26c"', self.build_script)
        self.assertIn('NDK_REVISION="26.2.11394342"', self.build_script)
        self.assertIn("source.properties", self.build_script)
        self.assertIn("Pkg.Revision", self.build_script)
        finder = self.build_script.split("find_ndk() {", 1)[1].split("\n}", 1)[0]
        self.assertEqual(finder.count('if ndk_matches "${candidate}"; then'), 3,
                         "every candidate source must be revision-checked")
        self.assertNotIn('if [[ -x "$(ndk_clang', finder,
                         "a candidate must not be accepted by clang path alone")
        download = self.build_script.split("download_ndk() {", 1)[1].split("\n}", 1)[0]
        self.assertIn('rm -rf "${DEPS_DIR}/android-ndk-${NDK_VERSION}"', download,
                      "a stale extraction must not contaminate the pinned NDK")
        self.assertLess(download.index("rm -rf"), download.index("unzip"))

    def test_init_service_runs_the_installed_binary(self):
        service = self.rc.read_text(encoding="utf-8")
        self.assertIn(f"/vendor/bin/hw/{BINARY_NAME}", service)
        # A service init cannot start is worse than no service: it leaves the
        # device without a provider and no hint about why.
        self.assertIn("class hal", service)
        # The loopback node is passed explicitly rather than assumed.
        self.assertIn("--device=/dev/video0", service)

    def test_init_service_declares_the_binding_interface(self):
        service = self.rc.read_text(encoding="utf-8")
        lines = [line.strip() for line in service.splitlines()
                 if line.strip().startswith("interface ")]
        self.assertEqual(lines, ["interface aidl "
                                 "android.hardware.camera.provider.ICameraProvider/external/0"])

    def test_manifest_declares_the_same_instance_as_aidl(self):
        manifest = self.manifest.read_text(encoding="utf-8")
        self.assertIn('<hal format="aidl">', manifest)
        self.assertIn("<name>android.hardware.camera.provider</name>", manifest)
        self.assertIn("<name>ICameraProvider</name>", manifest)
        self.assertIn("<instance>external/0</instance>", manifest)
        # The AIDL interface is version 1. Declaring the HIDL 2.4 version the
        # binary's file name comes from would describe an interface this build
        # does not implement.
        self.assertIn("<version>1</version>", manifest)
        self.assertNotIn("<version>2</version>", manifest)

    def test_provision_installs_binary_manifest_and_init_together(self):
        script = PROVISION.read_text(encoding="utf-8")
        self.assertIn(f"guest/camera-hal/build/{BINARY_NAME}", script)
        for suffix, destination in ((f"{BINARY_NAME}.xml", "vintf/manifest"),
                                    (f"{BINARY_NAME}.rc", "init")):
            self.assertIn(f"camera-hal/deploy/{suffix}", script)
            self.assertIn(destination, script)
        # The binary has to arrive executable, whatever mode the payload gave it.
        self.assertRegex(script, r"install -m 0755 \"\$camera_hal_source\"")

    def test_camera_hal_install_failures_are_not_reported_as_success(self):
        script = PROVISION.read_text(encoding="utf-8")
        body = script.split("install_camera_hal() {", 1)[1].split("\n}", 1)[0]
        self.assertEqual(body.count("|| return 1"), 5,
                         "every install and the node rewrite must fail explicitly")
        self.assertIn("install_camera_hal || exit 1", script,
                      "a partial provider install must not commit the provisioned marker")
        self.assertIn(
            "[[ ! -x $camera_hal_binary || ! -f $camera_hal_manifest || ! -f $camera_hal_rc ]]",
            body,
            "success requires the binary, VINTF manifest, and init service together",
        )

    def test_bridge_service_follows_container_restarts(self):
        service = (ROOT / "guest/camera-bridge.service").read_text(encoding="utf-8")
        self.assertIn("PartOf=androidbox-container.service", service,
                      "restarting the container must not leave the frame bridge stopped")

    def test_provision_points_the_hal_at_the_selected_loopback_node(self):
        script = PROVISION.read_text(encoding="utf-8")
        self.assertEqual(script.count('sed -i "s#/dev/video0#$camera_device#"'), 2,
                         "the bridge and the HAL must follow the selected video node")
        self.assertIn(
            '"$camera_hal_overlay/etc/init/android.hardware.camera.provider@2.4-external-service.rc"',
            script)

    def test_provision_selects_capture_nodes_and_configures_yu12(self):
        script = PROVISION.read_text(encoding="utf-8")
        self.assertIn("select_capture_node()", script)
        self.assertIn('grep -q "Video Capture"', script)
        self.assertIn("pixelformat=YU12", script)
        self.assertIn("camera_bridge=0", script)
        self.assertIn("if [[ $camera_bridge == 1 ]]; then", script)
        self.assertIn("systemctl disable androidbox-camera-bridge.service", script)
        self.assertIn("if [[ -n $camera_device ]]; then\n    install_camera_hal", script)
        self.assertIn('rm -f "$camera_hal_overlay/bin/hw/', script)
        self.assertIn("rm -f /etc/modprobe.d/androidbox-video.conf", script,
                      "a previous loopback configuration must not survive a vivid fallback")
        self.assertIn("rm -f /etc/modules-load.d/androidbox-video.conf", script,
                      "a failed driver change must not reload the stale module on reboot")
        self.assertIn("camera_preview_note=", script)
        self.assertIn("$camera_preview_note", script,
                      "fallback diagnostics must not claim a webcam preview when the bridge is off")
        self.assertIn("modprobe -r v4l2loopback", script,
                      "module options only apply when v4l2loopback is actually reloaded")
        self.assertLess(script.index("modprobe -r v4l2loopback"),
                        script.index("if modprobe v4l2loopback"),
                        "re-provisioning must unload the old module before applying new options")
        self.assertIn("systemctl stop androidbox-container.service", script)
        self.assertLess(script.index("systemctl stop androidbox-container.service"),
                        script.index("modprobe -r v4l2loopback"),
                        "the Android HAL must release the node before the module can unload")

    def test_vivid_format_is_reapplied_before_android_boots(self):
        guest = ROOT / "guest"
        service = (guest / "camera-vivid-format.service").read_text(encoding="utf-8")
        formatter = guest / "camera-vivid-format.sh"
        script = formatter.read_text(encoding="utf-8")
        self.assertTrue(formatter.stat().st_mode & 0o111,
                        "the boot-time formatter must be installed executable")
        self.assertIn("Type=oneshot", service)
        self.assertIn("After=systemd-udev-settle.service", service)
        self.assertIn("Wants=systemd-udev-settle.service", service)
        self.assertIn("Before=androidbox-container.service", service)
        self.assertIn("ExecStart=/usr/local/bin/androidbox-camera-vivid-format", service)
        self.assertIn('grep -q "Video Capture"', script)
        self.assertIn('grep -q "vivid"', script)
        self.assertIn("pixelformat=YU12", script)
        self.assertIn(
            "/var/lib/androidbox/overlay/vendor/etc/init/"
            "android.hardware.camera.provider@2.4-external-service.rc",
            script,
            "the boot-time formatter must update the provider when vivid renumbers",
        )
        self.assertIn('sed -i "s#--device=[^[:space:]]*#--device=$node#"', script)
        self.assertIn('grep -q -- "--device=$node"', script)
        provision = PROVISION.read_text(encoding="utf-8")
        self.assertIn("guest/camera-vivid-format.sh", provision)
        self.assertIn("install -m 0755", provision)
        self.assertIn("/usr/local/bin/androidbox-camera-vivid-format", provision)
        self.assertIn("guest/camera-vivid-format.service", provision)
        self.assertIn("systemctl enable androidbox-camera-vivid-format.service", provision)
        self.assertIn("systemctl disable androidbox-camera-vivid-format.service", provision)

    def test_session_fills_the_buffers_the_framework_attaches(self):
        """The HAL stays off the HAL buffer manager, and that has to be explicit.

        Advertising ANDROID_INFO_SUPPORTED_BUFFER_MANAGEMENT_VERSION flips the
        framework onto requestStreamBuffers, where it dequeues the app's surface
        on the HAL's binder thread. The session does not implement that path, so
        the characteristics must not ask for it.
        """
        characteristics = (HAL / "src" / "characteristics.cpp").read_text(encoding="utf-8")
        code = "\n".join(line for line in characteristics.splitlines()
                         if not line.strip().startswith("//"))
        self.assertNotIn("builder.addByte(ANDROID_INFO_SUPPORTED_BUFFER_MANAGEMENT_VERSION",
                         code)
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        self.assertNotIn("requestStreamBuffers(", session)
        self.assertIn("request.outputBuffers", session)

    def test_session_dispatches_on_the_buffer_format_not_the_stream(self):
        """An IMPLEMENTATION_DEFINED stream does not say what its buffer holds.

        The framework picks the gralloc format for those streams and usually
        picks a YUV one, so a fill path that assumes RGBA writes colour noise
        into a working preview. The layout therefore comes from the buffer the
        framework attached, and an unrecognised one has to fail loudly.
        """
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        self.assertIn("AHardwareBuffer_describe(hardwareBuffer, &actual)", session)
        self.assertIn("isYuv420Format(format)", session)
        self.assertIn("isRgbaFormat(format)", session)
        # A YUV buffer is multi-planar, so the single-pointer lock refuses it.
        self.assertIn("AHardwareBuffer_lockPlanes", session)
        # Guessing from the stream alone is what the dispatch replaced.
        self.assertNotIn("if (stream.isBlob) {\n        std::vector<uint8_t> jpeg", session)

    def test_configure_accepts_every_format_the_characteristics_advertise(self):
        """A format the HAL advertises but refuses to configure is worse than one
        it never mentions: the app gets a configure failure it cannot explain."""
        characteristics = (HAL / "src" / "characteristics.cpp").read_text(encoding="utf-8")
        block = characteristics.split("halFormats()")[1].split("return formats")[0]
        advertised = set(re.findall(r"kHalPixelFormat\w+", block))
        # The acceptance rule moved into streamsupport.cpp when the device and
        # the session started answering from the same one.
        support = (HAL / "src" / "streamsupport.cpp").read_text(encoding="utf-8")
        guard = support.split("bool isStreamSupported(")[1].split("const int32_t format")[1]
        guard = guard.split("return true")[0]
        for name in advertised:
            self.assertIn(name, guard,
                          f"characteristics advertise {name} but configureStreams refuses it")

    def test_yuv_fill_writes_every_plane_through_its_own_stride(self):
        pixels = (HAL / "src" / "pixels.cpp").read_text(encoding="utf-8")
        # Planar YV12 has a pixel stride of 1 and NV12 has 2; writing without
        # the stride produces a buffer that looks right to nobody.
        self.assertIn("uPixelStride", pixels)
        self.assertIn("vPixelStride", pixels)
        self.assertIn("yRowStride", pixels)

    def test_characteristics_only_advertise_formats_the_session_can_fill(self):
        characteristics = (HAL / "src" / "characteristics.cpp").read_text(encoding="utf-8")
        block = characteristics.split("halFormats()")[1]
        advertised = re.findall(r"kHalPixelFormat\w+", block.split("return formats")[0])
        self.assertEqual(sorted(set(advertised)), sorted({
            "kHalPixelFormatImplementationDefined", "kHalPixelFormatYcbcr420888",
            "kHalPixelFormatRgba8888", "kHalPixelFormatBlob"}))
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        # BLOB, the YUV formats and the RGBA formats each have a branch, and
        # IMPLEMENTATION_DEFINED is served by the real-format dispatch, so a new
        # format added to these characteristics fails this test until it is
        # filled here too.
        missing = [token for token in (
            "AHARDWAREBUFFER_FORMAT_BLOB", "AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420",
            "AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM", "kHalPixelFormatYcbcr420888")
            if token not in session]
        self.assertEqual(missing, [], "no fill path for these formats")

    def test_the_acquire_fence_is_duplicated_for_each_lock(self):
        """AHardwareBuffer_lock closes the fence it is given.

        Handing it the descriptor the queued request owns would leave that
        request holding a number the lock already closed, and its destructor
        would then close whatever descriptor reused the number.
        """
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        self.assertIn("duplicateFence(handle)", session)
        self.assertNotIn("AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,\n                                                      handle.acquireFenceFd",
                         session)

    def test_result_metadata_uses_the_type_each_tag_is_defined_with(self):
        """A CaptureResult whose entry type disagrees with its tag is dropped.

        The framework validates every entry against the type the tag is defined
        with and rejects the whole result when one is wrong, so a single int32
        written where Android defines a byte loses the entire frame - with no
        log line that names the offending key.
        """
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        written = {tag: call
                   for call, tag in re.findall(r"metadata\.(add\w+)\((ANDROID_\w+)", session)}
        # android.hardware.camera.metadata: the type each of these tags carries.
        expected = {
            "ANDROID_SENSOR_TIMESTAMP": "addInt64",
            "ANDROID_CONTROL_AE_STATE": "addByte",
            "ANDROID_CONTROL_AF_STATE": "addByte",
            "ANDROID_CONTROL_AWB_STATE": "addByte",
            "ANDROID_REQUEST_PIPELINE_DEPTH": "addByte",
            "ANDROID_JPEG_ORIENTATION": "addInt32",
            "ANDROID_JPEG_SIZE": "addInt32",
        }
        self.assertEqual(sorted(written), sorted(expected),
                         "the set of result tags changed; check the type of each new one")
        wrong = {tag: call for tag, call in written.items() if call != expected.get(tag)}
        self.assertEqual(wrong, {}, "these tags are written with the wrong type")

    def test_jpeg_size_reports_width_and_height_in_encoded_orientation(self):
        """ANDROID_JPEG_SIZE is int32[2], not the encoded byte count."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        self.assertIn("jpegWidth = stream->width;", session)
        self.assertIn("jpegHeight = stream->height;", session)
        self.assertRegex(
            session,
            r"metadata\.addInt32\(ANDROID_JPEG_SIZE,\s*jpegSize,\s*2\)",
            "a count-1 JPEG_SIZE makes Camera3 reject the whole CaptureResult",
        )
        self.assertRegex(
            session,
            r"if \(orientation == 90 \|\| orientation == 270\)\s*\{[^}]*"
            r"std::swap\(jpegSize\[0\], jpegSize\[1\]\)",
            "the encoder rotates quarter-turn JPEGs, so the reported dimensions must swap",
        )

    def test_pixel_converters_build_without_warnings(self):
        """Warnings in this provider have marked real defects before.

        The converters are the only part that compiles on the host, so their
        warning count is checked here; the NDK build covers the rest in CI.
        """
        tool = None
        for name in ("c++", "clang++", "g++"):
            tool = shutil.which(name)
            if tool:
                break
        if tool is None:
            self.skipTest("no C++ compiler on this machine")
        with tempfile.TemporaryDirectory():
            completed = subprocess.run(
                [tool, "-std=c++17", "-Wall", "-Wextra", "-fsyntax-only",
                 f"-I{HAL / 'src'}", str(HAL / "src" / "pixels.cpp"),
                 str(HAL / "src" / "jpeg.cpp")],
                capture_output=True, text=True, errors="replace")
            self.assertEqual(completed.returncode, 0, completed.stderr)
            self.assertEqual(completed.stderr.strip(), "", "the converters must build warning-free")

    def test_every_tag_the_session_writes_is_a_declared_result_key(self):
        """The framework rejects a whole result for one undeclared tag.

        Camera3 checks each CaptureResult entry against
        ANDROID_REQUEST_AVAILABLE_RESULT_KEYS and drops the result when an entry
        is not in it, so a key the session writes but the characteristics forget
        loses every frame the HAL produces. The settings the session echoes back
        land in the result too, so they are held to the same list.
        """
        characteristics = (HAL / "src" / "characteristics.cpp").read_text(encoding="utf-8")

        def array_items(name):
            block = characteristics.split(f"const int32_t {name}[] = {{")[1]
            return set(re.findall(r"(ANDROID_\w+)", block.split("};")[0]))

        result_keys = array_items("resultKeys")
        request_keys = array_items("requestKeys")
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        written = set(re.findall(r"metadata\.add\w+\((ANDROID_\w+)", session))
        echo_block = session.split("echoKeys[]")[1].split("};")[0]
        echoed = set(re.findall(r"(ANDROID_\w+)", echo_block))

        self.assertEqual(sorted((written | echoed) - result_keys), [],
                         "the session writes these tags without declaring them as result keys")
        self.assertEqual(sorted(echoed - request_keys), [],
                         "the session echoes settings it never declared as request keys")

    def test_characteristics_advertise_every_key_they_carry(self):
        """The framework checks a provider's own advertising against its keys.

        Everything buildCharacteristics() writes has to appear in
        ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, and everything
        buildDefaultRequestSettings() writes has to appear in
        ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS. A key on the wrong side of that
        line is either dropped from every request or reported as an undeclared
        key at configure time.
        """
        characteristics = (HAL / "src" / "characteristics.cpp").read_text(encoding="utf-8")

        def array_items(name):
            block = characteristics.split(f"const int32_t {name}[] = {{")[1]
            return set(re.findall(r"(ANDROID_\w+)", block.split("};")[0]))

        characteristics_keys = array_items("characteristicsKeys")
        request_keys = array_items("requestKeys")
        split = characteristics.index("std::vector<uint8_t> buildDefaultRequestSettings")
        static_part, settings_part = characteristics[:split], characteristics[split:]
        # The three "available keys" arrays describe themselves and are not
        # listed among the keys they advertise.
        available = {"ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS",
                     "ANDROID_REQUEST_AVAILABLE_RESULT_KEYS",
                     "ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS"}
        static_written = set(re.findall(r"builder\.add\w+\((ANDROID_\w+)", static_part))
        settings_written = set(re.findall(r"builder\.add\w+\((ANDROID_\w+)", settings_part))
        self.assertEqual(sorted(static_written - characteristics_keys - available), [],
                         "these characteristics are not advertised as such")
        self.assertEqual(sorted(settings_written - request_keys), [],
                         "the default request settings use keys that are not request keys")

    def test_a_fixed_focus_lens_does_not_offer_to_focus(self):
        """Offering a focus mode the provider cannot reach stalls a camera app.

        Applications read the available modes, pick one, and then wait for the
        matching state in the result - many of them keep the shutter disabled
        until AF_STATE_FOCUSED_LOCKED arrives. The loopback camera has no lens to
        move, so advertising AUTO would promise a state that never comes; it stays
        in INACTIVE, which is the state the documentation pairs with OFF.
        """
        characteristics = (HAL / "src" / "characteristics.cpp").read_text(encoding="utf-8")
        modes = re.search(r"const uint8_t afModes\[\] = \{([^}]*)\}", characteristics)
        self.assertIsNotNone(modes, "the autofocus modes have to be named in one place")
        self.assertEqual([mode.strip() for mode in modes.group(1).split(",")],
                         ["ANDROID_CONTROL_AF_MODE_OFF"])
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        self.assertIn("ANDROID_CONTROL_AF_STATE_INACTIVE", session)

    def test_the_required_characteristics_of_a_backward_compatible_camera(self):
        """The keys an app may read without checking they exist.

        Android lists a set of characteristics every backward compatible camera
        has to provide. Their absence does not stop the device enumerating: the
        framework simply reports nothing for them, and an application that builds
        a preview from the field of view, or reads the focus distance, meets a
        null it has no reason to expect. Two of them - the focal lengths and the
        physical size - went missing here until this check was written.
        """
        characteristics = (HAL / "src" / "characteristics.cpp").read_text(encoding="utf-8")
        split = characteristics.index("std::vector<uint8_t> buildDefaultRequestSettings")
        written = set(re.findall(r"builder\.add\w+\((ANDROID_\w+)", characteristics[:split]))
        required = {
            "ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES",
            "ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES",
            "ANDROID_CONTROL_AE_AVAILABLE_MODES",
            "ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES",
            "ANDROID_CONTROL_AE_COMPENSATION_RANGE",
            "ANDROID_CONTROL_AE_COMPENSATION_STEP",
            "ANDROID_CONTROL_AE_LOCK_AVAILABLE",
            "ANDROID_CONTROL_AF_AVAILABLE_MODES",
            "ANDROID_CONTROL_AVAILABLE_EFFECTS",
            "ANDROID_CONTROL_AVAILABLE_MODES",
            "ANDROID_CONTROL_AVAILABLE_SCENE_MODES",
            "ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES",
            "ANDROID_CONTROL_AWB_AVAILABLE_MODES",
            "ANDROID_CONTROL_AWB_LOCK_AVAILABLE",
            "ANDROID_CONTROL_MAX_REGIONS",
            "ANDROID_EDGE_AVAILABLE_EDGE_MODES",
            "ANDROID_FLASH_INFO_AVAILABLE",
            "ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES",
            "ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL",
            "ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES",
            "ANDROID_JPEG_MAX_SIZE",
            "ANDROID_LENS_FACING",
            "ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS",
            "ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION",
            "ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE",
            "ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES",
            "ANDROID_REQUEST_AVAILABLE_CAPABILITIES",
            "ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS",
            "ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS",
            "ANDROID_REQUEST_PARTIAL_RESULT_COUNT",
            "ANDROID_REQUEST_PIPELINE_MAX_DEPTH",
            "ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM",
            "ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS",
            "ANDROID_SCALER_CROPPING_TYPE",
            "ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES",
            "ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE",
            "ANDROID_SENSOR_INFO_MAX_FRAME_DURATION",
            "ANDROID_SENSOR_INFO_PHYSICAL_SIZE",
            "ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE",
            "ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE",
            "ANDROID_SENSOR_ORIENTATION",
            "ANDROID_SHADING_AVAILABLE_MODES",
            "ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES",
            "ANDROID_STATISTICS_INFO_MAX_FACE_COUNT",
            "ANDROID_SYNC_MAX_LATENCY",
        }
        self.assertEqual(sorted(required - written), [],
                         "these required characteristics are missing")

    def test_every_request_template_gets_the_intent_the_app_asked_for(self):
        """3A behaves differently for a still capture than for a preview.

        The framework asks for a template by number (PREVIEW 1, STILL_CAPTURE 2,
        VIDEO_RECORD 3, VIDEO_SNAPSHOT 4, ZERO_SHUTTER_LAG 5, MANUAL 6). Answering
        all of them but the still capture with the preview intent makes a video
        recording behave like a viewfinder.
        """
        aidl = (HAL / "aidl/android/hardware/camera/device/RequestTemplate.aidl").read_text(
            encoding="utf-8")
        self.assertIn("VIDEO_SNAPSHOT = 4", aidl)
        self.assertIn("MANUAL = 6", aidl)
        characteristics = (HAL / "src" / "characteristics.cpp").read_text(encoding="utf-8")
        settings = characteristics.split("std::vector<uint8_t> buildDefaultRequestSettings(", 1)[1]
        body = settings.split("return builder.build()")[0]
        # PREVIEW is the default, so it needs no branch of its own; the other
        # three templates each have to name their intent explicitly.
        self.assertIn("uint8_t intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;", body)
        for template, intent in ((2, "ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE"),
                                 (3, "ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD"),
                                 (4, "ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT"),
                                 (6, "ANDROID_CONTROL_CAPTURE_INTENT_MANUAL")):
            self.assertIn(f"templateType == {template}", body,
                          f"template {template} has no intent of its own")
            self.assertIn(intent, body, f"template {template} never uses {intent}")
        # Zero shutter lag is not something this provider advertises, so it must
        # not claim the ZSL intent either; the preview intent is its fallback.
        self.assertNotIn("ANDROID_CONTROL_CAPTURE_INTENT_ZERO_SHUTTER_LAG", body)

    def test_per_frame_logging_is_thinned_out(self):
        """A preview runs at thirty frames a second.

        Two debug lines per request fill logcat inside a minute, and the flood
        buries the app's own errors - the ones that say why no picture appears.
        Both per-frame lines therefore go through the same counter, which keeps
        the first frames (where an opening failure shows) and then reports one
        frame every two seconds.
        """
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        self.assertIn("++deliveredFrames_", session)
        throttled = session.count("deliveredFrames_ % 60 == 0")
        self.assertEqual(throttled, 2,
                         "both the frame line and the returned-buffers line need the counter")
        self.assertIn("deliveredFrames_ <= 5", session)

    def test_the_support_answer_and_the_configure_check_share_one_rule(self):
        """Two callers ask the same question, so one rule must answer both.

        The framework asks isStreamCombinationSupported before configuring and
        chooses a size for the app on the strength of the answer. When that
        answered yes to everything, an unsupported size travelled on to
        configureStreams and came back as an exception the app could only report
        as a camera error.
        """
        device = (HAL / "src" / "cameradevice.cpp").read_text(encoding="utf-8")
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        support = (HAL / "src" / "streamsupport.cpp").read_text(encoding="utf-8")
        device_body = device.split("isStreamCombinationSupported(")[1].split("return ::ndk::")[0]
        self.assertIn("isStreamConfigurationSupported", device_body,
                      "the device answers from the shared rule")
        self.assertNotIn("_aidl_return = true", device_body,
                         "the device must not promise every combination")
        session_body = session.split("CameraDeviceSession::configureStreams(", 1)[1]
        session_body = session_body.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("isStreamConfigurationSupported(in_requestedConfiguration)", session_body,
                      "the session configures by the same shared rule as the query")
        # The rule itself has to cover what the characteristics advertise.
        self.assertIn("supportedSizes()", support)
        for format_constant in ("kHalPixelFormatRgba8888", "kHalPixelFormatBlob",
                                "kHalPixelFormatImplementationDefined",
                                "kHalPixelFormatYcbcr420888"):
            self.assertIn(format_constant, support)

    def test_advertised_output_stream_limits_match_the_converters(self):
        """maxNumOutputStreams is [raw, processed non-stalling, processed stalling]."""
        characteristics = (HAL / "src" / "characteristics.cpp").read_text(encoding="utf-8")
        self.assertIn("const int32_t maxOutputStreams[3] = {0, 3, 1};", characteristics,
                      "no raw outputs, three processed preview outputs, one stalling BLOB")

    def test_stream_combination_limits_match_what_configure_accepts(self):
        """The query must not promise two JPEG streams or four processed outputs."""
        support = (HAL / "src" / "streamsupport.cpp").read_text(encoding="utf-8")
        body = support.split("bool isStreamConfigurationSupported(", 1)[1]
        self.assertIn("configuration.streams.size() <= 3", body)
        self.assertIn("blobStreams <= 1", body)
        self.assertIn("processedStreams <= 3", body)
        self.assertIn("++processedStreams", body,
                      "IMPLEMENTATION_DEFINED and YUV outputs are processed too")

    def test_a_reconfiguration_answers_the_requests_of_the_previous_one(self):
        """Stale requests describe stream ids that are about to stop existing.

        Requests still queued when the streams are replaced carry ids and buffers
        from the old configuration. Dropping them silently leaves the framework
        waiting for a result that never comes, which is how a camera works once
        and shows nothing the second time it is opened. They have to be answered.
        """
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        configure = session.split("CameraDeviceSession::configureStreams(")[1]
        configure = configure.split("CameraDeviceSession::constructDefaultRequestSettings")[0]
        self.assertIn("queued.failed = true", configure,
                      "the previous configuration's queue has to be failed, not left behind")
        self.assertIn("activeRequests_", configure)
        self.assertIn("flushDone_.wait", configure,
                      "reconfiguration must wait for the worker to return stale requests")
        self.assertNotIn("reportRequestError", configure,
                         "the worker must report stale requests in FIFO order")

    def test_errors_use_the_camera_service_status_codes(self):
        """The camera HAL contract reports service-specific statuses.

        A generic binder exception is not the ILLEGAL_ARGUMENT or
        OPERATION_NOT_SUPPORTED that CameraService dispatches on; it becomes an
        unknown failure instead of the clean error the framework expects.
        """
        for name in ("cameradevice.cpp", "cameradevicesession.cpp", "cameraprovider.cpp"):
            source = (HAL / "src" / name).read_text(encoding="utf-8")
            self.assertNotIn("fromExceptionCode", source,
                             f"{name} still returns a generic binder exception")

    def test_an_unknown_device_name_is_an_argument_error(self):
        """An empty interface is not an answer to "give me this camera".

        The provider contract requires ILLEGAL_ARGUMENT for a name it does not
        know, including one left over from a device that was unplugged. Returning
        success with a null interface makes the framework believe a camera exists
        and leaves it with nothing it can call.
        """
        provider = (HAL / "src" / "cameraprovider.cpp").read_text(encoding="utf-8")
        lookup = provider.split("CameraProvider::getCameraDeviceInterface(", 1)[1]
        lookup = lookup.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertEqual(lookup.count("Status::ILLEGAL_ARGUMENT"), 2,
                         "both the bad prefix and the unknown id must be argument errors")
        self.assertEqual(lookup.count("return ::ndk::ScopedAStatus::ok();"), 1,
                         "only the known device may return success")

    def test_a_request_without_targets_gets_a_result_not_fake_buffer_errors(self):
        """A targetless request runs 3A; it does not ask for any stream's buffer.

        Inventing a buffer for every configured stream reports ERROR_BUFFER for
        buffers the framework never submitted, which breaks the precapture
        sequence applications run before taking a picture. The request still gets
        a shutter and a metadata result; it simply has no output buffers.
        """
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        process = session.split("CameraDeviceSession::processCaptureRequest(", 1)[1]
        process = process.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertNotIn("pending.buffers.emplace_back(stream.id", process)
        deliver = session.split("void CameraDeviceSession::deliverFrame(", 1)[1]
        self.assertIn("metadata.build()", deliver)
        self.assertIn("callback_->processCaptureResult(results)", deliver)

    def test_a_second_open_does_not_steal_the_camera(self):
        """The AIDL contract answers a second open with CAMERA_IN_USE.

        Closing the first session instead would kill the preview of an
        application that is still using the camera, which is precisely what the
        framework's resource arbitration is supposed to prevent.
        """
        device = (HAL / "src" / "cameradevice.cpp").read_text(encoding="utf-8")
        opened = device.split("CameraDevice::open(", 1)[1]
        opened = opened.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("session_.lock()", opened)
        self.assertIn("Status::CAMERA_IN_USE", opened)
        self.assertNotIn("previous->close()", opened,
                         "a second open must not close the session that owns the camera")

    def test_a_closed_session_does_not_block_reopen(self):
        """A dead binder proxy must not make the next open return CAMERA_IN_USE."""
        device = (HAL / "src" / "cameradevice.cpp").read_text(encoding="utf-8")
        opened = device.split("CameraDevice::open(", 1)[1]
        opened = opened.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("existing && !existing->isClosed()", opened,
                      "only a live session owns the camera; a closed one may be replaced")
        header = (HAL / "src" / "cameradevicesession.h").read_text(encoding="utf-8")
        self.assertIn("bool isClosed();", header)
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        self.assertIn("bool CameraDeviceSession::isClosed()", session)

    def test_an_external_camera_is_announced_not_listed(self):
        """The AIDL contract reserves getCameraIdList() for internal cameras.

        An external device must be reported through the status-change callback,
        and listing it in both places would announce it twice. The test reads the
        contract itself so this rule is not left to memory of a different
        provider.
        """
        contract = (HAL / "aidl" / "android" / "hardware" / "camera" / "provider" /
                    "ICameraProvider.aidl").read_text(encoding="utf-8")
        self.assertIn("must be reported through", contract)
        self.assertIn("not in this list", contract)
        provider = (HAL / "src" / "cameraprovider.cpp").read_text(encoding="utf-8")
        listing = provider.split("CameraProvider::getCameraIdList(")[1]
        listing = listing.split("::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("_aidl_return->clear()", listing)
        self.assertIn("CameraDeviceStatus::PRESENT", provider)
        setter = provider.split("CameraProvider::setCallback(", 1)[1]
        setter = setter.split("\nvoid CameraProvider::", 1)[0]
        self.assertIn("in_callback == nullptr", setter)
        self.assertIn("Status::ILLEGAL_ARGUMENT", setter)

    def test_provider_callback_does_not_run_under_the_provider_mutex(self):
        """CameraService may re-enter the provider while handling the callback."""
        provider = (HAL / "src" / "cameraprovider.cpp").read_text(encoding="utf-8")
        setter = provider.split("CameraProvider::setCallback(", 1)[1]
        setter = setter.split("\nvoid CameraProvider::", 1)[0]
        lock_end = setter.index("}", setter.index("deviceAnnounced_ = false;"))
        self.assertLess(lock_end, setter.index("announceDevice();"),
                        "setCallback must release its mutex before invoking CameraService")
        announce = provider.split("void CameraProvider::announceDevice()", 1)[1]
        announce = announce.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("callback = callback_;", announce)
        lock_end = announce.index("}", announce.index("callback = callback_;"))
        self.assertLess(lock_end, announce.index("callback->cameraDeviceStatusChange"),
                        "the binder callback must run after the local lock is released")

    def test_a_photograph_is_stored_the_way_up_it_was_taken(self):
        """ANDROID_JPEG_ORIENTATION is the HAL's work, not the application's.

        An application says how the sensor was held and expects the provider to
        turn the picture; a provider that echoes the value without turning
        anything saves every portrait photograph on its side, which a user sees
        long after any log would have helped.
        """
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        deliver = session.split("void CameraDeviceSession::deliverFrame(", 1)[1]
        self.assertIn("jpegOrientationFor(requestSettings)", deliver,
                      "the orientation has to come from the request")
        fill = session.split("bool CameraDeviceSession::fillStreamBuffer(", 1)[1]
        fill = fill.split("\nbool CameraDeviceSession::", 1)[0]
        self.assertIn("encodeJpegYu12(jpegPixels, jpegWidth, jpegHeight, jpegStride, quality", fill)
        self.assertIn("jpegOrientationFor(settings)", fill,
                      "the encoder has to be told which way to turn the picture")
        self.assertIn("metadata.addInt32(ANDROID_JPEG_ORIENTATION, &orientation",
                      deliver, "the result has to echo the orientation the app asked for")
        # The value is snapped to a quarter turn before anything uses it.
        orientation = session.split("int32_t jpegOrientationFor(", 1)[1]
        orientation = orientation.split("\n}\n", 1)[0]
        self.assertIn("% 90 == 0", orientation)

    def test_frame_source_connect_does_not_block_camera_open(self):
        """Opening the camera must not wait for the bridge to publish a format."""
        source = (HAL / "src" / "framesource.cpp").read_text(encoding="utf-8")
        start = source.split("bool FrameSource::start(", 1)[1]
        start = start.split("\nbool FrameSource::connect", 1)[0]
        self.assertNotIn("connect()", start,
                         "start() runs on the CameraService binder thread")
        self.assertIn("std::thread", start)
        worker = source.split("void FrameSource::run() {", 1)[1]
        worker = worker.split("void FrameSource::pump() {", 1)[0]
        self.assertIn("if (!connect())", worker,
                      "the frame-source worker owns connection retries")

    def test_format_query_does_not_sleep_until_a_writer_appears(self):
        """An idle loopback node is retried by the worker, not by open()."""
        source = (HAL / "src" / "framesource.cpp").read_text(encoding="utf-8")
        self.assertNotIn("kFormatWaitMs", source)
        query = source.split("bool FrameSource::queryFormat() {", 1)[1]
        query = query.split("\nbool FrameSource::setupBuffers", 1)[0]
        self.assertNotIn("deadline", query)
        self.assertIn("VIDIOC_G_FMT", query)

    def test_frame_source_running_flag_is_atomic(self):
        """stop() writes the flag from the session thread while run() reads it."""
        header = (HAL / "src" / "framesource.h").read_text(encoding="utf-8")
        self.assertIn("std::atomic<bool> running_", header)

    def test_a_stream_that_ends_on_its_own_is_reconnected(self):
        """The bridge restarting its encoder closes the node under the reader.

        The descriptors the frame thread was reading from are gone at that point.
        A worker that simply returns leaves the session alive but never fills
        another buffer, so the preview stays black until the application closes
        and reopens the camera - while the writer is healthy again and nobody is
        reading it.
        """
        source = (HAL / "src" / "framesource.cpp").read_text(encoding="utf-8")
        worker = source.split("void FrameSource::run() {", 1)[1]
        worker = worker.split("void FrameSource::pump() {", 1)[0]
        self.assertIn("pump();", worker, "the worker has to pump, not read frames inline")
        self.assertIn("disconnect();", worker)
        # The reconnect attempt comes after the stream is torn down, not before:
        # reconnecting while the old descriptors are still held is the state the
        # loopback device refuses to give out again.
        self.assertLess(worker.index("if (!connect())"), worker.index("pump();"),
                        "each worker iteration connects before reading frames")
        self.assertLess(worker.index("pump();"), worker.index("disconnect();"),
                        "the stream has to be torn down before the next loop iteration")
        # A failed reconnect has to wait before trying again, or a node that is
        # still away becomes a busy loop in a vendor process.
        failed = worker.split("if (!connect())", 1)[1].split("\n        }", 1)[0]
        self.assertIn("usleep", failed, "a failed reconnect has to wait before retrying")

    def test_buffer_ids_are_cached_and_reused(self):
        """StreamBuffer.aidl requires a bufferId-to-handle map for the session.

        The first submission carries both id and handle; later submissions carry
        only the id and a null handle. Without the cache a perfectly valid reused
        preview buffer looks empty and comes back as ERROR_BUFFER.
        """
        header = (HAL / "src" / "cameradevicesession.h").read_text(encoding="utf-8")
        self.assertIn("bufferCache_", header)
        source = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        process = source.split("CameraDeviceSession::processCaptureRequest(", 1)[1]
        process = process.split("\\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("buffer.bufferId", process)
        self.assertIn("bufferCache_.find", process)
        self.assertIn("in_cachesToRemove", process)
        self.assertIn("bufferCache_.erase", process)
        configure = source.split("CameraDeviceSession::configureStreams(", 1)[1]
        configure = configure.split("\\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("bufferCache_", configure,
                      "removed streams must drop their cached handles")

    def test_a_rejected_graphics_handle_has_its_fds_closed(self):
        """If createFromHandle refuses the handle, ownership stays with us.

        The handle now owns duplicated descriptors. Freeing only the native
        handle structure leaks every one of them on the error path, so a buffer
        the framework allocated with an incompatible format leaks an fd per
        frame.
        """
        source = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        failure = source.split("if (created != 0) {", 1)[1].split("\\n    }", 1)[0]
        self.assertIn("native->numFds", failure)
        self.assertIn("::close", failure)

    def test_jpeg_max_size_covers_the_largest_advertised_blob_stream(self):
        """The framework allocates every BLOB buffer from android.jpeg.maxSize.

        The provider advertises JPEG streams larger than the loopback sensor, so
        the maximum must come from the largest advertised stream, with room for
        the CameraBlob transport header the HAL writes at the end of the buffer.
        """
        characteristics = (HAL / "src" / "characteristics.cpp").read_text(encoding="utf-8")
        block = characteristics.split("int32_t jpegMaxSize", 1)[1]
        block = block.split("builder.addInt32(ANDROID_JPEG_MAX_SIZE", 1)[0]
        self.assertIn("sizeList()", block)
        self.assertIn("sizeof(", block)
        self.assertIn("CameraBlob", block)
        self.assertNotIn("sensorWidth * sensorHeight * 3 / 2", block)

    def test_jpeg_buffers_end_with_the_camera_blob_transport_header(self):
        """CameraBlobId.aidl requires the header at buffer_size-sizeof(CameraBlob).

        Without it the framework cannot tell where the JPEG ends and the zero
        padding after it becomes part of the image, so a still capture may fail
        to decode even though the encoder produced a valid JPEG.
        """
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        fill = session.split("bool CameraDeviceSession::fillStreamBuffer(", 1)[1]
        fill = fill.split("\nvoid CameraDeviceSession::reportBufferError", 1)[0]
        self.assertIn("CameraBlob", fill)
        self.assertIn("CameraBlobId::JPEG", fill)
        self.assertIn("headerSize = sizeof(", fill)
        self.assertIn("capacity - headerSize", fill)
        self.assertIn("jpeg.size() + headerSize <= capacity", fill)

    def test_the_graphics_handle_gets_its_own_fd_duplicates(self):
        """AHardwareBuffer takes ownership of the handle it is given.

        Passing the CachedBuffer's own descriptor numbers transfers ownership of
        them to GraphicBuffer, but ~CachedBuffer still closes the same numbers
        when the request goes away. That double close can shut down an unrelated
        socket or epoll instance that reused the number in between.
        """
        source = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        helper = source.split("native_handle_t* makeNativeHandle(", 1)[1]
        helper = helper.split("\\nCachedBuffer cacheFrom(", 1)[0]
        self.assertIn("dup(cached.fds[i])", helper,
                      "the handle must own duplicates, not the cache's descriptors")
        self.assertNotIn("handle->data[i] = cached.fds[i];", helper)

    def test_a_writer_changing_resolution_is_not_read_with_stale_dimensions(self):
        """The loopback writer may change resolution while the reader stays open.

        The host streamer preserves the webcam's aspect ratio, so switching from
        4:3 to 16:9 changes the V4L2 format under an existing camera session. A
        reader that keeps using the dimensions cached at connect time interprets
        the new planes with the old strides and delivers a corrupted picture.
        """
        source = (HAL / "src" / "framesource.cpp").read_text(encoding="utf-8")
        pump = source.split("void FrameSource::pump() {", 1)[1]
        self.assertIn("VIDIOC_G_FMT", pump,
                      "the current format has to be read from the device, not from the cache")
        self.assertIn("captured.width = current.fmt.pix.width", pump)
        self.assertIn("captured.height = current.fmt.pix.height", pump)
        self.assertIn("captured.fourcc = current.fmt.pix.pixelformat", pump)
        self.assertNotIn("captured.width = frame_.width", pump)

    def test_an_errored_request_returns_every_buffer_it_was_given(self):
        """ERROR_REQUEST closes a frame, not the application's buffer queue.

        The AIDL contract requires every output buffer of a request that fails
        before processing to come back in BufferStatus.ERROR. Sending only the
        error notification leaves the framework waiting for buffers that never
        return, so after the first starved request there is nothing left for the
        next one to submit.
        """
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        body = session.split("void CameraDeviceSession::reportRequestError(", 1)[1]
        body = body.split("\nvoid CameraDeviceSession::", 1)[0]
        self.assertIn("callback_->notify", body, "the framework must be told the request failed")
        self.assertIn("callback_->processCaptureResult", body,
                      "the buffers must come back with the error result")
        self.assertIn("errorBuffer(attached.first, attached.second)", body,
                      "every attached buffer has to be returned")
        helper = session.split("StreamBuffer errorBuffer(", 1)[1].split("\n}", 1)[0]
        self.assertIn("BufferStatus::ERROR", helper)
        self.assertIn("releaseFence", helper,
                      "a buffer that was never written still has an acquire fence to return")
        self.assertIn("dup(handle.acquireFenceFd)", helper)
        self.assertLess(body.index("callback_->notify"), body.index("callback_->processCaptureResult"),
                        "the error notification precedes the result that completes it")

    def test_the_default_template_covers_every_advertised_request_key(self):
        """The AIDL contract says a default template includes all request controls.

        Advertising a request key and leaving it out of the template makes the
        framework's own default incomplete, and an application that builds from
        the template gets a setting the HAL never described.
        """
        characteristics = (HAL / "src" / "characteristics.cpp").read_text(encoding="utf-8")
        keys = characteristics.split("const int32_t requestKeys[] = {", 1)[1].split("};", 1)[0]
        advertised = set(re.findall(r"ANDROID_[A-Z0-9_]+", keys))
        template = characteristics.split("std::vector<uint8_t> buildDefaultRequestSettings(", 1)[1]
        included = set(re.findall(r"builder\.add\w+\(\s*(ANDROID_[A-Z0-9_]+)", template))
        self.assertFalse(advertised - included,
                         f"advertised but absent from the template: {sorted(advertised - included)}")

    def test_no_callback_is_made_while_the_session_lock_is_held(self):
        """A callback is a call into the framework; it does not belong under the lock.

        flush(), signalStreamFlush() and configureStreams() all answer requests
        that are leaving the queue. Reporting each one from inside the critical
        section makes the session's own lock wait on the framework, so a slow
        callback stalls the worker thread that fills frames.
        """
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        for name in ("CameraDeviceSession::flush()", "CameraDeviceSession::signalStreamFlush(",
                     "CameraDeviceSession::configureStreams(",
                     "CameraDeviceSession::processCaptureRequest("):
            body = session.split(name, 1)[1]
            body = body.split("\n::ndk::ScopedAStatus ", 1)[0]
            lock_at = body.find("std::lock_guard<std::mutex> lock(mutex_);")
            if lock_at < 0:
                continue
            # The callback may only appear after the block that holds the lock.
            locked = body[lock_at:body.find("\n    }", lock_at)]
            self.assertNotIn("reportRequestError", locked,
                             f"{name} answers requests while holding the session lock")

    def test_the_first_request_allows_time_for_the_bridge_to_start(self):
        """Async open must not turn a slow bridge startup into an instant request error."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        self.assertIn("kInitialFrameTimeoutMs = 5000", session)
        self.assertIn("kSteadyStateFrameTimeoutMs = 1000", session)
        worker = session.split("void CameraDeviceSession::workerLoop()", 1)[1]
        worker = worker.split("\nvoid CameraDeviceSession::deliverFrame", 1)[0]
        self.assertIn("startupFrameWaitDone_ ? kSteadyStateFrameTimeoutMs", worker)
        self.assertIn(": kInitialFrameTimeoutMs", worker)
        self.assertIn("startupFrameWaitDone_ = true", worker)
        configure = session.split("CameraDeviceSession::configureStreams(", 1)[1]
        configure = configure.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("startupFrameWaitDone_ = false", configure,
                      "a new stream configuration gets its own startup wait")

    def test_a_starved_frame_source_fails_the_whole_backlog(self):
        """The queue has to drain at the rate the pipeline fails, not at one per second.

        When no frame arrives the request being served cannot complete, and any
        request queued behind it is going to fail in the same second. Reporting
        one per timeout lets the framework keep submitting into a queue that
        drains slower than it fills, until its in-flight list is full and the
        camera app is talking to a device that stopped answering.
        """
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        timeout = session.split(
            "if (!frameSource_.waitForFrame(frame, frameTimeoutMs, cancellationGeneration)) {")[1]
        branch = timeout.split("// Nothing arrived from the host.", 1)[1].split("continue;", 1)[0]
        self.assertIn("for (auto& queued : pending_)", branch,
                      "the whole backlog has to be marked, not just the request in hand")
        self.assertIn("queued.failed = true", branch,
                      "queued requests must drain without one timeout per frame")
        self.assertNotIn("reportRequestError(queued", branch,
                         "the worker must report the backlog later in FIFO order")

    def test_a_cancelled_flush_does_not_fail_unrelated_backlog(self):
        """A targeted stream flush must not turn into a whole-queue starvation error."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        worker = session.split("void CameraDeviceSession::workerLoop()", 1)[1]
        worker = worker.split("\nvoid CameraDeviceSession::deliverFrame", 1)[0]
        wait_failure = worker.split("if (!frameSource_.waitForFrame", 1)[1]
        self.assertIn("failed = request->failed", wait_failure)
        self.assertIn("if (failed)", wait_failure)
        self.assertLess(wait_failure.index("if (failed)"),
                        wait_failure.index("for (auto& queued : pending_)"),
                        "an already-failed request must be returned before starving the backlog")

    def test_flush_quiesces_the_active_request_and_the_queue(self):
        """flush() must not return while the worker still owns a request.

        Draining only pending_ lets the worker emit a late result after the
        framework has reconfigured or closed the session. The flush state also
        makes a request racing with flush() pending work that must be drained.
        """
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        flush = session.split("CameraDeviceSession::flush()", 1)[1]
        flush = flush.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("flushing_ = true", flush)
        self.assertIn("activeRequests_", flush)
        self.assertIn("pending_", flush)
        self.assertIn("frameSource_.cancelWait()", flush,
                      "an active frame wait must be woken instead of delaying flush")
        self.assertIn("flushDone_.wait", flush)
        self.assertIn("pending_.empty() && activeRequests_.empty()", flush)
        process = session.split("CameraDeviceSession::processCaptureRequest(", 1)[1]
        process = process.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("if (flushing_)", process,
                      "a request submitted during flush must be failed and drained")

    def test_close_returns_every_accepted_request_before_the_callback_goes_away(self):
        """close() must complete queued and active requests, not silently lose them."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        close = session.split("CameraDeviceSession::close()", 1)[1]
        close = close.split("\nbool CameraDeviceSession::", 1)[0]
        self.assertIn("activeRequests_", close)
        self.assertIn("queued.failed = true", close)
        self.assertIn("frameSource_.cancelWait()", close)
        self.assertIn("worker_.join()", close)
        self.assertLess(close.index("worker_.join()"), close.index("callback_.reset()"),
                        "the worker must finish before its callback is reset")

    def test_only_the_worker_thread_emits_capture_results(self):
        """Errors from flush/configure/overflow must not overtake older frames.

        ICameraDeviceCallback requires one processCaptureResult at a time and
        per-stream FIFO order. Routing both normal and error results through the
        worker gives both properties without a second result dispatcher.
        """
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        self.assertEqual(session.count("callback_->processCaptureResult"), 3,
                         "only request errors, stream-flush errors and frames may return results")
        for name in ("CameraDeviceSession::processCaptureRequest(",
                     "CameraDeviceSession::flush()",
                     "CameraDeviceSession::configureStreams(",
                     "CameraDeviceSession::signalStreamFlush("):
            body = session.split(name, 1)[1].split("\n::ndk::ScopedAStatus ", 1)[0]
            self.assertNotIn("reportRequestError", body,
                             f"{name} must leave ordered error delivery to the worker")
            self.assertNotIn("processCaptureResult", body)
        worker = session.split("void CameraDeviceSession::workerLoop()", 1)[1]
        worker = worker.split("\nvoid CameraDeviceSession::deliverFrame", 1)[0]
        self.assertIn("reportRequestError", worker)
        self.assertIn("deliverFrame", worker)

    def test_signal_stream_flush_ignores_a_stale_configuration_generation(self):
        """A delayed signal must not fail requests from the new configuration."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        signal = session.split("CameraDeviceSession::signalStreamFlush(", 1)[1]
        signal = signal.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("in_streamConfigCounter < streamConfigCounter_", signal)
        self.assertNotIn("reportRequestError", signal,
                         "direct reporting here would bypass the worker's FIFO ordering")

    def test_signal_stream_flush_returns_designated_buffers_through_the_worker(self):
        """The AIDL contract requires targeted buffers back before configureStreams."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        signal = session.split("CameraDeviceSession::signalStreamFlush(", 1)[1]
        signal = signal.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("in_streamIds.empty()", signal)
        self.assertIn("markStreamFlushed(queued, in_streamIds)", signal)
        self.assertIn("markStreamFlushed(*active, in_streamIds)", signal)
        self.assertIn("bool signalled = false", signal)
        self.assertIn("signalled = markStreamFlushed", signal)
        self.assertIn("if (signalled)", signal,
                      "an unmatched flush must not cancel an unrelated active request")
        self.assertIn("frameSource_.cancelWait()", signal)
        self.assertIn("requestReady_.notify_all()", signal)
        self.assertNotIn("reportRequestError", signal,
                         "results must still be emitted by the worker in FIFO order")
        self.assertNotIn("queued.failed = true", signal,
                         "a partial stream flush must not fail the whole request")
        self.assertNotIn("active->failed = true", signal,
                         "a partial stream flush must not fail the whole request")
        self.assertLess(signal.index("in_streamConfigCounter < streamConfigCounter_"),
                        signal.index("markStreamFlushed(queued"),
                        "a stale signal must not touch requests from a new configuration")

    def test_queued_stream_flush_does_not_fail_an_unrelated_active_request(self):
        """A targeted queued request must not abort the frame already in flight."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        signal = session.split("CameraDeviceSession::signalStreamFlush(", 1)[1]
        signal = signal.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertNotIn("activeRequests_.front()->failed = true", signal)
        worker = session.split("void CameraDeviceSession::workerLoop()", 1)[1]
        worker = worker.split("\nvoid CameraDeviceSession::deliverFrame", 1)[0]
        self.assertIn("cancellationGeneration() != cancellationGeneration", worker,
                      "a flush cancellation must be retried, not mistaken for starvation")

    def test_stream_flush_returns_only_designated_buffers(self):
        header = (HAL / "src" / "cameradevicesession.h").read_text(encoding="utf-8")
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        self.assertIn("flushFailedStreams", header)
        self.assertIn("reportStreamFlush", header)
        body = session.split("bool CameraDeviceSession::reportStreamFlush(", 1)[1]
        body = body.split("\nvoid CameraDeviceSession::", 1)[0]
        self.assertNotIn("reportBufferError", body,
                         "a later whole-request failure must not follow an ERROR_BUFFER notify")
        self.assertIn("errorBuffer", body)
        self.assertIn("processCaptureResult", body)
        worker = session.split("void CameraDeviceSession::workerLoop()", 1)[1]
        worker = worker.split("\nvoid CameraDeviceSession::deliverFrame", 1)[0]
        self.assertIn("reportStreamFlush", worker)
        self.assertLess(worker.index("reportStreamFlush"), worker.index("deliverFrame"),
                        "targeted buffers must be removed before normal frame delivery")

    def test_stream_flush_fails_a_request_only_when_every_output_is_targeted(self):
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        body = session.split("bool CameraDeviceSession::markStreamFlushed(", 1)[1]
        body = body.split("\nvoid CameraDeviceSession::", 1)[0]
        self.assertIn("std::all_of", body)
        self.assertIn("request.failed = true", body)
        self.assertIn("flushFailedStreams", body)

    def test_stream_flush_cannot_race_normal_delivery(self):
        header = (HAL / "src" / "cameradevicesession.h").read_text(encoding="utf-8")
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        self.assertIn("bool delivering = false", header)
        mark = session.split("bool CameraDeviceSession::markStreamFlushed(", 1)[1]
        mark = mark.split("\nvoid CameraDeviceSession::", 1)[0]
        self.assertIn("if (request.delivering)", mark)
        report = session.split("bool CameraDeviceSession::reportStreamFlush(", 1)[1]
        report = report.split("\nvoid CameraDeviceSession::", 1)[0]
        self.assertIn("bool forDelivery", report)
        self.assertIn("if (request.failed)", report)
        self.assertLess(report.index("if (request.failed)"),
                        report.index("request.delivering = true"),
                        "an all-output flush that raced the check must use ERROR_REQUEST")
        self.assertIn("request.delivering = true", report)
        worker = session.split("void CameraDeviceSession::workerLoop()", 1)[1]
        worker = worker.split("\nvoid CameraDeviceSession::deliverFrame", 1)[0]
        self.assertIn("reportStreamFlush(*request, true)", worker)
        self.assertIn("reportStreamFlush(*queued, true)", worker)
        active = worker.split("reportStreamFlush(*request, true)", 1)[1].split("break;", 1)[0]
        self.assertIn("failed = request->failed", active,
                      "the worker must recheck failure after claiming delivery")
        batch = worker.split("reportStreamFlush(*queued, true)", 1)[1].split("deliverFrame", 1)[0]
        self.assertIn("failed = queued->failed", batch,
                      "a queued all-output flush must not become a silent buffer-only result")

    def test_empty_settings_repeat_the_previous_request(self):
        """CaptureRequest.aidl defines an empty settings blob as 'same as last'."""
        header = (HAL / "src" / "cameradevicesession.h").read_text(encoding="utf-8")
        self.assertIn("lastSettings_", header)
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        process = session.split("CameraDeviceSession::processCaptureRequest(", 1)[1]
        process = process.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("request.settings.metadata.empty()", process)
        self.assertIn("pending.settings = lastSettings_", process)
        self.assertIn("malformed = true", process,
                      "the first request after configure cannot have empty settings")
        configure = session.split("CameraDeviceSession::configureStreams(", 1)[1]
        configure = configure.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("lastSettings_.clear()", configure)

    def test_targetless_request_errors_do_not_emit_an_empty_result(self):
        """ERROR_REQUEST alone completes a request that has no output buffers."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        body = session.split("void CameraDeviceSession::reportRequestError(", 1)[1]
        body = body.split("\nvoid CameraDeviceSession::", 1)[0]
        self.assertIn("if (request.buffers.empty())", body)
        self.assertLess(body.index("if (request.buffers.empty())"),
                        body.index("callback_->processCaptureResult"),
                        "a targetless error must stop after its notification")

    def test_start_is_single_use_and_rejected_after_close(self):
        """A duplicate start must not replace a joinable worker or revive a closed session."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        start = session.split("CameraDeviceSession::start(", 1)[1]
        start = start.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("if (closed_)", start)
        self.assertIn("if (workerRunning_)", start)
        self.assertIn("workerRunning_ = true", start)
        self.assertIn("Status::INTERNAL_ERROR", start)

    def test_session_worker_thread_failure_stops_the_frame_source(self):
        """A failed worker thread must not leave a reader running without a consumer."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        start = session.split("CameraDeviceSession::start(", 1)[1]
        start = start.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("catch (const std::system_error", start)
        self.assertIn("frameSource_.stop()", start)
        self.assertIn("callback_.reset()", start)

    def test_session_methods_reject_calls_after_close(self):
        """Every session method except close/repeatingRequestEnd must fail after close."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        for name in ("CameraDeviceSession::configureStreams(",
                     "CameraDeviceSession::constructDefaultRequestSettings(",
                     "CameraDeviceSession::flush()",
                     "CameraDeviceSession::getCaptureRequestMetadataQueue(",
                     "CameraDeviceSession::getCaptureResultMetadataQueue(",
                     "CameraDeviceSession::isReconfigurationRequired(",
                     "CameraDeviceSession::processCaptureRequest(",
                     "CameraDeviceSession::signalStreamFlush(",
                     "CameraDeviceSession::switchToOffline("):
            body = session.split(name, 1)[1].split("\n::ndk::ScopedAStatus ", 1)[0]
            self.assertIn("closed_", body, f"{name} must reject a closed session")
            self.assertTrue("INTERNAL_ERROR" in body or "internalError()" in body,
                            f"{name} must return the contract's post-close status")

    def test_unsupported_request_templates_are_rejected(self):
        """MANUAL/ZSL/vendor templates must not silently get automatic defaults."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        body = session.split("CameraDeviceSession::constructDefaultRequestSettings(", 1)[1]
        body = body.split("\n::ndk::ScopedAStatus ", 1)[0]
        for supported in ("RequestTemplate::PREVIEW", "RequestTemplate::STILL_CAPTURE",
                          "RequestTemplate::VIDEO_RECORD", "RequestTemplate::VIDEO_SNAPSHOT"):
            self.assertIn(supported, body)
        self.assertIn("ILLEGAL_ARGUMENT", body)
        self.assertIn("in_type != RequestTemplate::VIDEO_SNAPSHOT", body,
                      "all other templates, including MANUAL and ZSL, must be rejected")

    def test_inline_settings_are_required_when_no_fmq_is_offered(self):
        """CaptureRequest.fmqSettingsSize must be zero for this inline-only session."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        process = session.split("CameraDeviceSession::processCaptureRequest(", 1)[1]
        process = process.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("request.fmqSettingsSize != 0", process)
        self.assertIn("malformed = true", process)

    def test_a_frame_wait_can_be_cancelled_without_a_frame(self):
        """flush()/close() must be able to wake the worker's V4L2 wait immediately."""
        header = (HAL / "src" / "framesource.h").read_text(encoding="utf-8")
        source = (HAL / "src" / "framesource.cpp").read_text(encoding="utf-8")
        self.assertIn("void cancelWait()", header)
        self.assertIn("cancellationGeneration()", header)
        self.assertIn("waitGeneration_", header)
        self.assertIn("void FrameSource::cancelWait()", source)
        wait = source.split("bool FrameSource::waitForFrame(", 1)[1]
        self.assertIn("waitGeneration_ != generation", wait)
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        worker = session.split("void CameraDeviceSession::workerLoop()", 1)[1]
        self.assertLess(worker.index("frameSource_.cancellationGeneration()"),
                        worker.index("failed = request->failed"),
                        "the generation must be captured before the failed-state check")
        self.assertIn("waitForFrame(frame, frameTimeoutMs, cancellationGeneration)", worker,
                      "a cancellation before the wait must still be observed")

    def test_disabled_3a_controls_report_inactive_states(self):
        """CONTROL_MODE_OFF must not claim AE/AWB converged."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        deliver = session.split("void CameraDeviceSession::deliverFrame(", 1)[1]
        self.assertIn("requestSettings.byteValue(ANDROID_CONTROL_MODE", deliver)
        self.assertIn("controlsOff ? ANDROID_CONTROL_AE_STATE_INACTIVE", deliver)
        self.assertIn("controlsOff ? ANDROID_CONTROL_AWB_STATE_INACTIVE", deliver)

    def test_jpeg_uses_requested_quality_and_stream_dimensions(self):
        """JPEG_QUALITY is a request control and BLOB size is the stream size."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        fill = session.split("bool CameraDeviceSession::fillStreamBuffer(", 1)[1]
        fill = fill.split("\nvoid CameraDeviceSession::reportBufferError", 1)[0]
        self.assertIn("settings.byteValue(ANDROID_JPEG_QUALITY, 90)", fill,
                      "JPEG_QUALITY is a BYTE tag, not an int32")
        self.assertIn("std::min(100, std::max(1, quality))", fill)
        self.assertIn("frame.width != width || frame.height != height", fill,
                      "the JPEG must be scaled to the configured BLOB stream")
        self.assertIn("jpegWidth = width", fill)
        self.assertIn("jpegHeight = height", fill)
        self.assertIn("jpegStride = width", fill)

    def test_blob_descriptor_is_one_row_of_the_configured_buffer_size(self):
        """Android rejects BLOB descriptors whose height is not one."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        fill = session.split("bool CameraDeviceSession::fillStreamBuffer(", 1)[1]
        fill = fill.split("\nvoid CameraDeviceSession::reportBufferError", 1)[0]
        self.assertIn("description.width = stream.isBlob", fill)
        self.assertIn("static_cast<uint32_t>(stream.bufferSize)", fill)
        self.assertIn("description.height = stream.isBlob ? 1", fill)
        self.assertIn("description.stride = stream.isBlob", fill)

    def test_blob_buffer_is_unlocked_after_the_jpeg_write(self):
        """A locked BLOB cannot be returned to the framework for decoding."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        fill = session.split("bool CameraDeviceSession::fillStreamBuffer(", 1)[1]
        fill = fill.split("\nvoid CameraDeviceSession::reportBufferError", 1)[0]
        blob = fill.split("if (stream.isBlob || format == AHARDWAREBUFFER_FORMAT_BLOB)", 1)[1]
        blob = blob.split("} else if (isYuv420Format", 1)[0]
        self.assertIn("AHardwareBuffer_unlock(hardwareBuffer, nullptr)", blob)
        self.assertLess(blob.index("memcpy(mapped, jpeg.data()"),
                                  blob.index("AHardwareBuffer_unlock(hardwareBuffer, nullptr)"))

    def test_a_blob_stream_refuses_a_non_blob_buffer(self):
        """The JPEG transport header must never be written into a pixel buffer."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        fill = session.split("bool CameraDeviceSession::fillStreamBuffer(", 1)[1]
        fill = fill.split("\nvoid CameraDeviceSession::reportBufferError", 1)[0]
        self.assertIn("stream.isBlob && format != AHARDWAREBUFFER_FORMAT_BLOB", fill)

    def test_the_source_stride_is_used_for_every_conversion(self):
        """V4L2 bytesperline can exceed width; using width reads padded rows wrong."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        fill = session.split("bool CameraDeviceSession::fillStreamBuffer(", 1)[1]
        fill = fill.split("\nvoid CameraDeviceSession::reportBufferError", 1)[0]
        self.assertGreaterEqual(fill.count("frame.stride"), 3,
                                "JPEG, YUV and RGBA all need the source row stride")
        self.assertNotIn("frame.width, frame.height, frame.width", fill)

    def test_buffer_dimensions_and_plane_strides_are_validated(self):
        """A mismatched gralloc buffer must fail before a write can overrun it."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        fill = session.split("bool CameraDeviceSession::fillStreamBuffer(", 1)[1]
        fill = fill.split("\nvoid CameraDeviceSession::reportBufferError", 1)[0]
        self.assertIn("actual.width != 0 && actual.width < width", fill)
        self.assertIn("actual.height != 0 && actual.height < height", fill)
        self.assertIn("actual.stride < width", fill)
        self.assertIn("planes.planes[0].rowStride < width", fill)
        self.assertIn("chromaWidth = (width + 1) / 2", fill)
        self.assertIn("planes.planes[1].rowStride < chromaWidth", fill)
        self.assertIn("planes.planes[2].rowStride < chromaWidth", fill)
        self.assertIn("planes.planes[1].pixelStride == 0", fill)
        self.assertIn("planes.planes[2].pixelStride == 0", fill)

    def test_yuv_lock_failure_and_plane_count_are_distinguished(self):
        """A successful lock owns the fence even when the plane count is wrong."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        fill = session.split("bool CameraDeviceSession::fillStreamBuffer(", 1)[1]
        fill = fill.split("\nvoid CameraDeviceSession::reportBufferError", 1)[0]
        self.assertIn("if (locked != 0)", fill)
        self.assertIn("else if (planes.planeCount < 3)", fill)
        plane_branch = fill.split("else if (planes.planeCount < 3)", 1)[1]
        plane_branch = plane_branch.split("} else {", 1)[0]
        self.assertIn("AHardwareBuffer_unlock(hardwareBuffer, nullptr)", plane_branch,
                      "a successful lock must be released even for an invalid plane count")

    def test_successful_lock_with_null_mapping_keeps_fence_ownership(self):
        """Only a failed lock leaves the duplicate fence for the caller to close."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        helper = session.split("bool CameraDeviceSession::lockBuffer(", 1)[1]
        helper = helper.split("\nbool CameraDeviceSession::fillStreamBuffer", 1)[0]
        self.assertIn("if (locked == 0)", helper)
        self.assertIn("if (*mapped != nullptr)", helper)
        self.assertLess(helper.index("if (locked == 0)"), helper.index("::close(fence)"),
                        "a successful lock consumes the fence even if mapping is null")
        self.assertIn("AHardwareBuffer_unlock(buffer, nullptr)", helper,
                      "a successful lock with no mapping must still be released")

    def test_rgb888_is_not_written_as_rgba8888(self):
        """RGB_888 is three bytes per pixel; the RGBA writer would overrun it."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        helper = session.split("bool isRgbaFormat(", 1)[1].split("\n}", 1)[0]
        self.assertNotIn("AHARDWAREBUFFER_FORMAT_R8G8B8_UNORM", helper)
        self.assertIn("AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM", helper)

    def test_thumbnail_sizes_do_not_promise_unsupported_images(self):
        """The encoder has no thumbnail path, so only the zero size is honest."""
        characteristics = (HAL / "src" / "characteristics.cpp").read_text(encoding="utf-8")
        self.assertIn("const int32_t thumbnailSizes[] = {0, 0};", characteristics)
        self.assertIn("ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, thumbnailSizes, 2",
                      characteristics)

    def test_face_detect_mode_is_not_a_static_characteristic(self):
        """It is a request/result key, not an entry in availableCharacteristicsKeys."""
        characteristics = (HAL / "src" / "characteristics.cpp").read_text(encoding="utf-8")
        keys = characteristics.split("const int32_t characteristicsKeys[] = {", 1)[1]
        keys = keys.split("};", 1)[0]
        self.assertNotIn("ANDROID_STATISTICS_FACE_DETECT_MODE", keys)
        self.assertIn("ANDROID_STATISTICS_FACE_DETECT_MODE", characteristics)

    def test_explicit_stream_dataspace_is_respected(self):
        """HalStream.aidl requires the requested dataspace for explicit formats."""
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        configure = session.split("CameraDeviceSession::configureStreams(", 1)[1]
        configure = configure.split("\n::ndk::ScopedAStatus ", 1)[0]
        self.assertIn("requested.dataSpace", configure)
        self.assertIn("implementationDefined", configure,
                      "only IMPLEMENTATION_DEFINED may use an override dataspace")
        self.assertIn("stream.dataSpace = implementationDefined ? Dataspace::UNKNOWN",
                      configure, "the fill path must use the override dataspace it advertised")
        fill = session.split("bool CameraDeviceSession::fillStreamBuffer(", 1)[1]
        self.assertIn("convertRgbaToYuv420", fill,
                      "YUV output must be converted, not relabelled, for its dataspace")
        self.assertIn("dataspaceIsBt709(stream.dataSpace, width, height)", fill)
        self.assertIn("dataspaceIsLimited(stream.dataSpace)", fill)

    def test_unsupported_yuv_dataspaces_are_rejected(self):
        """BT.2020/P3/other matrices must not be filled with BT.601 bytes."""
        support = (HAL / "src" / "streamsupport.cpp").read_text(encoding="utf-8")
        self.assertIn("isSupportedYuvDataspace(stream.dataSpace)", support)
        helper = support.split("bool isSupportedYuvDataspace(", 1)[1]
        helper = helper.split("\n}", 1)[0]
        for allowed in ("Dataspace::UNKNOWN", "Dataspace::JFIF", "Dataspace::BT601_625",
                        "Dataspace::BT601_525", "Dataspace::BT709",
                        "Dataspace::BT709_FULL_RANGE"):
            self.assertIn(allowed, helper)
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        self.assertIn("return range == 0 || range == (2 << 27);", session,
                      "UNKNOWN/unspecified YCbCr range is limited by contract")

    def test_reconnect_unmaps_each_buffer_with_its_real_length(self):
        """munmap(length=0) fails and leaks every mapping on each reconnect."""
        source = (HAL / "src" / "framesource.cpp").read_text(encoding="utf-8")
        teardown = source.split("void FrameSource::teardownBuffers()", 1)[1]
        teardown = teardown.split("\nvoid FrameSource::run()", 1)[0]
        self.assertIn("bufferLengths_[index]", teardown)
        self.assertNotIn("munmap(mapped, 0)", teardown)

    def test_any_source_format_change_reconnects_before_conversion(self):
        """A smaller/different format also invalidates the dequeued buffer."""
        source = (HAL / "src" / "framesource.cpp").read_text(encoding="utf-8")
        pump = source.split("void FrameSource::pump()", 1)[1]
        self.assertIn("captured.stride != lastStride", pump)
        self.assertIn("captured.fourcc != lastFourcc", pump)
        changed = pump.split("if (captured.width != lastWidth", 1)[1]
        changed = changed.split("const size_t chromaHeight", 1)[0]
        self.assertIn("requeue()", changed)
        self.assertIn("break;", changed)

    def test_reconnect_retires_a_frame_from_the_old_mapping(self):
        """An unpublished old frame must not be relabelled with the new format."""
        source = (HAL / "src" / "framesource.cpp").read_text(encoding="utf-8")
        disconnect = source.split("void FrameSource::disconnect()", 1)[1]
        disconnect = disconnect.split("\nvoid FrameSource::stop()", 1)[0]
        self.assertIn("frame_.planes.clear()", disconnect)
        self.assertIn("seenSerial_ = frameSerial_", disconnect)
        self.assertIn("frame_.timestampNs = 0", disconnect)

    def test_non_yu12_or_short_source_frames_are_rejected(self):
        """The converters only understand complete planar YU12 frames."""
        source = (HAL / "src" / "framesource.cpp").read_text(encoding="utf-8")
        pump = source.split("void FrameSource::pump()", 1)[1]
        self.assertIn("captured.fourcc != kExpectedFourcc", pump)
        self.assertIn("used < requiredBytes", pump)
        self.assertIn("used > capacity", pump)

    def test_each_stream_reports_the_buffer_the_framework_really_allocated(self):
        """What was asked for against what was allocated, once per stream.

        A preview that stays black is nearly always those two disagreeing - a YUV
        surface filled as RGBA, a stride that is not the width - and neither the
        framework nor the app logs the other side, so the HAL has to say both.
        """
        session = (HAL / "src" / "cameradevicesession.cpp").read_text(encoding="utf-8")
        self.assertIn("AHardwareBuffer_describe(hardwareBuffer, &actual)", session)
        self.assertIn("asked for %ux%u format 0x%x", session)
        self.assertIn("the buffer is %ux%u", session)
        # Once per stream, and again after a reconfiguration.
        self.assertIn("describedStreams_.push_back(stream.id)", session)
        self.assertIn("describedStreams_.clear()", session)

    def test_provider_registers_the_declared_service_name(self):
        provider = (HAL / "src" / "cameraprovider.h").read_text(encoding="utf-8")
        names = re.findall(r'kServiceName\s*=\s*"([^"]+)"', provider)
        self.assertEqual(names, [
            "android.hardware.camera.provider.ICameraProvider/external/0",
        ])


if __name__ == "__main__":
    unittest.main()
