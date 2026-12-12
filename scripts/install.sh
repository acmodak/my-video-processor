#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Kestrel installer for Debian / Ubuntu (x86-64 with an Nvidia GPU, or 64-bit
# ARM boards such as RK3588, see docs/build.md): builds from source.
# Most people should install the prebuilt packages instead (docs/install.md);
# this script is for development and for systems the packages don't cover.
#
#   sudo scripts/install.sh                      # build, test, install, start services
#   sudo scripts/install.sh --decklink ~/Blackmagic_DeckLink_SDK_12.x/Linux/include
#   sudo scripts/install.sh --tensorrt /opt/TensorRT-10.x
#   scripts/install.sh --build-only              # just build and test, no root needed
#   sudo scripts/install.sh --light              # small GPU: no motion estimation (default on ARM)
#   sudo scripts/install.sh --ncnn               # with RIFE on ncnn (any Vulkan GPU, e.g. GTX 10xx)
#   scripts/update.sh                            # git pull, then this script (keeps the options above)
#
# Options:
#   --decklink DIR   enable capture (DIR = the DeckLink SDK's Linux/include)
#   --tensorrt DIR   build the RIFE/TensorRT plugin (DIR = TensorRT prefix with include/ and lib/)
#   --ncnn           build the RIFE/ncnn plugin (ncnn is built once into deps/ncnn);
#                    kept on later runs once used
#   --prefix DIR     install prefix (default /usr/local)
#   --no-service     install files but do not create the user or start services
#   --keep-desktop   do not stop the display manager (direct output needs it stopped)
#   --build-only     build and test only
#   --light          small GPU (ARM boards): merge share/kestrel/light.json into the
#                    settings: no motion estimation, lighter scaling. Default on
#                    64-bit ARM for a new settings file; given explicitly, also
#                    applied to an existing one (backed up first)
#   --full           do not apply --light on ARM
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PREFIX=/usr/local
DECKLINK=""
TENSORRT=""
NCNN=0
SERVICE=1
KEEP_DESKTOP=0
BUILD_ONLY=0
LIGHT=auto

while [[ $# -gt 0 ]]; do
    case "$1" in
        --decklink) DECKLINK="$2"; shift 2 ;;
        --tensorrt) TENSORRT="$2"; shift 2 ;;
        --ncnn) NCNN=1; shift ;;
        --prefix) PREFIX="$2"; shift 2 ;;
        --no-service) SERVICE=0; shift ;;
        --keep-desktop) KEEP_DESKTOP=1; shift ;;
        --build-only) BUILD_ONLY=1; shift ;;
        --light) LIGHT=yes; shift ;;
        --full) LIGHT=no; shift ;;
        -h|--help) sed -n '3,31p' "$0"; exit 0 ;;
        *) echo "unknown option $1" >&2; exit 1 ;;
    esac
done

say() { printf '\n\033[1;36m==> %s\033[0m\n' "$*"; }
warn() { printf '\033[1;33m!! %s\033[0m\n' "$*"; }
SUDO=""
if [[ $EUID -ne 0 ]]; then
    if [[ $BUILD_ONLY -eq 0 ]]; then echo "run with sudo (or use --build-only)" >&2; exit 1; fi
    command -v sudo >/dev/null && SUDO=sudo
fi

say "Installing build dependencies"
PKGS=(build-essential cmake ninja-build pkg-config libplacebo-dev libvulkan-dev vulkan-tools
      libavformat-dev libavcodec-dev libavutil-dev libswresample-dev libasound2-dev
      nlohmann-json3-dev libx11-dev libxrandr-dev libwayland-dev libxkbcommon-dev wayland-protocols python3 ffmpeg libass-dev fonts-dejavu-core)
if command -v apt-get >/dev/null; then
    $SUDO apt-get update -qq
    $SUDO apt-get install -y -qq "${PKGS[@]}"
else
    warn "not a Debian/Ubuntu system: install these yourself: ${PKGS[*]}"
fi
PLV=$(pkg-config --modversion libplacebo 2>/dev/null || echo 0)
if [[ "$(printf '%s\n6.338\n' "$PLV" | sort -V | head -1)" != "6.338" ]]; then
    echo "libplacebo $PLV is too old (need 6.338 or newer: Ubuntu 24.04 / Debian 13)" >&2
    exit 1
fi

