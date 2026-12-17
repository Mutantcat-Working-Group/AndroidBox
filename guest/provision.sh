#!/bin/bash
# Run only inside a disposable/dedicated Debian-family QEMU Linux guest.
set -euo pipefail

if [[ ${1:-} != --dedicated-guest ]]; then
    echo "Usage: sudo bash guest/provision.sh --dedicated-guest" >&2
    echo "This installs an automatic-login graphical session inside a dedicated VM." >&2
    exit 2
fi
if [[ $EUID != 0 ]] || ! systemd-detect-virt --vm --quiet; then
    echo "Run as root inside a dedicated Linux virtual machine." >&2
    exit 1
fi
source_dir=$(cd -- "$(dirname -- "$0")/.." && pwd)
if [[ ! -f $source_dir/Makefile || ! -f $source_dir/androidbox.py ]]; then
    echo "provision.sh: payload has no top-level Makefile/androidbox.py (packaging error)" >&2
    exit 1
fi

apt-get update
apt-get install -y make lxc python3 python3-dbus python3-gi python3-setuptools \
    gir1.2-gtk-3.0 polkitd dbus-user-session pulseaudio iptables dnsmasq-base \
    cage greetd socat curl ca-certificates apparmor apparmor-utils ffmpeg v4l-utils
# The emulated sound card and the loopback camera ship their drivers in the
# kernel packages. Best-effort on purpose: a guest whose cloud image carries a
# trimmed kernel keeps booting, it just comes up without sound or camera.
apt-get install -y "linux-modules-$(uname -r)" \
    "linux-modules-extra-$(uname -r)" v4l2loopback-dkms "linux-headers-$(uname -r)" \
    2>/dev/null || \
    echo "WARNING: kernel modules or v4l2loopback could not be installed" >&2

# Ubuntu noble has no gbinder packages, so build the binder stack from the
# vendored sources. Best-effort on purpose: if the build fails the guest still
# boots, but binder integration (clipboard, notifications, hardware, immersive
# mode) degrades and the androidbox CLI cannot import its bindings.
build_gbinder_stack() {
    apt-get install -y build-essential pkg-config libglib2.0-dev python3-dev cython3
    local multiarch py_version dist_packages
    multiarch=$(dpkg-architecture -qDEB_HOST_MULTIARCH)
    make -C "$source_dir/guest/vendor/libglibutil" release
    make -C "$source_dir/guest/vendor/libglibutil" pkgconfig
    make -C "$source_dir/guest/vendor/libglibutil" install-dev "LIBDIR=usr/lib/$multiarch"
    make -C "$source_dir/guest/vendor/libgbinder" release
    make -C "$source_dir/guest/vendor/libgbinder" pkgconfig
    make -C "$source_dir/guest/vendor/libgbinder" install-dev "LIBDIR=usr/lib/$multiarch"
    ldconfig
    (cd "$source_dir/guest/vendor/python-gbinder" && \
        python3 setup.py build_ext --inplace)
    py_version=$(python3 -c 'import sys; print("%d.%d" % sys.version_info[:2])')
    dist_packages=$(python3 -c 'import sysconfig; print(sysconfig.get_paths()["platlib"])')
    install -d "$dist_packages" "/usr/local/lib/python${py_version}/dist-packages"
    install -m 0644 "$source_dir"/guest/vendor/python-gbinder/gbinder*.so "$dist_packages"
    install -m 0644 "$source_dir"/guest/vendor/python-gbinder/gbinder*.so \
        "/usr/local/lib/python${py_version}/dist-packages"
    python3 -c 'import gbinder'
}
if ! build_gbinder_stack; then
    echo "WARNING: gbinder bindings unavailable; Android integration degraded." >&2
fi

if ! modprobe binder_linux devices=binder,hwbinder,vndbinder; then
    echo "Install a guest kernel with CONFIG_ANDROID_BINDER_IPC and CONFIG_ANDROID_BINDERFS, then reboot." >&2
    exit 1
