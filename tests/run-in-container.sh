#!/usr/bin/env bash
# Run tests/run-isolated.sh inside a throwaway podman container, nested under a headless labwc.
#
#   tests/run-in-container.sh [log-dir]
#
# Uses the hypxrland-ctr session image (it ships labwc, kitty, jq and grim) but NOT its Hyprland: a
# compositor from the host is bind-mounted read-only and tested instead. By default that is the
# installed /usr/lib/hypxrland package, together with the host's exact libhyprutils. No systemd, no
# host sockets, no host runtime dir: the container sees only the GPU render node and read-only mounts.
#
# Environment:
#   HYPRSHARE_TEST_IMAGE     image (default localhost/hypxrland-ctr:session-0572, the 0.57.2 image:
#                            HYPXR_CTR_SUFFIX=-0572 scripts/xr-container.sh build in HypXRland)
#   HYPRSHARE_HYPRLAND_BIN   compositor to test (default /usr/lib/hypxrland/Hyprland)
#   HYPRSHARE_HYPRCTL_BIN    its hyprctl (default /usr/lib/hypxrland/hyprctl)
#   HYPRSHARE_HYPRLAND_LIBS  a directory of libraries the compositor needs ahead of the image's (its
#                            aquamarine/hyprutils/... build); default: a copy of the host's libhyprutils.
#                            Any library the compositor links that the image lacks is copied from the
#                            host as well.
#   HYPRSHARE_PLUGIN_DIR     the compositor's HYPXR_PLUGIN_DIR as configured at build time; when set,
#                            the plugin is also staged as <dir>/hyprshare/hyprshare.so inside the
#                            container (a private copy, nothing on the host is written) and the share
#                            suite loads it as /usr/lib/hypxrland/plugins/hyprshare/hyprshare.so, the
#                            packaged path hyprland-xr.lua uses, through the compositor's redirect
#   HYPRSHARE_SUITES         suites to run (default "share glyph bar")
#
# A local 0.57.2 build (Debug, against the Omarchy 4.6 stack) for example:
#   B=~/code/hypxrland-0.57.0/build-omarchy46
#   HYPRSHARE_HYPRLAND_BIN=$B/Hyprland HYPRSHARE_HYPRCTL_BIN=$B/hyprctl/hyprctl \
#   HYPRSHARE_HYPRLAND_LIBS=~/.cache/hypxrland-deps/prefix-omarchy46/lib \
#   HYPRSHARE_PLUGIN_DIR=$(sed -n 's/^HYPXR_PLUGIN_DIR:STRING=//p' $B/CMakeCache.txt) tests/run-in-container.sh

set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$HERE")"
IMAGE="${HYPRSHARE_TEST_IMAGE:-localhost/hypxrland-ctr:session-0572}"
LOGS="$(realpath -m "${1:-$ROOT/tests/build/container-logs}")"
HYPRLAND_BIN_HOST="$(realpath "${HYPRSHARE_HYPRLAND_BIN:-/usr/lib/hypxrland/Hyprland}")"
HYPRCTL_BIN_HOST="$(realpath "${HYPRSHARE_HYPRCTL_BIN:-/usr/lib/hypxrland/hyprctl}")"
PLUGIN_DIR="${HYPRSHARE_PLUGIN_DIR:-}"

# Pick the AMD render node (the reliable test GPU on this box), else the first one.
GPU=""
for r in /sys/class/drm/renderD*; do
    [[ "$(cat "$r/device/vendor" 2>/dev/null)" == 0x1002 ]] && GPU="/dev/dri/$(basename "$r")" && break
done
[[ -n "$GPU" ]] || GPU="$(ls /dev/dri/renderD* | head -1)"