say "Checking the GPU"
ARM=0
[[ "$(uname -m)" == aarch64 ]] && ARM=1
if [[ $ARM -eq 1 ]]; then
    echo "64-bit ARM: using the board's own Vulkan driver (docs/install.md, ARM boards)"
    if command -v vulkaninfo >/dev/null && ! vulkaninfo --summary 2>/dev/null | grep -E "deviceName" | grep -qvi llvmpipe; then
        warn "Vulkan only offers llvmpipe (the software driver, far too slow): the board's GPU driver"
        warn "is missing. Needs Linux 6.10+ (panthor) and Mesa 25.1+ (PanVK); see docs/install.md, ARM boards."
    fi
elif command -v nvidia-smi >/dev/null && nvidia-smi -L >/dev/null 2>&1; then
    nvidia-smi -L
else
    warn "no Nvidia driver found. Install it (e.g. 'sudo ubuntu-drivers install') and reboot."
fi
if command -v vulkaninfo >/dev/null; then
    vulkaninfo --summary 2>/dev/null | grep -E "deviceName" || warn "Vulkan has no devices"
fi

# Build and test as the user who ran sudo, so build/ and deps/ stay theirs
# (a root-owned build/ breaks later builds without sudo); install as root.
AS_USER=()
if [[ $EUID -eq 0 && -n "${SUDO_USER:-}" && "$SUDO_USER" != root ]]; then
    AS_USER=(sudo -u "$SUDO_USER" -H)
    for d in "$ROOT/build" "$ROOT/deps"; do
        if [[ -d "$d" && -n "$(find "$d" -user root -print -quit)" ]]; then
            echo "giving $d back to $SUDO_USER (an earlier run built it as root)"
            chown -R "$SUDO_USER": "$d"
        fi
    done
fi
run() { "${AS_USER[@]}" "$@"; }

say "Building"
CMAKE_ARGS=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX")
# RIFE on ncnn: asked for, or already in this build (so an update keeps it).
if [[ $NCNN -eq 0 ]] && grep -q '^KESTREL_WITH_NCNN:BOOL=ON' "$ROOT/build/CMakeCache.txt" 2>/dev/null; then
    NCNN=1
    echo "keeping RIFE on ncnn (this build had it)"
fi
if [[ $NCNN -eq 1 ]]; then
    NCNN_DIR=$(sed -n 's/^NCNN_DIR:[A-Z]*=//p' "$ROOT/build/CMakeCache.txt" 2>/dev/null)
    NCNN_DIR=${NCNN_DIR:-$ROOT/deps/ncnn}
    if [[ ! -d "$NCNN_DIR/lib" && ! -d "$NCNN_DIR/lib64" ]]; then
        say "Building ncnn into $NCNN_DIR (once; a few minutes)"
        run "$ROOT/scripts/build-ncnn.sh" "$NCNN_DIR"
    fi
    CMAKE_ARGS+=(-DKESTREL_WITH_NCNN=ON -DNCNN_DIR="$NCNN_DIR")
fi
if [[ -n "$DECKLINK" ]]; then
    [[ -f "$DECKLINK/DeckLinkAPI.h" ]] || { echo "no DeckLinkAPI.h in $DECKLINK" >&2; exit 1; }
    CMAKE_ARGS+=(-DKESTREL_WITH_DECKLINK=ON -DDECKLINK_SDK_DIR="$DECKLINK")
fi
if [[ -n "$TENSORRT" ]]; then
    CMAKE_ARGS+=(-DKESTREL_WITH_TENSORRT=ON -DTENSORRT_DIR="$TENSORRT")
fi
run cmake -S "$ROOT" -B "$ROOT/build" "${CMAKE_ARGS[@]}"
run ninja -C "$ROOT/build"

say "Testing"
run "$ROOT/build/kestrel_tests"
(cd "$ROOT/ui" && run python3 -m unittest discover -q tests)
run "$ROOT/build/kestreld" -c '' --socket '' -i testpattern -o null -n 3 \
    -s '{"display":{"width":640,"height":360}}' >/dev/null 2>&1 \
    && echo "pipeline smoke test: ok" || warn "pipeline smoke test failed (is a Vulkan GPU available?)"

if [[ $BUILD_ONLY -eq 1 ]]; then
    say "Built: $ROOT/build/kestreld"
    exit 0
fi

