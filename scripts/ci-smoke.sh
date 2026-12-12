#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# End-to-end smoke tests for kestreld. Runs headless on any Vulkan driver,
# including Mesa's software one (lavapipe), so it works on CI runners with no GPU.
#
#   scripts/ci-smoke.sh [BUILD_DIR]          # default: build
#   scripts/ci-smoke.sh build --update-refs  # rewrite tests/data/ref_*.png after an intended change
#
# Needs: ffmpeg (with libx265 not required: the clip is in tests/data), python3.
# Optional: xvfb-run for the window test, sway + swaybg (+ foot) for the Kodi
# input and key tests (each skipped if missing).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${1:-build}"
[[ "$BUILD" = /* ]] || BUILD="$ROOT/$BUILD"
UPDATE=0
[[ "${2:-}" == "--update-refs" ]] && UPDATE=1

K="$BUILD/kestreld"
DATA="$ROOT/tests/data"
CLIP="$DATA/hdr10_cut.mkv"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
FAILS=0

say()  { printf '\n\033[1;36m== %s\033[0m\n' "$*"; }
pass() { printf '\033[1;32mPASS\033[0m %s\n' "$*"; }
fail() { printf '\033[1;31mFAIL\033[0m %s\n' "$*"; FAILS=$((FAILS + 1)); }

# Small, fast, reproducible output. Contrast recovery is off: on lavapipe,
# libplacebo's contrast recovery is not deterministic (docs/debugging.md).
BASE='"display":{"width":640,"height":360,"output":"sdr_bt709","refresh_hz":119.88},"tonemap":{"contrast_recovery":0},"input":{"loop":false}'

# run NAME ARGS... : runs kestreld, keeps its log, prints the "done:" counters.
run() {
    local name="$1"; shift
    if ! "$K" -c /dev/null --socket '' "$@" >"$WORK/$name.log" 2>&1; then
        fail "$name: kestreld exited with an error"; tail -20 "$WORK/$name.log"; return 1
    fi
    grep -o 'done: .*' "$WORK/$name.log" || { fail "$name: no summary line"; tail -20 "$WORK/$name.log"; return 1; }
}
# counter NAME FIELD : a number from the summary line, e.g. counter interp dropped
counter() { grep -o 'done: .*' "$WORK/$1.log" | grep -o "[0-9]* $2" | grep -o '^[0-9]*'; }

[[ -x "$K" ]] || { echo "no kestreld in $BUILD (build first)" >&2; exit 1; }
"$K" -c /dev/null --print-settings >/dev/null 2>&1 || { echo "kestreld --print-settings failed" >&2; exit 1; }

say "Vulkan device"
command -v vulkaninfo >/dev/null && vulkaninfo --summary 2>/dev/null | grep -E 'deviceName|driverName' | head -4 || true

# ---------------------------------------------------------------------------
say "Test pattern (1080p HDR10, built in), 48 frames"
if run pattern -i testpattern -o null -n 48 -s "{$BASE}"; then
    [[ "$(counter pattern presented)" == 48 && "$(counter pattern dropped)" == 0 ]] \
        && pass "48 presented, none dropped" || fail "pattern counters wrong"
fi

# ---------------------------------------------------------------------------
say "HDR10 file, 23.976 -> 119.88 Hz with motion interpolation"
if run interp -i "file:$CLIP" -o null -s "{$BASE,\"interp\":{\"enabled\":true}}"; then
    pres=$(counter interp presented); syn=$(counter interp synthesised)
    drop=$(counter interp dropped); late=$(counter interp "flow late")
    # 60 source frames -> about 300 output frames, 4 of every 5 made by interpolation,
    # less a few around the scene cut and the last frame.
    if (( pres >= 290 && syn * 100 >= pres * 75 && drop == 0 && late == 0 )); then
        pass "$pres presented, $syn synthesised, none dropped or late"
    else
        fail "interp counters: presented=$pres synthesised=$syn dropped=$drop late=$late"
    fi
    # Motion goes to the GPU ahead of time, a texture per refresh: only the
    # first pair (nothing to be ahead of yet) is uploaded on the spot.
    ul=$(counter interp "uploads late")
    (( ul <= 2 )) && pass "motion uploaded ahead ($ul late)" || fail "motion uploaded late $ul times"
    # The clip's cut (colour bars to a fractal) is a real one: never ignored.
    ign=$(counter interp "cuts ignored")
    [[ "$ign" == 0 ]] && pass "the real cut is kept" || fail "real cut ignored ($ign refreshes)"
fi

# ---------------------------------------------------------------------------
say "Motion safeguards: adaptive smoothness and flow failure"
# The clip's motion is about a third of the picture width per second.
# Adaptive, full smoothness only for a screen crossed in 0.5 s: almost nothing made.
if run adapt_fast -i "file:$CLIP" -o null -s "{$BASE,\"interp\":{\"enabled\":true,\"adapt_seconds\":0.5}}"; then
    syn=$(counter adapt_fast synthesised)
    (( syn <= 10 )) && pass "slow motion for this setting: $syn synthesised" || fail "adapt 0.5 s: $syn synthesised"
fi
# ...and for a screen crossed in 20 s: the same as without it.
if run adapt_slow -i "file:$CLIP" -o null -s "{$BASE,\"interp\":{\"enabled\":true,\"adapt_seconds\":20}}"; then
    syn=$(counter adapt_slow synthesised); full=$(counter interp synthesised)
    (( syn == full )) && pass "fast motion for this setting: $syn synthesised, as without it" \
        || fail "adapt 20 s: $syn synthesised, $full without"
fi
# Flow failure at 5 % (a strict threshold): the CPU estimate of this clip fails
# it. Since the fade (#63) such pairs are pulled to the real frame before
# synthesis, so they show up as few frames made rather than as "flow failed".
if run flowfail -i "file:$CLIP" -o null -s "{$BASE,\"interp\":{\"enabled\":true,\"flow_fail\":5}}"; then
    ff=$(counter flowfail "flow failed"); syn=$(counter flowfail synthesised); full=$(counter interp synthesised)
    (( syn < 150 && syn < full )) && pass "failed motion shown as real frames: $syn synthesised ($full without), $ff flow failed" \
        || fail "flow_fail 5: $syn synthesised ($full without), $ff flow failed"
fi

# ---------------------------------------------------------------------------
say "Flashes are not cuts (interp.cut_match)"
# The clip's first 30 frames with every third frame much brighter: each flash
# is a brightness cut to the tone tracker, but the picture is the same. Flow
# failure is off so only the cut decision differs (the CPU estimator itself
# fails on such a jump in light; RIFE does not).
ffmpeg -loglevel error -y -i "$CLIP" -frames:v 30 \
    -vf "eq=eval=frame:brightness='if(eq(mod(n\\,3)\\,1)\\,0.25\\,0)'" \
    -c:v ffv1 -pix_fmt yuv420p10le -color_primaries bt2020 -color_trc smpte2084 -colorspace bt2020nc \
    "$WORK/flash.mkv"
if run flash_cut -i "file:$WORK/flash.mkv" -o null -s "{$BASE,\"interp\":{\"enabled\":true,\"flow_fail\":100,\"cut_match\":1}}" &&
   run flash -i "file:$WORK/flash.mkv" -o null -s "{$BASE,\"interp\":{\"enabled\":true,\"flow_fail\":100}}"; then
    before=$(counter flash_cut synthesised); after=$(counter flash synthesised); ign=$(counter flash "cuts ignored")
    (( ign >= 40 && after >= before + 40 )) \
        && pass "flashes interpolated: $before -> $after synthesised, $ign refreshes past a light-only cut" \
        || fail "flashes: $before -> $after synthesised, $ign cuts ignored"
fi

# ---------------------------------------------------------------------------
say "Light settings (ARM boards): no motion estimation even with interpolation switched on"
LIGHT=$(python3 -c 'import json,sys; l=json.load(open(sys.argv[1])); l["interp"]["enabled"]=True; print(json.dumps(l)[1:-1])' "$ROOT/config/light.json")
if run light -i "file:$CLIP" -o null -n 120 -s "{$BASE,$LIGHT}"; then
    syn=$(counter light synthesised)
    if [[ "$syn" == 0 ]] && ! grep -q "estimator" "$WORK/light.log"; then
        pass "120 frames, none synthesised, no motion estimator started"
    else
        fail "light settings: $syn synthesised"; grep -i "estimator" "$WORK/light.log" | head -3
    fi
fi

# ---------------------------------------------------------------------------
say "Picture matches the reference frames"
# Output frames: two real, two made by interpolation, two either side of the scene cut.
REF_FRAMES=(0 2 101 179 181 280)
if run refs -i "file:$CLIP" -o "y4m:$WORK/out.y4m" -s "{$BASE,\"interp\":{\"enabled\":true}}"; then
    for n in "${REF_FRAMES[@]}"; do
        ref="$DATA/ref_$n.png"
        if [[ $UPDATE -eq 1 ]]; then
            ffmpeg -loglevel error -y -i "$WORK/out.y4m" -vf "select=eq(n\\,$n)" -frames:v 1 -pix_fmt rgb48be "$ref"
            echo "wrote $ref"; continue
        fi
        [[ -f "$ref" ]] || { fail "missing $ref (run with --update-refs)"; continue; }
        psnr=$(ffmpeg -hide_banner -i "$WORK/out.y4m" -i "$ref" -filter_complex \
            "[0:v]select=eq(n\\,$n),setpts=0,format=rgb48le[a];[1:v]setpts=0,format=rgb48le[b];[a][b]psnr" \
            -f null - 2>&1 | grep -o 'average:[0-9.inf]*' | cut -d: -f2)
        # Bit-identical on the same driver; allow for rounding on other drivers and versions.
        if [[ "$psnr" == inf ]] || python3 -c "import sys; sys.exit(0 if float('$psnr') >= 45 else 1)" 2>/dev/null; then
            pass "frame $n: PSNR $psnr dB"
        else
            fail "frame $n: PSNR ${psnr:-?} dB (want >= 45)"
            mkdir -p "$ROOT/out" && ffmpeg -loglevel error -y -i "$WORK/out.y4m" -vf "select=eq(n\\,$n)" \
                -frames:v 1 -pix_fmt rgb48be "$ROOT/out/got_$n.png" && echo "  saved out/got_$n.png"
        fi
    done
fi

# ---------------------------------------------------------------------------
say "Geometry: keystone, fine grid, curved screen, lens, convergence, pattern"
# The alignment pattern is procedural, so this frame checks the whole warp path
# (map, inverse, edge anti-aliasing, per-channel convergence) bit for bit.
G5='[[[0,0],[0,0],[0,0],[0,0],[0,0]],[[0,0],[0,0],[0,0],[0,0],[0,0]],[[0,0],[0,0],[0.03,0.02],[0,0],[0,0]],[[0,0],[0,0],[0,0],[0,0],[0,0]],[[0,0],[0,0],[0,0],[0,0],[0,0]]]'
GEO="\"geometry\":{\"enabled\":true,\"pattern\":\"points\",\"pattern_focus\":112,\"points\":[[0.04,0.03],[0,0],[-0.04,0.03],[0,0],[0,0],[0,0],[0,0],[0,0]],\"grid_cols\":5,\"grid_rows\":5,\"grid\":$G5,\"curve_smile\":0.01,\"barrel\":0.03,\"lens_center_y\":0.1,\"red_x\":1.5,\"blue_y\":-1}"
for kind in pattern picture; do
    patch="{$BASE,$GEO}"
    [[ $kind == picture ]] && patch="${patch/\"points\",\"pattern_focus\"/\"off\",\"pattern_focus\"}"
    ref="$DATA/ref_geometry_$kind.png"
    if run "geo_$kind" -i "file:$CLIP" -o "y4m:$WORK/geo_$kind.y4m" -n 3 -s "$patch"; then
        if [[ $UPDATE -eq 1 ]]; then
            ffmpeg -loglevel error -y -i "$WORK/geo_$kind.y4m" -vf "select=eq(n\\,2)" -frames:v 1 -pix_fmt rgb48be "$ref"
            echo "wrote $ref"; continue
        fi
        [[ -f "$ref" ]] || { fail "missing $ref (run with --update-refs)"; continue; }
        psnr=$(ffmpeg -hide_banner -i "$WORK/geo_$kind.y4m" -i "$ref" -filter_complex \
            "[0:v]select=eq(n\\,2),setpts=0,format=rgb48le[a];[1:v]setpts=0,format=rgb48le[b];[a][b]psnr" \
            -f null - 2>&1 | grep -o 'average:[0-9.inf]*' | cut -d: -f2)
        if [[ "$psnr" == inf ]] || python3 -c "import sys; sys.exit(0 if float('$psnr') >= 45 else 1)" 2>/dev/null; then
            pass "geometry $kind: PSNR $psnr dB"
        else
            fail "geometry $kind: PSNR ${psnr:-?} dB (want >= 45)"
            mkdir -p "$ROOT/out" && ffmpeg -loglevel error -y -i "$WORK/geo_$kind.y4m" -vf "select=eq(n\\,2)" \
                -frames:v 1 -pix_fmt rgb48be "$ROOT/out/got_geometry_$kind.png" && echo "  saved out/got_geometry_$kind.png"
        fi
    fi
done

# ---------------------------------------------------------------------------
say "Set-up patterns and zone convergence"
# y4m_rgb FILE : the last frame as an RGB array (BT.709 limited range), for the checks below.
cat >"$WORK/y4m.py" <<'PYEOF'
# Plain Python (no numpy on the CI runner): reads one pixel of the last
# frame of a 4:4:4 10-bit y4m as RGB (BT.709, limited range, 0..1).
import struct
class Frame:
    def __init__(self, path):
        d = open(path, "rb").read()
        head = d[:d.index(b"\n")].split()
        self.w = int([h for h in head if h[:1] == b"W"][0][1:]); self.h = int([h for h in head if h[:1] == b"H"][0][1:])
        self.d, self.s = d, d.rindex(b"FRAME\n") + 6
    def code(self, plane, x, y):
        o = self.s + 2 * (plane * self.w * self.h + y * self.w + x)
        return struct.unpack_from("<H", self.d, o)[0]
    def rgb(self, x, y):
        Y, u, v = (self.code(0, x, y) - 64) / 876, (self.code(1, x, y) - 512) / 896, (self.code(2, x, y) - 512) / 896
        return (Y + 1.5748 * v, Y - 0.1873 * u - 0.4681 * v, Y + 1.8556 * u)
PYEOF
PB='"display":{"width":640,"height":360,"output":"sdr_bt709"}'
if run pat_steps -i patterns:grey_steps -o "y4m:$WORK/steps.y4m" -n 2 -s "{$PB}" &&
   run pat_black -i patterns:black_clipping -o "y4m:$WORK/black.y4m" -n 2 -s "{$PB}"; then
    if python3 - "$WORK" <<'PYEOF'
import sys; sys.path.insert(0, sys.argv[1])
from y4m import Frame
g = Frame(sys.argv[1] + "/steps.y4m")
cols = [g.rgb(int(640 * (i + 0.5) / 21), 100)[1] for i in range(21)]
assert all(b > a for a, b in zip(cols, cols[1:])), ("grey steps not rising", cols)
assert cols[0] < 0.01 and cols[-1] > 0.98, cols
b = Frame(sys.argv[1] + "/black.y4m")
bw = 640 / 15.5
bar = lambda i: b.rgb(int(bw * (1 + 1.5 * i)), 180)[1]
bg = b.rgb(3, 180)[1]
assert abs(bar(0) - bg) < 0.002 and abs(bar(2) - bg) < 0.002, ("below-black bars must vanish", bar(0), bar(2), bg)
assert bar(4) > bg + 0.005, ("bar 72 must show", bar(4), bg)
print("grey steps rise 0..100 %; black clipping bars <= 64 vanish, 72 shows")
PYEOF
    then pass "set-up patterns"; else fail "set-up patterns"; fi
fi

say "Look controls"
# All at zero must be bit-identical to not setting them; contrast and shadow
# detail keep black and white; saturation scales colour around grey.
ZERO='"look":{"shadows":0,"contrast":0,"saturation":0,"highlight_desat":0,"gamut_compress":0.8}'
if run look_zero -i patterns:grey_steps -o "y4m:$WORK/look_zero.y4m" -n 2 -s "{$PB,$ZERO}" >/dev/null &&
   run look_con -i patterns:grey_steps -o "y4m:$WORK/look_con.y4m" -n 2 -s "{$PB,\"look\":{\"contrast\":0.5}}" >/dev/null &&
   run look_sh -i patterns:grey_steps -o "y4m:$WORK/look_sh.y4m" -n 2 -s "{$PB,\"look\":{\"shadows\":0.5}}" >/dev/null &&
   run look_bars -i patterns:colour_bars -o "y4m:$WORK/look_bars.y4m" -n 2 -s "{$PB}" >/dev/null &&
   run look_sat -i patterns:colour_bars -o "y4m:$WORK/look_sat.y4m" -n 2 -s "{$PB,\"look\":{\"saturation\":-1}}" >/dev/null; then
    if cmp -s "$WORK/steps.y4m" "$WORK/look_zero.y4m" && python3 - "$WORK" <<'PYEOF'
import sys; sys.path.insert(0, sys.argv[1])
from y4m import Frame
col = lambda f, i: f.rgb(int(640 * (i + 0.5) / 21), 100)[1]
d, c, s = (Frame(sys.argv[1] + n) for n in ("/steps.y4m", "/look_con.y4m", "/look_sh.y4m"))
for f in (c, s):
    v = [col(f, i) for i in range(21)]
    assert all(b > a for a, b in zip(v, v[1:])), ("steps must keep rising", v)
    assert abs(v[0] - col(d, 0)) < 0.003 and abs(v[-1] - col(d, 20)) < 0.003, ("black/white moved", v)
assert col(c, 2) < col(d, 2) - 0.02 and col(c, 18) > col(d, 18) + 0.02, "contrast: darks down, brights up"
assert col(s, 2) > col(d, 2) + 0.02 and abs(col(s, 18) - col(d, 18)) < 0.003, "shadow detail lifts darks only"
b, g = Frame(sys.argv[1] + "/look_bars.y4m"), Frame(sys.argv[1] + "/look_sat.y4m")
spread = lambda p: max(p) - min(p)
x = int(640 * 6.5 / 8)  # red bar
assert spread(g.rgb(x, 100)) < 0.7 * spread(b.rgb(x, 100)), ("saturation -1 must reduce colour", b.rgb(x, 100), g.rgb(x, 100))
print("zero = bit-identical; contrast / shadow detail keep black and white; saturation reduces colour")
PYEOF
    then pass "look controls"; else fail "look controls"; fi
fi

# Red moved 2 px right at the centre zone point only: the centre line splits
# there, and the edge of the screen (another zone point) stays converged.
CONV='"geometry":{"enabled":true,"conv_cols":3,"conv_rows":3,"conv":[[[0,0,0,0],[0,0,0,0],[0,0,0,0]],[[0,0,0,0],[2,0,0,0],[0,0,0,0]],[[0,0,0,0],[0,0,0,0],[0,0,0,0]]]}'
if run conv -i patterns:framing -o "y4m:$WORK/conv.y4m" -n 2 -s "{$PB,$CONV}"; then
    if python3 - "$WORK" <<'PYEOF'
import sys; sys.path.insert(0, sys.argv[1])
from y4m import Frame
f = Frame(sys.argv[1] + "/conv.y4m")
def centroid(row, ch, x0, x1):
    v = [max(f.rgb(x, row)[ch], 0.0) for x in range(x0, x1)]
    return sum(a * x for a, x in zip(v, range(x0, x1))) / sum(v)
d_mid = centroid(170, 0, 300, 340) - centroid(170, 1, 300, 340)   # centre line near the centre point
d_edge = centroid(5, 0, 300, 340) - centroid(5, 1, 300, 340)      # centre line at the top edge
assert 1.4 < d_mid < 2.4, ("red not shifted at the centre", d_mid)
assert abs(d_edge) < 0.3, ("red shifted at the top edge", d_edge)
print(f"red shift: {d_mid:.2f} px at the centre zone, {d_edge:.2f} px at the top edge")
PYEOF
    then pass "zone convergence"; else fail "zone convergence"; fi
fi

# ---------------------------------------------------------------------------
say "Subtitles: embedded text track, sidecar file, language choice"
# Fonts differ between machines, so this compares a frame with and without
# subtitles instead of against a stored picture: the top half must be the
# same (bar rounding: subtitles route the frame through the compositing pass),
# the bottom must change.
printf '1\n00:00:00,000 --> 00:00:09,000\nKestrel subtitle check\n\n' > "$WORK/en.srt"
if ffmpeg -loglevel error -y -i "$CLIP" -i "$WORK/en.srt" -map 0:v -map 1 -c:v copy -c:s srt \
        -metadata:s:s:0 language=eng "$WORK/subs.mkv"; then
    cp "$WORK/en.srt" "$WORK/subs.de.srt"
    for kind in off on side; do
        case $kind in
            off)  S='"subtitles":{"mode":"off"}' ;;
            on)   S='"subtitles":{"mode":"on","languages":"en"}' ;;
            side) S='"subtitles":{"mode":"on","languages":"de"}' ;;
        esac
        run "subs_$kind" -i "file:$WORK/subs.mkv" -o "y4m:$WORK/subs_$kind.y4m" -n 3 -s "{$BASE,$S}" >/dev/null
    done
    grep -q "subtitles: eng (subrip)" "$WORK/subs_on.log" && pass "English track chosen" || fail "English track not chosen"
    grep -q "subtitles: deu (srt, file)" "$WORK/subs_side.log" && pass "sidecar file Film.de.srt chosen" || fail "sidecar not chosen"
    region_psnr() { # file-a file-b crop
        ffmpeg -hide_banner -i "$1" -i "$2" -filter_complex \
            "[0:v]select=eq(n\\,2),setpts=0,crop=$3[a];[1:v]select=eq(n\\,2),setpts=0,crop=$3[b];[a][b]psnr" \
            -f null - 2>&1 | grep -o 'average:[0-9.inf]*' | cut -d: -f2
    }
    top=$(region_psnr "$WORK/subs_off.y4m" "$WORK/subs_on.y4m" "iw:ih/2:0:0")
    bottom=$(region_psnr "$WORK/subs_off.y4m" "$WORK/subs_on.y4m" "iw:ih/4:0:ih*3/4")
    if python3 -c "import sys; t='$top'; sys.exit(0 if (t == 'inf' or float(t) >= 50) and float('$bottom') < 35 else 1)" 2>/dev/null; then
        pass "subtitles drawn at the bottom only (top $top dB, bottom $bottom dB vs no subtitles)"
    else
        fail "subtitle region check: top ${top:-?} dB (want >= 50), bottom ${bottom:-?} dB (want < 35)"
    fi
else
    fail "could not build the subtitle test file"
fi

# ---------------------------------------------------------------------------
say "Calibration: network pattern generator (Resolve protocol), LUT on patches"
# A fake calibration program sends a full-red 10-bit patch in a centred window.
# The 10-bit Y'CbCr written must be exactly BT.709 red (Y 250, Cb 409, Cr 960)
# inside and black outside; through a LUT that halves everything, half red.
yuv_at() { # file x y -> "Y Cb Cr" of the last frame
    python3 - "$1" "$2" "$3" <<'PY'
import struct, sys
d = open(sys.argv[1], "rb").read(); hdr = d[:d.index(b"\n")].split()
w, h = int(hdr[1][1:]), int(hdr[2][1:]); fsz = 6 + w * h * 6
p = len(d) - fsz + 6; x, y = int(sys.argv[2]), int(sys.argv[3])
print(*[struct.unpack("<H", d[p + pl * w * h * 2 + (y * w + x) * 2:][:2])[0] for pl in range(3)])
PY
}
python3 - "$WORK/half.cube" <<'PY'
import sys
n = 5; L = [f"LUT_3D_SIZE {n}"]
for b in range(n):
    for g in range(n):
        for r in range(n):
            L.append(f"{0.5*r/(n-1):.6f} {0.5*g/(n-1):.6f} {0.5*b/(n-1):.6f}")
open(sys.argv[1], "w").write("\n".join(L) + "\n")
PY
GPORT=20871
for lut in false true; do
    python3 "$ROOT/tests/tools/fake_resolve_server.py" $GPORT 1023 0 0 10 0.25 0.25 0.5 0.5 --hold 20 &
    FAKE=$!
    sleep 0.5
    run "gen_$lut" -i testpattern -o "y4m:$WORK/gen_$lut.y4m" -n 2 -s "{$BASE,\"calibration\":{\"enabled\":true,\"lut3d_path\":\"$WORK/half.cube\",\"lut_on_patterns\":$lut,\"generator\":\"resolve\",\"generator_host\":\"127.0.0.1\",\"generator_port\":$GPORT}}" >/dev/null
    kill "$FAKE" 2>/dev/null || true
    wait "$FAKE" 2>/dev/null || true
    GPORT=$((GPORT + 1))
    inside=$(yuv_at "$WORK/gen_$lut.y4m" 320 180)
    outside=$(yuv_at "$WORK/gen_$lut.y4m" 10 10)
    want=$([[ $lut == false ]] && echo "250 409 960" || echo "157 461 736")
    if [[ "$inside" == "$want" && "$outside" == "64 512 512" ]]; then
        pass "patch exact (LUT on patches: $lut): $inside, background $outside"
    else
        fail "patch (LUT on patches: $lut): got $inside / $outside, want $want / 64 512 512"
    fi
done

# ---------------------------------------------------------------------------
say "Training tools: PyTorch copy of the frame synthesis matches the engine"
# Training scores models through tools/train/kestrel_synth.py, so it must stay
# in step with src/gpu/synth.cpp. Needs PyTorch; skipped where it is missing.
if python3 -c "import torch" 2>/dev/null; then
    ffmpeg -loglevel error -y -f lavfi -i "testsrc2=s=640x360:r=24000/1001:d=4,scroll=h=0.02" \
        -c:v libx264 -crf 12 -pix_fmt yuv420p "$WORK/scroll.mkv"
    run synthset -i "file:$WORK/scroll.mkv" -o null -n 70 --tap "synthset:$WORK/ss@62" \
        -s "{$BASE,\"interp\":{\"enabled\":true,\"flow_width\":640}}" >/dev/null
    if out=$(python3 "$ROOT/tools/train/check_synth.py" "$WORK/ss" 2>&1); then
        pass "synthesis copy matches the engine: ${out%%$'\n'*}"
    else
        fail "synthesis copy differs from the engine: $out"
    fi
else
    echo "skipped (no PyTorch)"
fi

# ---------------------------------------------------------------------------
say "Motion plugin: kestreld loads a RIFE-style plugin and uses its motion"
# The RIFE/TensorRT plugin needs NVIDIA's libraries, so a stand-in with the same
# entry points (tests/fake_flow_plugin.cpp) is installed under the real name.
if [[ -f "$BUILD/libkestrel-fake-flow.so" ]]; then
    mkdir -p "$WORK/plugins"
    cp "$BUILD/libkestrel-fake-flow.so" "$WORK/plugins/libkestrel-rife-trt.so"
    if KESTREL_PLUGIN_DIR="$WORK/plugins" run plugin -i "file:$CLIP" -o null -n 40 \
            -s "{$BASE,\"interp\":{\"enabled\":true,\"flow_backend\":\"tensorrt\",\"model_path\":\"good.model\"}}" >/dev/null; then
        if grep -q "motion estimator: fake-plugin" "$WORK/plugin.log" && grep -q "loaded model good.model" "$WORK/plugin.log" \
                && (( $(counter plugin synthesised) > 0 )); then
            pass "plugin loaded, logged through kestreld, $(counter plugin synthesised) frames synthesised from its motion"
        else
            fail "plugin not used"; grep -i "flow\|plugin" "$WORK/plugin.log" | head -5
        fi
    fi
    # With RIFE-style midpoint motion and an occlusion mask (mask.model): the
    # engine's masked synthesis must match a NumPy copy of the same maths.
    if ! python3 -c "import numpy" 2>/dev/null; then
        echo "occlusion mask check skipped (no NumPy: apt install python3-numpy)"
    elif KESTREL_PLUGIN_DIR="$WORK/plugins" run plugin_mask -i "file:$CLIP" -o null -n 40 \
            --tap "synthset:$WORK/mask_ss@21" \
            -s "{$BASE,\"interp\":{\"enabled\":true,\"target_hz\":120,\"flow_backend\":\"tensorrt\",\"model_path\":\"mask.model\"}}" >/dev/null; then
        # The fake motion's bottom quarter flips direction every few columns:
        # the per-pixel fallback must act there, and match NumPy too.
        if python3 "$ROOT/tests/tools/check_mask_synth.py" --expect-fallback "$WORK/mask_ss" > "$WORK/mask_ss.txt" 2>&1; then
            pass "occlusion mask: $(head -1 "$WORK/mask_ss.txt")"
        else
            fail "occlusion mask synthesis"; cat "$WORK/mask_ss.txt"
        fi
        # Midpoint motion and mask (3 textures, fwd/bwd not sent) also go ahead.
        ul=$(counter plugin_mask "uploads late")
        (( ul <= 2 )) && pass "midpoint motion uploaded ahead ($ul late)" || fail "midpoint motion uploaded late $ul times"
    fi
else
    echo "skipped (built without tests)"
fi

# ---------------------------------------------------------------------------
say "RIFE on ncnn (Vulkan): plugin, model loading, motion, auto choice"
# The plugin for GPUs TensorRT does not support (GTX 10xx). A tiny model with
# the same inputs and outputs as a RIFE export reports a constant motion of
# (+2, -1) px (tests/tools/make_ncnn_flow_model.py); it runs on lavapipe here.
if [[ -f "$BUILD/libkestrel-rife-ncnn.so" ]]; then
    python3 "$ROOT/tests/tools/make_ncnn_flow_model.py" "$WORK/const" >/dev/null
    if run ncnn -i "file:$CLIP" -o null -n 40 --tap "flow:$WORK/ncnn_flow.pfm@20" \
            -s "{$BASE,\"interp\":{\"enabled\":true,\"flow_backend\":\"auto\",\"ncnn_model_path\":\"$WORK/const.ncnn.param\"}}" >/dev/null; then
        motion=$(python3 - "$WORK/ncnn_flow.pfm" <<'PY'
import struct, sys
f = open(sys.argv[1], "rb"); f.readline(); w, h = map(int, f.readline().split()); s = float(f.readline())
v = struct.unpack(("<" if s < 0 else ">") + "%df" % (w * h * 3), f.read())
print("%.3f %.3f" % (sum(v[0::3]) / (w * h), sum(v[1::3]) / (w * h)))
PY
)
        grep -q "motion estimator: rife-ncnn" "$WORK/ncnn.log" && [[ "$motion" == "2.000 -1.000" ]] \
            && (( $(counter ncnn synthesised) >= 30 )) \
            && pass "auto chose ncnn, motion $motion px, $(counter ncnn synthesised) synthesised" \
            || { fail "ncnn plugin: motion '$motion'"; grep -E "ncnn|flow" "$WORK/ncnn.log" | head -5; }
    fi
    # RIFE's occlusion mask (out1) comes through: logged, and the engine's
    # masked synthesis matches the NumPy copy. An old export without it is explained.
    if ! python3 -c "import numpy" 2>/dev/null; then
        echo "ncnn occlusion mask check skipped (no NumPy: apt install python3-numpy)"
    elif run ncnn_mask -i "file:$CLIP" -o null -n 40 --tap "synthset:$WORK/ncnn_ss@21" \
            -s "{$BASE,\"interp\":{\"enabled\":true,\"target_hz\":120,\"flow_backend\":\"ncnn\",\"ncnn_model_path\":\"$WORK/const.ncnn.param\"}}" >/dev/null; then
        if grep -q "with its occlusion mask" "$WORK/ncnn_mask.log" \
                && python3 "$ROOT/tests/tools/check_mask_synth.py" "$WORK/ncnn_ss" > "$WORK/ncnn_ss.txt" 2>&1; then
            pass "ncnn occlusion mask: $(head -1 "$WORK/ncnn_ss.txt")"
        else
            fail "ncnn occlusion mask"; grep -E "ncnn|flow" "$WORK/ncnn_mask.log" | head -5; cat "$WORK/ncnn_ss.txt" 2>/dev/null
        fi
    fi
    python3 "$ROOT/tests/tools/make_ncnn_flow_model.py" "$WORK/nomask" --no-mask >/dev/null
    if run ncnn_nomask -i "file:$CLIP" -o null -n 12 \
            -s "{$BASE,\"interp\":{\"enabled\":true,\"flow_backend\":\"ncnn\",\"ncnn_model_path\":\"$WORK/nomask.ncnn.param\"}}" >/dev/null; then
        grep -q "no mask output" "$WORK/ncnn_nomask.log" && grep -q "motion estimator: rife-ncnn" "$WORK/ncnn_nomask.log" \
            && pass "old export without a mask: still used, explained" || fail "ncnn old export"
    fi
    # A missing model is explained, and motion falls back to the CPU estimator.
    if run ncnn_size -i "file:$CLIP" -o null -n 8 \
            -s "{$BASE,\"interp\":{\"enabled\":true,\"flow_backend\":\"ncnn\",\"ncnn_model_path\":\"$WORK/none.ncnn.param\"}}" >/dev/null; then
        grep -q "cannot read model" "$WORK/ncnn_size.log" && grep -q "motion estimator: cpu-lk" "$WORK/ncnn_size.log" \
            && pass "missing model explained, CPU estimator used" || fail "ncnn missing-model message"
    fi
else
    echo "skipped (built without -DKESTREL_WITH_NCNN=ON)"
fi

# ---------------------------------------------------------------------------
say "Real-time pacing (null-paced, wall clock) - report only"
# A software GPU cannot keep up in real time, so this only shows the counters;
# judge pacing on real hardware (docs/debugging.md). It must not hang or crash.
LOOP="${BASE/\"loop\":false/\"loop\":true}"
if timeout 60 "$K" -c /dev/null --socket '' -i "file:$CLIP" -o null-paced -n 120 \
        -s "{$LOOP,\"interp\":{\"enabled\":true}}" >"$WORK/paced.log" 2>&1; then
    echo "$(grep -o 'done: .*' "$WORK/paced.log")"
    pass "paced run finished"
else
    fail "paced run hung or crashed"; tail -10 "$WORK/paced.log"
fi

# ---------------------------------------------------------------------------
say "Capture signal loss (simulated live input)"
# A live input with no frames from 1.5 to 4.5 s: black and "no signal" after
# the grace time, then the picture again. And an input with no signal at all
# must not block the engine: another input can be chosen while it waits.
SMALL='"display":{"width":320,"height":180},"input":{"signal_grace_s":1}'
if timeout 60 "$K" -c /dev/null --socket '' -i testcapture:1.5-4.5 -o null-paced -n 150 -s "{$SMALL}" \
        >"$WORK/gap.log" 2>&1 &&
   grep -q "no signal for" "$WORK/gap.log" && grep -q "signal back" "$WORK/gap.log"; then
    pass "signal lost, black screen, signal back"
else
    fail "capture gap"; grep -v "parse error" "$WORK/gap.log" | tail -8
fi
GSOCK="$WORK/g.sock"
"$K" -c /dev/null --socket "$GSOCK" -i testcapture:0-1000 -o null-paced -s "{$SMALL}" >"$WORK/nosig.log" 2>&1 &
GPID=$!
for _ in $(seq 50); do [[ -S "$GSOCK" ]] && break; sleep 0.1; done
if timeout 30 python3 - "$GSOCK" <<'PYEOF'
import json, socket, sys, time
def ask(req):
    s = socket.socket(socket.AF_UNIX); s.settimeout(5); s.connect(sys.argv[1])
    f = s.makefile("rw"); f.write(json.dumps(req) + "\n"); f.flush()
    return json.loads(f.readline())
for _ in range(60):
    st = ask({"cmd": "status"})["status"]
    if st["source"]["signal"] == "none":
        break
    time.sleep(0.1)
else:
    raise AssertionError(("no-signal not reported", st["source"]))
assert ask({"cmd": "inputs"})["ok"]
ask({"cmd": "set_settings", "patch": {"input": {"source": "testpattern"}}})
for _ in range(100):
    st = ask({"cmd": "status"})["status"]
    if st["source"]["description"] == "test pattern" and st["counters"]["presented"] > 0:
        break
    time.sleep(0.1)
else:
    raise AssertionError(("engine stuck on the input without signal", st["source"], st["counters"]))
print("no signal reported; switched to another input while waiting")
PYEOF
then pass "no-signal input does not block the engine"; else fail "no-signal input"; grep -v "parse error" "$WORK/nosig.log" | tail -5; fi
kill "$GPID" 2>/dev/null; wait "$GPID" 2>/dev/null || true

# ---------------------------------------------------------------------------
say "Control socket"
SOCK="$WORK/k.sock"
"$K" -c /dev/null --socket "$SOCK" -i "file:$CLIP" -o null-paced -s "{$LOOP}" >"$WORK/sock.log" 2>&1 &
KPID=$!
for _ in $(seq 50); do [[ -S "$SOCK" ]] && break; sleep 0.1; done
if python3 - "$SOCK" <<'EOF'
import json, socket, sys
s = socket.socket(socket.AF_UNIX); s.settimeout(5); s.connect(sys.argv[1])
f = s.makefile("rw")
def ask(req):
    f.write(json.dumps(req) + "\n"); f.flush()
    return json.loads(f.readline())
st = ask({"cmd": "status"})
assert st.get("ok") and "counters" in st["status"], st
s = ask({"cmd": "get_settings"})
assert s.get("ok") and "tonemap" in s["settings"], s
r = ask({"cmd": "set_settings", "patch": {"tonemap": {"brightness": 0.5}}})
s = ask({"cmd": "get_settings"})
assert r.get("ok") and s["settings"]["tonemap"]["brightness"] == 0.5, ("set_settings did not apply", r, s)
assert s["unsaved"] and ask({"cmd": "status"})["status"]["unsaved"], "change not reported as unsaved"
ask({"cmd": "set_settings", "patch": {"geometry": {"pattern": "grid"}}})
r = ask({"cmd": "revert"})
assert r["settings"]["tonemap"]["brightness"] != 0.5 and not r["unsaved"], ("revert", r)
assert r["settings"]["geometry"]["pattern"] == "grid", "revert must leave a live pattern alone"
assert ask({"cmd": "get_saved"})["settings"]["geometry"]["pattern"] == "off"
# Logging: recent lines over the socket, and the level changes live.
lg = ask({"cmd": "log"})
assert lg.get("ok") and lg["level"] == "info" and lg["last"] > 0, lg
assert any(l["module"] == "gpu" and "Vulkan device" in l["message"] for l in lg["lines"]), lg["lines"][:5]
# FFmpeg's own messages come through the logger, never as warnings for routine probing.
assert not any(l["module"] == "libav" and l["level"] == "warn" for l in lg["lines"]), lg["lines"]
assert all({"seq", "time", "level", "module", "message"} <= set(l) for l in lg["lines"])
ask({"cmd": "set_settings", "patch": {"log_level": "debug"}})
import time as _t
for _ in range(50):
    lg2 = ask({"cmd": "log", "after": lg["last"]})
    if lg2["level"] == "debug" and any(l["message"] == "log level: debug" for l in lg2["lines"]):
        break
    _t.sleep(0.1)
else:
    raise AssertionError(("log level did not change live", lg2))
assert all(l["seq"] > lg["last"] for l in lg2["lines"])
# Debug logging turns itself off after log_debug_hours (here ~2 s).
ask({"cmd": "set_settings", "patch": {"log_debug_hours": 0.0005}})
for _ in range(80):
    if ask({"cmd": "log", "after": lg2["last"]})["level"] == "info":
        break
    _t.sleep(0.1)
else:
    raise AssertionError("debug logging did not turn itself off")
assert ask({"cmd": "get_settings"})["settings"]["log_level"] == "info"
ask({"cmd": "set_settings", "patch": {"log_debug_hours": 24}})
# A trace stops by itself at its size limit.
import os as _os, tempfile as _tf
tp = _os.path.join(_tf.mkdtemp(), "t.jsonl")
assert ask({"cmd": "trace", "path": tp, "max_mb": 0.01})["tracing"]
for _ in range(100):
    if any("stopped at its size limit" in l["message"] for l in ask({"cmd": "log", "after": lg["last"]})["lines"]):
        break
    _t.sleep(0.1)
else:
    raise AssertionError("trace did not stop at its limit")
assert 10000 <= _os.path.getsize(tp) < 12000, _os.path.getsize(tp)
# The web UI's picture: its own copy at the asked width once frames come in.
import base64, time
for _ in range(50):
    sc = ask({"cmd": "scopes", "preview_width": 640, "preview_every_ms": 0})
    if sc.get("preview", {}).get("source_width") == 640:
        break
    time.sleep(0.1)
pv = sc["preview"]
assert pv["source_width"] == 640 and pv["width"] == 640, ("no sharp preview", {k: pv[k] for k in pv if k != "rgb_b64"})
rgb = base64.b64decode(pv["rgb_b64"])
assert len(rgb) == pv["width"] * pv["height"] * 3 and max(rgb) > 0, "empty preview"
print("status, get_settings, set_settings, unsaved, revert and preview ok")
EOF
then pass "status over the socket"; else fail "control socket"; tail -5 "$WORK/sock.log"; fi
kill "$KPID" 2>/dev/null; wait "$KPID" 2>/dev/null || true

# ---------------------------------------------------------------------------
say "Logging into the journal: priorities marked, no own timestamps"
# systemd sets JOURNAL_STREAM to the device:inode of the stream it connected;
# here a file stands in for the journal stream.
JLOG="$WORK/journal.log"
: >"$JLOG"
if JOURNAL_STREAM="$(stat -c '%d:%i' "$JLOG")" "$K" -c /dev/null --socket '' -i testpattern -o null -n 4 \
        -s '{"display":{"width":640,"height":360},"interp":{"enabled":true,"flow_backend":"nvof"}}' 2>>"$JLOG" >/dev/null; then
    if grep -q '^<6>info  engine' "$JLOG" && grep -q '^<4>warn  flow' "$JLOG" && ! grep -qE '^[0-9]{2}:[0-9]{2}' "$JLOG"; then
        pass "journal lines carry priorities (<6> info, <4> warn)"
    else
        fail "journal format"; head -5 "$JLOG"
    fi
else
    fail "engine failed (journal run)"; tail -5 "$JLOG"
fi

# ---------------------------------------------------------------------------
say "Window output (X11)"
if command -v xvfb-run >/dev/null; then
    if xvfb-run -a -s "-screen 0 1280x720x24" timeout 60 "$K" -c /dev/null --socket '' -i "file:$CLIP" -o window -n 30 \
            -s "{$LOOP}" >"$WORK/window.log" 2>&1 && grep -q 'done: 30 presented' "$WORK/window.log"; then
        pass "30 frames to an X11 window"
    else
        fail "window output"; tail -10 "$WORK/window.log"
    fi
else
    echo "skipped (no xvfb-run)"
fi

# ---------------------------------------------------------------------------
say "Kodi input: a headless sway's output through the chain"
# Kodi itself is not needed: sway paints a solid colour, which must come out of
# Kestrel as the same colour as a BT.709 video of that colour (Kodi's menus are
# treated as video), and the run must not drop frames.
if command -v sway >/dev/null && command -v swaybg >/dev/null && grep -q 'kodi' <("$K" --help 2>&1); then
    SWAY_RT="$WORK/sway-run"; install -d -m 700 "$SWAY_RT"
    printf 'output HEADLESS-1 mode 640x360@60Hz\noutput * bg #203050 solid_color\nxwayland disable\n' >"$WORK/sway.conf"
    XDG_RUNTIME_DIR="$SWAY_RT" WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_LIBINPUT_NO_DEVICES=1 \
        sway --unsupported-gpu -c "$WORK/sway.conf" >"$WORK/sway.log" 2>&1 &
    SWAY_PID=$!
    for _ in $(seq 50); do ls "$SWAY_RT"/wayland-* >/dev/null 2>&1 && break; sleep 0.1; done
    sleep 1 # swaybg draws the colour
    ffmpeg -loglevel error -y -f lavfi -i color=c=0x203050:s=640x360:r=60 -t 0.1 -c:v ffv1 -pix_fmt bgr0 \
        -color_primaries bt709 -color_trc bt709 -colorspace rgb "$WORK/kodi_ref.mkv"
    KBASE='"display":{"width":640,"height":360,"output":"sdr_bt709","gamma":"bt1886"},"calibration":{"enabled":false}'
    if run kodi -i "kodi:$SWAY_RT" -o "y4m:$WORK/kodi.y4m" -n 6 -s "{$KBASE}" &&
       run kodi_ref -i "file:$WORK/kodi_ref.mkv" -o "y4m:$WORK/kodi_ref.y4m" -n 3 -s "{$KBASE}"; then
        grep -q 'connected to' "$WORK/kodi.log" || fail "kodi: never connected to sway"
        if python3 - "$WORK/kodi.y4m" "$WORK/kodi_ref.y4m" <<'PY'
import sys
def centre_rgb(path):
    with open(path, "rb") as f:
        hdr = f.readline().split()
        w, h = int(hdr[1][1:]), int(hdr[2][1:])
        n, last = w * h * 2, None
        while f.readline():
            last = f.read(n * 3)
    i = (h // 2 * w + w // 2) * 2
    y, cb, cr = ((int.from_bytes(last[p * n + i:p * n + i + 2], "little") - o) / s
                 for p, o, s in ((0, 64, 876), (1, 512, 896), (2, 512, 896)))
    kr, kb = 0.2126, 0.0722
    r, b = y + 2 * (1 - kr) * cr, y + 2 * (1 - kb) * cb
    g = (y - kr * r - kb * b) / (1 - kr - kb)
    return [round(v * 255, 1) for v in (r, g, b)]
k, ref = centre_rgb(sys.argv[1]), centre_rgb(sys.argv[2])
print("kodi", k, "reference", ref)
sys.exit(0 if all(abs(a - b) <= 4 for a, b in zip(k, ref)) else 1)
PY
        then pass "Kodi input matches the same colour played as video"; else fail "kodi: colour differs from the video reference"; fi
        [[ "$(counter kodi presented)" == 6 ]] && pass "kodi: 6 presented" || fail "kodi: counters wrong"
    fi
    kill "$SWAY_PID" 2>/dev/null; wait "$SWAY_PID" 2>/dev/null || true

    # Remote keys reach the app: a terminal in place of Kodi records the first
    # two characters it is typed; Kestrel's "menu" and "info" keys must arrive
    # as C and I (Kodi's context-menu and info keys).
    if command -v foot >/dev/null; then
        KEYS_RT="$WORK/keys-run"; install -d -m 700 "$KEYS_RT"
        printf 'output HEADLESS-1 mode 320x180@60Hz\nxwayland disable\nexec foot bash -c "IFS= read -rn2 k; printf %%s \\"\\$k\\" > %s/keys.txt; sleep 60"\n' \
            "$WORK" >"$WORK/sway-keys.conf"
        XDG_RUNTIME_DIR="$KEYS_RT" WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_LIBINPUT_NO_DEVICES=1 \
            sway --unsupported-gpu -c "$WORK/sway-keys.conf" >"$WORK/sway-keys.log" 2>&1 &
        SWAY_PID=$!
        for _ in $(seq 50); do ls "$KEYS_RT"/wayland-* >/dev/null 2>&1 && break; sleep 0.1; done
        sleep 2 # foot starts and takes the focus
        KSOCK="$WORK/keys.sock"
        "$K" -c /dev/null --socket "$KSOCK" -i "kodi:$KEYS_RT" -o null-paced -s '{"display":{"width":320,"height":180}}' \
            >"$WORK/keys.log" 2>&1 &
        KPID=$!
        for _ in $(seq 100); do [[ -S "$KSOCK" ]] && break; sleep 0.1; done
        sleep 1
        python3 - "$KSOCK" <<'PY'
import sys, time
import json, socket
for k in ("menu", "info"):
    s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1])
    s.sendall((json.dumps({"cmd": "key", "name": k}) + "\n").encode()); s.recv(4096); s.close()
    time.sleep(0.5)
PY
        sleep 1
        got="$(cat "$WORK/keys.txt" 2>/dev/null || true)"
        [[ "$got" == ci ]] && pass "remote keys reach the app (menu, info -> C, I)" || fail "kodi keys: got '$got', expected 'ci'"
        kill "$KPID" "$SWAY_PID" 2>/dev/null; wait "$KPID" "$SWAY_PID" 2>/dev/null || true
    else
        echo "foot not installed: key check skipped"
    fi
else
    echo "sway / swaybg not installed, or kestreld built without Wayland: skipped"
fi

# ---------------------------------------------------------------------------
say "Kodi hosted by Kestrel: a client's picture and keys"
# Kestrel is the compositor itself (input.kodi_host = kestrel, the default). A
# terminal (foot) connects in Kodi's place: its background colour must come out
# like the same colour played as video, and Kestrel's menu/info keys must
# arrive as C and I.
if command -v foot >/dev/null && grep -q 'kodi (hosted)' <("$K" --help 2>&1); then
    HOST_RT="$WORK/host-run"; install -d -m 700 "$HOST_RT"
    HSOCK="$HOST_RT/kodi-wayland"; KSOCK="$WORK/host.sock"
    "$K" -c /dev/null --socket "$KSOCK" -i kodi -o null-paced \
        -s "{\"display\":{\"width\":320,\"height\":180},\"input\":{\"kodi_socket\":\"$HSOCK\"}}" >"$WORK/host.log" 2>&1 &
    KPID=$!
    for _ in $(seq 100); do [[ -S "$HSOCK" && -S "$KSOCK" ]] && break; sleep 0.1; done
    # (foot is given the socket's name inside XDG_RUNTIME_DIR, not a full path.)
    XDG_RUNTIME_DIR="$HOST_RT" WAYLAND_DISPLAY=kodi-wayland \
        foot -o colors.background=203050 bash -c "IFS= read -r k; printf %s \"\$k\" > $WORK/host-keys.txt; sleep 60" \
        >"$WORK/host-foot.log" 2>&1 &
    FPID=$!
    sleep 3
    python3 - "$KSOCK" <<'PY'
import json, socket, sys, time
def send(req):
    s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1])
    s.sendall((json.dumps(req) + "\n").encode()); s.recv(4096); s.close()
    time.sleep(0.3)
for k in ("menu", "info"):  # remote names
    send({"cmd": "key", "name": k})
# raw key codes, as a keyboard: Shift+a, Enter
send({"cmd": "key", "code": 42, "state": "press"})
send({"cmd": "key", "code": 30})
send({"cmd": "key", "code": 42, "state": "release"})
send({"cmd": "key", "code": 28})
PY
    sleep 1
    grep -q "Kodi's picture 1920x1080 (shared memory)" "$WORK/host.log" && pass "the client's picture reaches the host" \
        || { fail "host: no picture from the client"; tail -5 "$WORK/host.log"; }
    got="$(cat "$WORK/host-keys.txt" 2>/dev/null || true)"
    [[ "$got" == ciA ]] && pass "keys reach the hosted client (menu, info -> c, i; Shift+a -> A)" \
        || fail "host keys: got '$got', expected 'ciA'"
    # The picture as video: same colour as a BT.709 clip of the background.
    python3 - "$KSOCK" "$WORK/host-preview.rgb" <<'PY'
import base64, json, socket, sys, time
def call(req):
    s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall((json.dumps(req) + "\n").encode())
    b = b""
    while not b.endswith(b"\n"):
        b += s.recv(1 << 20)
    s.close(); return json.loads(b)
call({"cmd": "scopes", "preview_width": 320}); time.sleep(0.6)
p = call({"cmd": "scopes", "preview_width": 320})["preview"]
rgb = base64.b64decode(p["rgb_b64"]); w, h = p["width"], p["height"]
i = ((h * 3 // 4) * w + w * 3 // 4) * 3
print("host preview colour", tuple(rgb[i:i + 3]))
open(sys.argv[2], "w").write(" ".join(str(v) for v in rgb[i:i + 3]))
PY
    read -r pr pg pb <"$WORK/host-preview.rgb" || true
    (( ${pr:-0} > 15 && ${pr:-0} < 45 && ${pg:-0} > 35 && ${pg:-0} < 65 && ${pb:-0} > 65 && ${pb:-0} < 105 )) \
        && pass "the client's colour comes through ($pr, $pg, $pb for 32, 48, 80)" || fail "host colour: ($pr, $pg, $pb)"
    kill "$FPID" "$KPID" 2>/dev/null; wait "$FPID" "$KPID" 2>/dev/null || true
else
    echo "foot not installed, or kestreld built without Wayland: skipped"
fi

# ---------------------------------------------------------------------------
say "Bitstream audio round trip (IEC 61937)"
for pair in ac3:ac3 dca:dts eac3:eac3; do
    enc=${pair%%:*}; ext=${pair##*:}
    src="$WORK/a.$ext"
    ffmpeg -loglevel error -y -f lavfi -i "sine=f=440:d=2:sample_rate=48000" -ac 6 -c:a "$enc" -strict -2 "$src"
    if ! "$K" --pack-audio "$src" "$WORK/$ext.iec" >"$WORK/$ext.pack" 2>&1; then
        fail "$ext: pack failed"; cat "$WORK/$ext.pack"; continue
    fi
    # The packer reports the carrier: 48 kHz x 2 for DD and DTS, 192 kHz x 2 for DD+.
    read -r rate ch < <(grep -o '[0-9]* Hz x [0-9]* ch' "$WORK/$ext.pack" | awk '{print $1, $4}')
    ffmpeg -loglevel error -y -f s16le -ar "$rate" -ac "$ch" -i "$WORK/$ext.iec" -c copy "$WORK/$ext.wav"
    if [[ "$ext" == eac3 ]]; then
        # FFmpeg reads DD+ bursts back too; compare the payload bytes.
        ffmpeg -loglevel error -y -f spdif -i "$WORK/$ext.wav" -c copy -f eac3 "$WORK/back.$ext" || true
    else
        ffmpeg -loglevel error -y -f spdif -i "$WORK/$ext.wav" -c copy -f "$ext" "$WORK/back.$ext"
    fi
    if cmp -s "$src" "$WORK/back.$ext"; then
        pass "$ext: bit-identical after packing ($rate Hz x $ch)"
    else
        fail "$ext: round trip differs"
    fi
done

echo
if (( FAILS )); then
    printf '\033[1;31m%d check(s) failed\033[0m\n' "$FAILS"; exit 1
fi
printf '\033[1;32mall smoke checks passed\033[0m\n'