fi
install -m 0644 "$source_dir/guest/binder.conf" /etc/modules-load.d/androidbox.conf
# The emulated HDA controller is normally autoloaded from PCI, but a trimmed
# cloud kernel can miss it, and without a driver PulseAudio has no sound card
# to play the Android audio the host forwards through QEMU.
echo "snd-hda-intel" >> /etc/modules-load.d/androidbox.conf
# binderfs only creates the node names handed to the module, and the Android
# container expects /dev/binder exactly. Without the persistent options every
# reboot reloads binder_linux with its default names (anbox-binder and friends),
# and the container starts against a /dev/binder that no longer exists.
cat > /etc/modprobe.d/androidbox.conf <<'EOF'
options binder_linux devices=binder,hwbinder,vndbinder
EOF

# Android needs a video capture device. A v4l2loopback node is preferred
# because the host webcam can be streamed into it by the desktop client; the
# vivid fallback only shows its own test pattern. In both cases the provider
# must receive a capture-capable node, not merely the first /dev/video* entry.
#
# exclusive_caps has to stay off. With it on, the node reports only Video
# Output until a writer opens it, so the camera provider's capability check
# fails and Android is left without a camera even though the bridge is running.
camera_device=""
camera_bridge=0
rm -f /etc/modprobe.d/androidbox-video.conf
rm -f /etc/modules-load.d/androidbox-video.conf
select_capture_node() {
    local label=$1 attempt node info
    for attempt in $(seq 1 20); do
        for node in /dev/video*; do
            [[ -c $node ]] || continue
            info=$(v4l2-ctl --device="$node" --all 2>/dev/null) || continue
            grep -q "Video Capture" <<<"$info" || continue
            grep -q "$label" <<<"$info" || continue
            printf '%s\n' "$node"
            return 0
        done
        sleep 0.5
    done
    return 1
}
# Module parameters apply only when v4l2loopback is loaded. A re-provision must
# unload a previous instance first; otherwise modprobe succeeds without applying
# exclusive_caps/card_label and the stale node can make us remove a working HAL.
systemctl stop androidbox-camera-bridge.service 2>/dev/null || true
systemctl stop androidbox-container.service 2>/dev/null || true
modprobe -r v4l2loopback 2>/dev/null || true
if modprobe v4l2loopback video_nr=0 card_label="AndroidBox Camera" exclusive_caps=0 max_buffers=2; then
    cat > /etc/modprobe.d/androidbox-video.conf <<'EOF'
options v4l2loopback video_nr=0 card_label="AndroidBox Camera" exclusive_caps=0 max_buffers=2
EOF
    printf 'v4l2loopback\n' > /etc/modules-load.d/androidbox-video.conf
    if camera_device=$(select_capture_node "AndroidBox Camera"); then
        camera_bridge=1
        # The bridge's ffmpeg process establishes YU12 when it writes the first
        # frame. Setting it here as well shortens the provider's startup window.
        v4l2-ctl --device="$camera_device" \
            --set-fmt-video=width=640,height=480,pixelformat=YU12 \
            >/dev/null 2>&1 || true
    else
        echo "WARNING: v4l2loopback created no AndroidBox capture node; camera disabled." >&2
    fi
elif modprobe vivid; then
    printf 'vivid\n' > /etc/modules-load.d/androidbox-video.conf
    echo "WARNING: v4l2loopback unavailable; the camera shows the vivid test pattern only." >&2
    if camera_device=$(select_capture_node "vivid"); then
        if v4l2-ctl --device="$camera_device" \
                --set-fmt-video=width=640,height=480,pixelformat=YU12 >/dev/null 2>&1 && \
                v4l2-ctl --device="$camera_device" --get-fmt-video 2>/dev/null | \
                grep -q "YU12"; then
            echo "Configured vivid capture node $camera_device as YU12."
        else
            echo "WARNING: could not configure $camera_device as YU12; camera disabled." >&2
            camera_device=""
        fi
    else
        echo "WARNING: vivid created no capture node; camera disabled." >&2
    fi
    # vivid generates the capture pattern itself. The webcam bridge must stay
    # disabled: its ffmpeg output cannot feed a vivid capture node.
else
    echo "WARNING: no video capture driver could be loaded." >&2
fi
if [[ $camera_bridge == 1 ]]; then
    camera_preview_note="The webcam still reaches the Ubuntu layer, where the client preview and http://192.168.240.1:7101/ show it."