say "Installing to $PREFIX"
cmake --install "$ROOT/build"
# Earlier versions of this script put the UI in /opt/kestrel and the units in
# /etc/systemd/system (which would hide the installed ones): clear them.
rm -rf /opt/kestrel
rm -f /etc/systemd/system/kestreld.service /etc/systemd/system/kestrel-ui.service
install -d /etc/kestrel /var/lib/kestrel/profiles /var/lib/kestrel/luts /var/lib/kestrel/backups
# merge_light FILE: merge share/kestrel/light.json into a settings file.
merge_light() {
    python3 - "$PREFIX/share/kestrel/light.json" "$1" <<'PY'
import json, sys
light, path = (json.load(open(sys.argv[1])), sys.argv[2])
s = json.load(open(path))
def merge(a, b):
    for k, v in b.items():
        if isinstance(v, dict) and isinstance(a.get(k), dict):
            merge(a[k], v)
        else:
            a[k] = v
merge(s, light)
with open(path, "w") as f:
    json.dump(s, f, indent=2)
    f.write("\n")
PY
}
if [[ -f /etc/kestrel/kestrel.json ]]; then
    if [[ $LIGHT == yes ]]; then
        cp -p /etc/kestrel/kestrel.json /etc/kestrel/kestrel.json.before-light
        merge_light /etc/kestrel/kestrel.json
        echo "light settings merged into /etc/kestrel/kestrel.json (was saved as kestrel.json.before-light)"
    else
        echo "keeping existing /etc/kestrel/kestrel.json"
    fi
else
    install -m644 "$PREFIX/share/kestrel/kestrel.json" /etc/kestrel/kestrel.json
    if [[ $LIGHT == yes || ( $LIGHT == auto && $ARM -eq 1 ) ]]; then
        merge_light /etc/kestrel/kestrel.json
        echo "light settings (no motion estimation, lighter scaling): /etc/kestrel/kestrel.json"
    fi
fi

if [[ $SERVICE -eq 1 ]]; then
    say "Creating the service user and starting Kestrel"
    id kestrel >/dev/null 2>&1 || useradd -r -s /usr/sbin/nologin -G video,render,audio,input kestrel
    usermod -a -G input kestrel # the remote control (/dev/input), also on existing installs
    chown -R kestrel:kestrel /var/lib/kestrel /etc/kestrel
    # CPU latency limit (needs the kestrel group). udev reads only /usr/lib and
    # /etc, not /usr/local.
    if [[ "$PREFIX" != /usr ]]; then
        install -m644 "$ROOT/packaging/udev/60-kestrel.rules" /etc/udev/rules.d/60-kestrel.rules
    fi
    udevadm control --reload 2>/dev/null || true
    udevadm trigger --action=change --sysname-match=cpu_dma_latency 2>/dev/null || true
    if [[ $KEEP_DESKTOP -eq 0 ]] && systemctl is-active --quiet display-manager 2>/dev/null; then
        warn "stopping the desktop so Kestrel can drive the display directly (undo: systemctl enable --now display-manager)"
        systemctl disable --now display-manager || true
    fi
    systemctl daemon-reload
    systemctl enable kestreld kestrel-ui
    # Restart, not just start: a running engine and web UI keep the old code.
    systemctl restart kestreld kestrel-ui
    sleep 2
    systemctl --no-pager --lines=5 status kestreld || true
    IP=$(hostname -I 2>/dev/null | awk '{print $1}')
    say "Done. Open http://${IP:-<this-box>}:8080/"
    echo "Kodi: copy $PREFIX/share/kestrel/kodi/playercorefactory.xml to ~/.kodi/userdata/ (see docs/kodi.md)"
else
    systemctl daemon-reload 2>/dev/null || true
    say "Installed. Start with: systemctl enable --now kestreld kestrel-ui"
fi

# What is installed now: the box must serve what was just built.
say "Installed"
WEB_BUILT=$(grep -o 'assets/index-[A-Za-z0-9_-]*\.js' "$ROOT/ui/kestrel_ui/web/index.html" || true)
WEB_INST=$(grep -o 'assets/index-[A-Za-z0-9_-]*\.js' "$PREFIX/share/kestrel/ui/kestrel_ui/web/index.html" 2>/dev/null || true)
COMMIT=$(git -C "$ROOT" log -1 --format='%h %s' 2>/dev/null || echo "?")
echo "source:  $COMMIT"
echo "engine:  $("$PREFIX/bin/kestreld" -V 2>/dev/null || echo 'not found')"
echo "web UI:  ${WEB_INST:-not found}"
[[ $NCNN -eq 1 ]] && echo "RIFE:    ncnn plugin $(ls "$PREFIX"/lib/kestrel/libkestrel-rife-ncnn.so 2>/dev/null || echo 'MISSING')"
if [[ -z "$WEB_INST" || "$WEB_INST" != "$WEB_BUILT" ]]; then
    warn "the installed web UI ($WEB_INST) is not the one in the source ($WEB_BUILT)"
    exit 1
fi
if [[ $SERVICE -eq 1 ]]; then
    for u in kestreld kestrel-ui; do
        systemctl is-active --quiet "$u" || { warn "$u is not running: journalctl -u $u -n 30"; exit 1; }
    done
    echo "services: kestreld and kestrel-ui restarted and running"
fi
