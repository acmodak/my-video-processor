# Build and install from source

Most people should install the packages instead (`docs/install.md`). Building
from source is for development and for systems the packages don't cover.

Tested on Ubuntu 24.04 / Debian 13. Needs libplacebo ≥ 6.338.

## Dependencies

```sh
sudo apt install build-essential cmake ninja-build pkg-config \
     libplacebo-dev libvulkan-dev libavformat-dev libavcodec-dev libavutil-dev \
     libswresample-dev libasound2-dev nlohmann-json3-dev libx11-dev libxrandr-dev libwayland-dev libxkbcommon-dev wayland-protocols python3 \
     libass-dev fonts-dejavu-core
```

Nvidia proprietary driver (it provides Vulkan with `VK_KHR_display`).

## Build

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build
build/kestrel_tests
(cd ui && python3 -m unittest discover tests)
```

Options:

| Option | Default | |
|---|---|---|
| `KESTREL_WITH_FFMPEG` | ON | file playback |
| `KESTREL_WITH_ALSA` | ON | audio for file playback |
| `KESTREL_WITH_X11` | ON | fullscreen window output (shares the screen with Kodi) |
| `KESTREL_WITH_V4L2` | ON | capture from Video4Linux2 devices (HDMI input of RK3588 boards, USB/PCIe capture cards); needs only the kernel headers |
| `KESTREL_WITH_WAYLAND` | ON | Kodi as an input: Kestrel hosts Kodi as a small Wayland server and uses its GPU buffers (docs/kodi.md); needs `libwayland-dev`, `libxkbcommon-dev`, `wayland-protocols` |
| `KESTREL_WITH_DECKLINK` | OFF | capture; set `DECKLINK_SDK_DIR` to the Desktop Video SDK's `Linux/include` (headers only: the driver is found at run time) |
| `KESTREL_WITH_TENSORRT` | OFF | builds the RIFE plugin `libkestrel-rife-trt.so`; needs CUDA and TensorRT (`TENSORRT_DIR`) |
| `KESTREL_TENSORRT_STUBS` | OFF | link the plugin against stand-ins with NVIDIA's library names instead of the real libraries (package builds; set `CUDA_INCLUDE_DIR`, `KESTREL_TENSORRT_MAJOR`) |
| `KESTREL_PACKAGE_VERSION` | project version | shown by `kestreld --version`, used for packages |

The RIFE backend is a plugin so that `kestreld` runs on machines without
NVIDIA's libraries. kestreld looks for it in `$KESTREL_PLUGIN_DIR`, next to
itself (so a build tree works as is), then in `<prefix>/lib/kestrel`.

```sh
cmake -S . -B build -G Ninja -DKESTREL_WITH_DECKLINK=ON \
      -DDECKLINK_SDK_DIR=$HOME/Blackmagic_DeckLink_SDK/Linux/include \
      -DKESTREL_WITH_TENSORRT=ON
```

DeckLink and TensorRT support have not been compiled against the real SDKs
yet; expect small fixes on the first build.

## Web UI

The web UI is a React app (TypeScript, Vite) in `web/`. Its build is committed
in `ui/kestrel_ui/web`, which `kestrel-ui` serves, so the box, the packages
and `scripts/install.sh` need no Node. After changing anything in `web/`,
rebuild and commit both:

```sh
cd web
npm ci                # once
npm run dev           # live-reloading UI on http://localhost:5173, using the
                      # kestrel-ui on localhost:8080 (KESTREL_UI=http://box:8080 to change)
npm run build         # type check, then build into ../ui/kestrel_ui/web
```

CI rebuilds it and fails when the committed build does not match `web/`. The
UI talks only to the REST API (`docs/ui.md`), so a different front end can
replace it without touching the server.

### The server on Node (being ported)

`kestrel-ui` is moving from Python to Node/TypeScript, in `server/`. Until the
port is finished the packages and services still run the Python server;
`server/src/server.ts` lists what the Node one does so far (the rest answers
501). It runs the TypeScript sources directly on Node 22.18 or later (the box
will use Node 24 LTS), with no build step and no runtime dependencies. The
password file and sign-in cookies are the same as the Python server's, so the
two can replace each other on a box.

```sh
cd server
npm ci                # once: TypeScript and Node's types, for the type check only
node src/main.ts --socket /run/kestrel/kestreld.sock --port 8081   # same options as kestrel-ui
npm run typecheck
npm test              # unit tests, plus the API contract tests against both
                      # servers (KESTREL_SERVERS=node or =python for one)