SCRATCH="$(mktemp -d)"
trap 'rm -rf "$SCRATCH"' EXIT
HOSTLIBS="$SCRATCH/libs"
mkdir -p "$HOSTLIBS"
if [[ -n "${HYPRSHARE_HYPRLAND_LIBS:-}" ]]; then
    cp -L "$HYPRSHARE_HYPRLAND_LIBS"/*.so* "$HOSTLIBS/"
else
    cp -L /usr/lib/libhyprutils.so.* "$HOSTLIBS/" 2>/dev/null || true
fi

# Libraries the compositor links that the image does not have (a host build against a distro library
# of another soname, e.g. libjxl): add the host's copies, and theirs, until nothing is missing.
for _ in 1 2 3 4; do
    MISSING="$(podman run --rm --entrypoint /bin/bash -v "$HYPRLAND_BIN_HOST":/opt/probe/Hyprland:ro -v "$HOSTLIBS":/opt/hostlibs:ro \
        "$IMAGE" -c 'LD_LIBRARY_PATH=/opt/hostlibs ldd /opt/probe/Hyprland | awk "/not found/ { print \$1 }"')"
    [[ -z "$MISSING" ]] && break
    for lib in $MISSING; do
        HOSTLIB="$(LD_LIBRARY_PATH="$HOSTLIBS" ldd "$HYPRLAND_BIN_HOST" | awk -v l="$lib" '$1 == l { print $3 }')"
        [[ -f "$HOSTLIB" ]] || { echo "the image lacks $lib and the host has none to lend"; exit 2; }
        echo "image lacks $lib: using the host's $HOSTLIB"
        cp -L "$HOSTLIB" "$HOSTLIBS/"
    done
done

PLUGIN_MOUNT=()
if [[ -n "$PLUGIN_DIR" ]]; then
    [[ "$PLUGIN_DIR" == /* ]] || { echo "HYPRSHARE_PLUGIN_DIR must be absolute"; exit 2; }
    mkdir -p "$SCRATCH/plugins/hyprshare"
    cp "$ROOT/build/hyprshare-v5.so" "$SCRATCH/plugins/hyprshare/hyprshare.so"
    PLUGIN_MOUNT=(-v "$SCRATCH/plugins:$PLUGIN_DIR:ro" -e HYPRSHARE_PACKAGED_PATH=/usr/lib/hypxrland/plugins/hyprshare/hyprshare.so)
fi

mkdir -p "$LOGS"
NAME="hyprshare-test-$$"
echo "container $NAME, image $IMAGE, GPU $GPU, compositor $HYPRLAND_BIN_HOST, logs -> $LOGS"

podman run --rm --name "$NAME" \
    --entrypoint /bin/bash \
    --userns=keep-id --user "$(id -u):$(id -g)" --group-add keep-groups \
    --security-opt label=disable \
    --device "$GPU" \
    -v "$HYPRLAND_BIN_HOST":/opt/hypxrland/Hyprland:ro \
    -v "$HYPRCTL_BIN_HOST":/opt/hypxrland/hyprctl:ro \
    -v "$HOSTLIBS":/opt/hostlibs:ro \
    "${PLUGIN_MOUNT[@]}" \
    -v "$ROOT":/hyprshare:ro \
    -v "$LOGS":/logs \
    -e GPU="$GPU" -e HYPRSHARE_SUITES="${HYPRSHARE_SUITES:-share glyph bar}" \
    "$IMAGE" -c '
        set -u
        NEST=$(mktemp -d /tmp/nest.XXXXXX); chmod 0700 "$NEST"
        env -i PATH=/usr/bin HOME=/tmp XDG_RUNTIME_DIR="$NEST" WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 \
            WLR_RENDERER_ALLOW_SOFTWARE=1 WLR_RENDER_DRM_DEVICE="$GPU" labwc >/logs/labwc.out 2>&1 &
        LABWC=$!
        for _ in $(seq 100); do [[ -S "$NEST/wayland-0" ]] && break; sleep 0.1; done
        [[ -S "$NEST/wayland-0" ]] || { echo "labwc did not come up"; cat /logs/labwc.out; exit 1; }
        RC=0
        for SUITE in ${HYPRSHARE_SUITES:-share glyph bar}; do
            mkdir -p "/logs/$SUITE"
            echo "=== suite: $SUITE"
            SUITE="$SUITE" NEST_WAYLAND="$NEST/wayland-0" HYPRLAND_BIN=/opt/hypxrland/Hyprland HYPRCTL_BIN=/opt/hypxrland/hyprctl \
                HYPRLAND_LIBRARY_PATH=/opt/hostlibs TERM_BIN=/usr/bin/kitty LOG_EXPORT_DIR="/logs/$SUITE" DRM_NODE="$GPU" \
                /hyprshare/tests/run-isolated.sh /hyprshare/build/hyprshare-v5.so || RC=1
        done
        kill "$LABWC" 2>/dev/null
        exit $RC
    '
