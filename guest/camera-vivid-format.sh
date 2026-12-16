#!/bin/bash
# vivid resets to YUYV on every boot. The camera HAL accepts only YU12, so the
# fallback's provisioning-time S_FMT must be reapplied before Android starts.
set -euo pipefail

camera_hal_rc=/var/lib/androidbox/overlay/vendor/etc/init/android.hardware.camera.provider@2.4-external-service.rc

for _ in $(seq 1 20); do
    for node in /dev/video*; do
        [[ -c $node ]] || continue
        info=$(v4l2-ctl --device="$node" --all 2>/dev/null) || continue
        grep -q "Video Capture" <<<"$info" || continue
        grep -q "vivid" <<<"$info" || continue
        if v4l2-ctl --device="$node" \
                --set-fmt-video=width=640,height=480,pixelformat=YU12 >/dev/null 2>&1 && \
                v4l2-ctl --device="$node" --get-fmt-video 2>/dev/null | grep -q "YU12"; then
            # Vivid node numbers are not stable across boots. Keep the
            # provider on the same capture node whose format was just set,
            # rather than leaving it on the node selected during provision.
            if [[ -f $camera_hal_rc ]]; then
                if ! sed -i "s#--device=[^[:space:]]*#--device=$node#" "$camera_hal_rc"; then
                    echo "Could not point the camera provider at $node." >&2
                    exit 1
                fi
                if ! grep -q -- "--device=$node" "$camera_hal_rc"; then
                    echo "The camera provider was not pointed at $node." >&2
                    exit 1
                fi
                echo "Pinned the external camera provider to $node."
            fi
            echo "Configured vivid capture node $node as YU12."
            exit 0
        fi
    done
    sleep 0.5
done

echo "No vivid capture node could be configured as YU12." >&2
exit 1