```

The contract tests (`server/test/contract.test.ts`) start each server against a
fake engine and run the same requests; every API change goes there first.

## Install as a service

```sh
sudo scripts/install.sh            # add --decklink DIR / --tensorrt DIR / --ncnn as needed
```

To update later, as yourself (not with sudo):

```sh
scripts/update.sh                  # git pull (main), then install.sh; asks for sudo to install
```

The build and tests run as the user who called sudo, so `build/` and `deps/`
stay theirs; only the install runs as root. A build that had RIFE on ncnn
keeps it. Running services are restarted, so the box runs the new code at
once, and the script ends by printing what is installed (source commit,
engine version, web UI build) and fails if the installed web UI isn't the
one just built or a service isn't running.

The script installs build dependencies, builds, runs the tests, then runs
`cmake --install` (prefix `/usr/local`: `bin/`, `lib/kestrel/`,
`lib/systemd/system/`, `share/kestrel/`), creates the `kestrel` user,
`/etc/kestrel/kestrel.json` and `/var/lib/kestrel`, stops the desktop and
starts `kestreld` and `kestrel-ui`. Open `http://<box>:8080/`.

## Packages

```sh
scripts/build-packages.sh                         # build-pkg/packages/*.deb
sudo scripts/test-package-install.sh build-pkg/packages   # install, check, purge
```

`docs/install.md` describes the packages and how releases are made.

## ARM boards (RK3588)

Kestrel builds and passes its tests on 64-bit ARM (CI job `arm64`, on
Ubuntu 24.04), but there are no ARM packages yet: build from source with the
steps above, or `sudo scripts/install.sh`. It was written for the Radxa
ROCK 5 ITX (RK3588) and should suit other RK3588 boards. The step-by-step
install, the system it needs (kernel 6.10+, Mesa 25.1+) and the light
settings that switch motion off: `docs/install.md`, ARM boards.

What to expect:

- **GPU:** the board's Mali GPU through Mesa's Vulkan driver (PanVK).
  Kestrel needs what libplacebo needs, so use a recent Mesa and check that
  `vulkaninfo --summary` lists the Mali GPU (not only `llvmpipe`, the
  software driver, which is far too slow). The Mali is much slower than the
  Nvidia cards Kestrel is built around: tone mapping and geometry yes, motion
  interpolation no. `scripts/install.sh` applies `config/light.json` on ARM
  (motion off and in `repeat` mode, lighter scaling); for a manual build,
  merge it into your settings yourself.