else
    camera_preview_note="No host-webcam bridge is enabled; the guest camera path is unavailable or limited to the vivid test pattern."
fi

# Release builds carry the Android archives on a read-only block device, so a
# fresh install never depends on the guest network reaching the OTA channels.
# Anything that cannot be unpacked here falls back to the channel downloads
# performed by `androidbox init` below.
preinstalled_images=/usr/share/androidbox-extra/images
install_preinstalled_images() {
    local label="androidbox-img"
    local mount_point="/run/androidbox-images"
    local device attempt
    if [[ -f $preinstalled_images/system.img && -f $preinstalled_images/vendor.img ]]; then
        return 0
    fi
    apt-get install -y unzip
    mkdir -p "$mount_point"
    device=""
    for attempt in $(seq 1 30); do
        device=$(blkid -L "$label" 2>/dev/null || true)
        [[ -n $device ]] && break
        sleep 1
    done
    if [[ -z $device ]]; then
        echo "No bundled Android image disk found; the OTA channels will be used." >&2
        return 0
    fi
    if ! mount -o ro "$device" "$mount_point"; then
        echo "WARNING: could not mount the bundled Android image disk ${device}" >&2
        return 0
    fi
    if [[ -f $mount_point/system.zip && -f $mount_point/vendor.zip && -f $mount_point/SHA256SUMS ]] && \
        (cd "$mount_point" && sha256sum --status -c SHA256SUMS); then
        install -d "$preinstalled_images"
        unzip -o -q "$mount_point/system.zip" -d "$preinstalled_images"
        unzip -o -q "$mount_point/vendor.zip" -d "$preinstalled_images"
    else
        echo "WARNING: bundled Android archives failed verification; the OTA channels will be used." >&2
    fi
    umount "$mount_point"
    # Disks provisioned before the images were bundled kept them under the
    # default work path; move them beside the preinstalled images so a
    # version-triggered re-provision needs no channel access at all.
    if [[ ! -f $preinstalled_images/system.img ]] && \
        [[ -f /var/lib/androidbox/images/system.img && -f /var/lib/androidbox/images/vendor.img ]]; then
        install -d "$preinstalled_images"
        install -m 0644 /var/lib/androidbox/images/system.img "$preinstalled_images/system.img"
        install -m 0644 /var/lib/androidbox/images/vendor.img "$preinstalled_images/vendor.img"
        rm -f /var/lib/androidbox/images/system.img /var/lib/androidbox/images/vendor.img
    fi
    [[ -f $preinstalled_images/system.img && -f $preinstalled_images/vendor.img ]]
}
install_preinstalled_images || \
    echo "WARNING: no bundled Android image could be installed; falling back to the OTA channels." >&2

make -C "$source_dir" install install_apparmor
id androidbox >/dev/null 2>&1 || useradd --create-home --shell /bin/bash androidbox
usermod -a -G video,render,audio androidbox
install -m 0755 "$source_dir/guest/session.sh" /usr/local/bin/androidbox-guest-session
install -m 0755 "$source_dir/guest/adb-forward.sh" /usr/local/bin/androidbox-adb-forward
install -m 0644 "$source_dir/guest/adb-forward.service" /etc/systemd/system/androidbox-adb-forward.service
install -d /usr/local/lib/androidbox
install -m 0644 "$source_dir/guest/net-portal.py" /usr/local/lib/androidbox/net-portal.py
install -m 0644 "$source_dir/guest/net-portal.service" /etc/systemd/system/androidbox-net-portal.service
install -m 0644 "$source_dir/guest/camera-bridge.py" /usr/local/lib/androidbox/camera-bridge.py
install -m 0644 "$source_dir/guest/camera-bridge.service" /etc/systemd/system/androidbox-camera-bridge.service
install -m 0755 "$source_dir/guest/camera-vivid-format.sh" /usr/local/bin/androidbox-camera-vivid-format
install -m 0644 "$source_dir/guest/camera-vivid-format.service" /etc/systemd/system/androidbox-camera-vivid-format.service
if [[ $camera_bridge == 1 && $camera_device != /dev/video0 ]]; then
    sed -i "s#/dev/video0#$camera_device#" /etc/systemd/system/androidbox-camera-bridge.service
