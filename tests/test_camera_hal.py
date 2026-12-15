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

    def test_provider_registers_the_declared_service_name(self):
        provider = (HAL / "src" / "cameraprovider.h").read_text(encoding="utf-8")
        names = re.findall(r'kServiceName\s*=\s*"([^"]+)"', provider)
        self.assertEqual(names, [
            "android.hardware.camera.provider.ICameraProvider/external/0",
        ])


if __name__ == "__main__":
    unittest.main()