- **Films (source `file`):** decoded on the CPU by default. The RK3588's
  hardware decoders (H.264, HEVC including 10-bit) work through the kernel's
  V4L2 request API, which needs a recent mainline kernel and an FFmpeg built
  with the V4L2 request patches (not in Ubuntu's FFmpeg yet; upstream review:
  https://code.ffmpeg.org/FFmpeg/FFmpeg/pulls/20847). Build Kestrel against
  that FFmpeg (point `PKG_CONFIG_PATH` at its `lib/pkgconfig`) and set
  Input → Hardware decoding to `v4l2request` (auto tries it too). The log
  then says `hardware decoding: v4l2request (hevc)`. 10-bit films arrive in
  Rockchip's packed format (nv15 / nv20); Kestrel unpacks them to p010 / p210
  on the CPU, so all 10 bits reach the picture.
- **HDMI input (source `v4l2`):** see `docs/capture.md`.

## Motion interpolation with RIFE

Kestrel uses RIFE (by hzwer, MIT licence) for motion estimation only: the
network measures how things move between two frames at a reduced size, and
Kestrel builds the in-between frames itself at full resolution
(`docs/interpolation.md`). Two sources of RIFE models work:

| Checkout | Models | Use it for |
|---|---|---|
| [Practical-RIFE](https://github.com/hzwer/Practical-RIFE) | v4.x (4.25 is the authors' current default) | Watching: the quality target |
| [ECCV2022-RIFE](https://github.com/hzwer/ECCV2022-RIFE) | The paper's models | Its training code (`train.py`) is the base for fine-tuning on film |

1. Try it offline first: `tools/interp_prototype.py` (see `docs/interpolation.md`).
2. Get a model. Practical-RIFE: download one from its README and put its `*.py`
   files and `flownet.pkl` in `Practical-RIFE/train_log/`. ECCV2022-RIFE: put
   the paper model's `flownet.pkl` in `ECCV2022-RIFE/train_log/`.
3. Export it at the motion size Kestrel will use (`interp.flow_width` and the
   matching height) and check the result (needs `pip install torch onnx
   onnxruntime`):
   ```sh
   python3 tools/export_rife_onnx.py --rife-dir Practical-RIFE --out rife.onnx \
           --width 1920 --height 1080 --check
   ```
   The script recognises either checkout, takes the number of refinement
   stages from the model itself (v4.25 has five, earlier v4 models four, the
   paper's models three; `--scale-list` overrides), and prints the motion it
   measures on a test picture moved by (+6, −3) pixels. `--check` compares the
   ONNX model with PyTorch. The export has a fixed size (RIFE's warp layer
   bakes in its sampling grid), so export again for another size.

   Kestrel measures motion at `interp.flow_width` and the height that keeps
   the file's frame shape. A 1920x1080 engine fits 16:9 files (including scope
   films with black bars). A file encoded without bars, such as 3840x1600,
   needs an engine of its own shape (1920x800); without one, Kestrel logs the
   size it needs and uses the CPU estimator for that file.
4. Build a TensorRT engine for your GPU:
   ```sh
   trtexec --onnx=rife.onnx --fp16 --saveEngine=/var/lib/kestrel/rife_1920x1080.engine
   ```
   Kestrel needs its RIFE plugin: package `kestrel-tensorrt`, or a build with
   `-DKESTREL_WITH_TENSORRT=ON`. The packaged plugin is built for TensorRT 10
   and CUDA 12; check what it loads with:
   ```sh
   journalctl -u kestreld | grep flow
   ```
5. Settings: `interp.enabled = true`, `interp.flow_backend = "tensorrt"`,
   `interp.model_path = "/var/lib/kestrel/rife_1920x1080.engine"`,
   `interp.flow_width = 1920`.

### RIFE on ncnn (Vulkan), for GPUs without TensorRT

The same RIFE models also run through ncnn on any Vulkan GPU (GTX 10xx
included). Build ncnn once (static, with Vulkan; Ubuntu has no package), then
the plugin:

```sh
scripts/build-ncnn.sh deps/ncnn
cmake -S . -B build -G Ninja -DKESTREL_WITH_NCNN=ON -DNCNN_DIR="$PWD/deps/ncnn"
cmake --build build        # build/libkestrel-rife-ncnn.so
```

Export the model with `tools/export_rife_ncnn.py` (same checkouts and
`--weights` as the ONNX export; needs `pip install pnnx`, and `ncnn` for
`--check`). ncnn cannot take RIFE's padding inside the model, so the model is
exported at the motion size rounded up to multiples of 64 and the plugin pads
the pictures itself. Settings: `interp.flow_backend = "ncnn"` (or `auto`),
`interp.ncnn_model_path` = the `.ncnn.param` file.

`tests/tools/make_ncnn_flow_model.py` writes a tiny model with the same inputs
and outputs and a known constant motion; the smoke tests use it to check the
plugin on lavapipe.

To fine-tune a model for film and for Kestrel's own frame building, see
`docs/training.md`.

`tests/tools/test_export_rife.py` checks the export against stand-in v4 and
v4.25 models (run it where PyTorch and onnxruntime are installed).
