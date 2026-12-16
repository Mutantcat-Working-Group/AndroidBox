#!/bin/bash
# vivid resets to YUYV on every boot. The camera HAL accepts only YU12, so the
# fallback's provisioning-time S_FMT must be reapplied before Android starts.
set -euo pipefail

for _ in $(seq 1 20); do
    for node in /dev/video*; do
        [[ -c $node ]] || continue
        info=$(v4l2-ctl --device="$node" --all 2>/dev/null) || continue
        grep -q "Video Capture" <<<"$info" || continue
        grep -q "vivid" <<<"$info" || continue
        if v4l2-ctl --device="$node" \
                --set-fmt-video=width=640,height=480,pixelformat=YU12 >/dev/null 2>&1 && \
                v4l2-ctl --device="$node" --get-fmt-video 2>/dev/null | grep -q "YU12"; then
            echo "Configured vivid capture node $node as YU12."
            exit 0
        fi
    done
    sleep 0.5
done

echo "No vivid capture node could be configured as YU12." >&2
exit 1