fi
install -m 0644 "$source_dir/guest/greetd.toml" /etc/greetd/config.toml

androidbox init

# The arm64_only Waydroid vendor image ships no camera provider binary at all:
# it carries external_camera_config.xml and the SELinux label for one, but the
# ABI the provider was built for (32-bit) cannot run here, because Apple
# Silicon cores have no AArch32. The provider built by guest/camera-hal is the
# 64-bit replacement, and it is installed through Waydroid's vendor overlay
# rather than by editing the read-only image, so a later image update cannot
# silently drop it.
#
# Three files have to land together or Android never starts the service:
#   * the binary in /vendor/bin/hw, under the name the image's own
#     vendor_file_contexts already labels hal_camera_default_exec;
#   * a VINTF manifest under /vendor/etc/vintf/manifest, because cameraservice
#     only starts a HAL it finds in the device manifest;
#   * an init .rc under /vendor/etc/init, because nothing else starts it.
camera_hal_source="$source_dir/guest/camera-hal/build/android.hardware.camera.provider@2.4-external-service"
camera_hal_overlay=/var/lib/androidbox/overlay/vendor
install_camera_hal() {
    # Test for the file, not for its executable bit: the binary travels inside
    # the seed payload and PyInstaller stores it without one, and `install -m
    # 0755` below is what makes it executable in the guest.
    if [[ ! -f $camera_hal_source ]]; then
        echo "NOTE: no camera provider binary was built for this guest; Android camera apps will enumerate no device. $camera_preview_note" >&2
        return 0
    fi
    local camera_hal_binary="$camera_hal_overlay/bin/hw/android.hardware.camera.provider@2.4-external-service"
    local camera_hal_manifest="$camera_hal_overlay/etc/vintf/manifest/android.hardware.camera.provider@2.4-external-service.xml"
    local camera_hal_rc="$camera_hal_overlay/etc/init/android.hardware.camera.provider@2.4-external-service.rc"
    # This function is invoked in a || list below, which disables bash's
    # errexit inside it. Every critical step must therefore fail explicitly;
    # otherwise a partial install can print the success line and let the
    # first-boot script commit its provisioned marker.
    install -d "$camera_hal_overlay/bin/hw" "$camera_hal_overlay/etc/vintf/manifest" \
        "$camera_hal_overlay/etc/init" || return 1
    install -m 0755 "$camera_hal_source" "$camera_hal_overlay/bin/hw/" || return 1
    install -m 0644 "$source_dir/guest/camera-hal/deploy/android.hardware.camera.provider@2.4-external-service.xml" \
        "$camera_hal_overlay/etc/vintf/manifest/" || return 1
    install -m 0644 "$source_dir/guest/camera-hal/deploy/android.hardware.camera.provider@2.4-external-service.rc" \
        "$camera_hal_overlay/etc/init/" || return 1
    if [[ -n $camera_device && $camera_device != /dev/video0 ]]; then
        sed -i "s#/dev/video0#$camera_device#" "$camera_hal_rc" || return 1
    fi
    if [[ ! -x $camera_hal_binary || ! -f $camera_hal_manifest || ! -f $camera_hal_rc ]]; then
        echo "ERROR: the external camera provider installation is incomplete." >&2
        return 1
    fi
    if ! grep -q -- "--device=$camera_device" "$camera_hal_rc"; then
        echo "ERROR: the external camera provider is not pointed at $camera_device." >&2
        return 1
    fi
    echo "Installed the external camera provider into the vendor overlay."
}
if [[ -n $camera_device ]]; then
    install_camera_hal || exit 1
else
    # Do not leave a provider from an earlier provision announcing a camera
    # whose node has disappeared or could not be configured.
    rm -f "$camera_hal_overlay/bin/hw/android.hardware.camera.provider@2.4-external-service" \
        "$camera_hal_overlay/etc/vintf/manifest/android.hardware.camera.provider@2.4-external-service.xml" \
        "$camera_hal_overlay/etc/init/android.hardware.camera.provider@2.4-external-service.rc"
fi

# The loopback node and the Android camera are two separate questions. The
# bridge writes the webcam into the selected capture node, while vivid keeps
# its own generator and leaves the bridge disabled. An Android camera app only
# sees a device when a camera provider the guest CPU can actually run is
# installed. Record what is in place here so the log and a bug report can tell
# a missing HAL from an unrunnable one.
camera_hal_report=/var/lib/androidbox/camera-hal.txt
audit_camera_hal() {
    local vendor="$preinstalled_images/vendor.img"
    local mount_point="/run/androidbox-hal-audit"
    local provider="" elf_class="" summary installed=""
    if [[ -x $camera_hal_overlay/bin/hw/android.hardware.camera.provider@2.4-external-service ]]; then
        installed="the AndroidBox external camera provider is installed in the vendor overlay"
    fi
    if [[ ! -f $vendor ]]; then
        summary="no vendor image installed"
    else
        mkdir -p "$mount_point"
        if mount -o ro "$vendor" "$mount_point" 2>/dev/null; then
            provider=$(ls "$mount_point/bin/hw" 2>/dev/null | grep 'camera\.provider' | head -1)
            if [[ -n $provider ]]; then
                # ELF byte 5 is EI_CLASS: 1 for 32-bit, 2 for 64-bit.
                elf_class=$(od -An -tu1 -j4 -N1 "$mount_point/bin/hw/$provider" 2>/dev/null |
                            tr -d '[:space:]')
                if [[ $elf_class == 1 ]]; then
                    summary="the image's own $provider is 32-bit"
                elif [[ $elf_class == 2 ]]; then
                    summary="the image's own $provider is 64-bit"
                else
                    summary="the image's own $provider has an unreadable ELF header"
                fi
            else
                summary="the image ships no camera provider"
            fi
            umount "$mount_point"
        else
            summary="the vendor image could not be mounted for the camera audit"
        fi
    fi
    if [[ -n $installed ]]; then
        printf 'camera HAL: %s; %s\n' "$installed" "$summary" > "$camera_hal_report"
        echo "NOTE: $installed." >&2
    else
        printf 'camera HAL: %s\n' "$summary" > "$camera_hal_report"
        if [[ $summary == *"no camera provider"* || $summary == "no vendor image installed" ]]; then
            echo "NOTE: $summary, so Android camera apps enumerate no device. $camera_preview_note" >&2
        elif [[ $summary == *"32-bit"* ]]; then
            echo "NOTE: $summary, which a 64-bit-only guest cannot run, so Android camera apps enumerate no device. $camera_preview_note" >&2
        fi
    fi
}
audit_camera_hal || echo "WARNING: the camera HAL audit could not run." >&2

python3 - <<'PY'
import configparser
from pathlib import Path

path = Path('/var/lib/androidbox/androidbox.cfg')
config = configparser.ConfigParser()
config.read(path)
if not config.has_section('properties'):
    config.add_section('properties')
# Software rendering is the portable baseline for the VNC guest display.
config['properties']['ro.hardware.gralloc'] = 'default'
config['properties']['ro.hardware.egl'] = 'swiftshader'
# Freeform windows are what lets the client start an app in a window of its
# own instead of taking over the whole desktop. Waydroid reads this property
# when it launches an app: "false" forces immersive full screen, which is the
# opposite of what a per-app window needs.
config['properties']['persist.waydroid.multi_windows'] = 'true'
config['properties']['ro.hardware.camera'] = 'v4l2'
with path.open('w') as stream:
    config.write(stream)
PY
androidbox upgrade -o
systemctl daemon-reload
systemctl enable androidbox-container.service androidbox-adb-forward.service androidbox-net-portal.service greetd.service
if [[ $camera_bridge == 1 ]]; then
    systemctl enable androidbox-camera-bridge.service
else
    systemctl disable androidbox-camera-bridge.service
fi
if [[ -n $camera_device && $camera_bridge == 0 ]]; then
    # vivid's S_FMT state is volatile. Reapply YU12 on every boot before the
    # Android container (and therefore the camera provider) starts.
    systemctl enable androidbox-camera-vivid-format.service
else
    systemctl disable androidbox-camera-vivid-format.service
fi
echo "Guest provisioned. Reboot this VM; first Android boot may take several minutes."
