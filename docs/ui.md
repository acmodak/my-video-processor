# The web UI

Kestrel is set up and adjusted from a web page served by the box itself. It
works on a laptop, a tablet or a phone on the same network, and every change
shows on the screen straight away.

![The web UI](img/ui.png)

Screenshots in this guide were taken on a software GPU playing the small test
clip in `tests/data`, so the timings and dropped-frame counts in them are not
what a real Nvidia GPU gives.

**Contents:** [Opening the UI](#opening-the-ui) ·
[How changes work](#how-changes-work) · [The page](#the-page) ·
[Tone mapping](#tone-mapping) · [Picture shape](#picture-shape) ·
[Geometry](#geometry) · [Projector](#projector) · [Room](#room) · [Motion](#motion) ·
[Display](#display) · [Audio](#audio) · [Subtitles](#subtitles) ·
[Calibration](#calibration) · [Input](#input) · [Patterns](#patterns) ·
[Profiles & backups](#profiles--backups) · [Debug](#debug) ·
[On-screen menu](#on-screen-menu) · [Remote and keyboard](#remote-and-keyboard) · [REST API](#rest-api) ·
[Troubleshooting](#troubleshooting)

---

## Opening the UI

After `scripts/install.sh` the UI runs as the `kestrel-ui` service on port 8080:

```
http://<box>:8080/
```

The installer prints the address when it finishes. To run it by hand (for
example against an engine you started yourself):

```sh
cd ui && python3 -m kestrel_ui --socket /run/kestrel/kestreld.sock --port 8080
```

| Option | Default | Meaning |
|---|---|---|
| `--socket` | `/run/kestrel/kestreld.sock` | The engine's control socket |
| `--bind` | `0.0.0.0` | Address to listen on (`127.0.0.1` for this machine only) |
| `--port` | `8080` | Port |
| `--profiles` | `/var/lib/kestrel/profiles` | Where profiles are kept |

Out of the box the UI has **no password**: anyone who can reach the port can
change settings, switch inputs and write debug files into `/tmp`. Set one on
the Security tab (see "Security" below). Either way, keep it on your home
network and never forward the port from the internet. Use `--bind 127.0.0.1` together
with an SSH tunnel if the box sits on a network you don't trust.

The UI is a separate process from the engine. Restarting it, or closing every
browser tab, never interrupts the picture.

## How changes work

- **Live.** Every control applies as you move it (after a short pause of about
  a tenth of a second, so dragging a slider doesn't flood the engine). There is
  no Apply button.
- **Not kept until you save.** Changes last until the engine restarts. Press
  **Save** (top right) to write the current settings to the engine's config
  file (`/etc/kestrel/kestrel.json` on an installed box) so they come back after
  a restart or power cut. While something is unsaved, Save shows an orange dot
  and **Revert** appears next to it: Revert puts back the saved settings.
- **Base settings** are a reference set kept on the box, for example the
  settings right after the projector was set up and calibrated. **Restore
  base** makes them active again at any time (see
  [Profiles & backups](#profiles--backups)).
- **Profiles** are named sets of picture settings you can switch between (see
  [Profiles & backups](#profiles--backups)). Loading a profile is also a live change: press Save
  afterwards if it should be what the box starts with.
- **Checked by the engine.** Values outside a control's range are pulled back
  into it, and the controls show what the engine actually uses.
- **Several browsers at once** are fine. Each sees the live state; the last
  change wins.

## The page

Four parts: the **top bar**, the **signal chain** under it, the **rail** of
pages on the left, the **settings** of the page you are on in the middle, and
the **monitor** (picture and scopes) on the right. On a narrower screen the
monitor moves below the settings; on a phone everything stacks, with the
pages as a row you can scroll sideways.

### Top bar

| Item | What it is |
|---|---|
| **Dot after "Kestrel"** | Green: the UI is talking to the engine. Red: the engine is not answering (stopped, starting, or the socket path is wrong). The page keeps retrying. |
| **Theme** | **Auto** (the default) follows the device's light or dark setting and changes with it; **Light** or **Dark** fixes it for this browser. The picture, scopes and geometry editor stay dark in both, as on a monitor. |
| **Profiles** | Quick load of a saved profile. |
| **Revert** | Shown only while something is unsaved: back to the saved settings. Alignment and calibration patterns on screen and the film's tracks are left as they are. |
| **Save** | Keep the current settings after a restart. A dot on it means there are unsaved changes. |

### Signal chain

The picture's path through the box, in order, with the live state of each
stage (updated four times a second). Clicking a stage opens its settings.

| Stage | Shows |
|---|---|
| **1 · Source** | Height of the incoming picture, HDR or SDR, its frame rate, and "sound" when the source carries sound Kestrel plays. |
| **2 · Tone mapping** | The brightest part of the current frame → the peak the tone curve is fitted to right now (nits). The fitted peak follows the frame peak with look-ahead and smoothing, so it changes before bright moments rather than after them. Below: the frame's average brightness (% of the PQ range; a jump in it is how scene cuts are found) and the cuts found so far. |
| **3 · Shape** | The picture's shape as detected from its black bars, the fit chosen, and "subtitles in the bar" when there are some. |
| **4 · Motion** | The interpolation target, or off / game mode; frames made and late ones (motion estimation not ready in time, so a simpler in-between was shown), or frames the display path dropped. Late and dropped should stay at 0 on real hardware. |
| **5 · Geometry** | On or off, and the alignment pattern if one is showing. |
| **6 · Output** | Height and refresh rate sent to the display, the signal type (Display → Signal sent), and what paces the output: `audio` (a file with sound), `wall` (a file without sound), `virtual` (writing to a file, as fast as possible) or `live` (a capture card). |

### Rail

The settings pages, grouped: **Picture** (tone mapping, picture shape,
motion, display), **Screen and room** (geometry, projector, room),
**Sources** (input, audio, subtitles, patterns) and **Set-up** (calibration,
profiles & backups, debug). Each page has its own address (`…/#geometry`), so
it can be bookmarked.

### Monitor

![Monitor: picture and waveform (Parade)](img/ui/waveform-rgb.png)

- **Picture**: a live preview of the processed frame, through your current
  tone curve and shown as on an ordinary screen, so you can judge it on a
  phone. It is drawn at the size the page shows it (sharp on high-resolution
  screens, up to 1280 pixels wide) about twice a second. It shows the picture
  *before* geometry correction; check geometry on the real screen.
- **Playback** (under the picture, while a film plays from a file): the
  file's name, where the film is and how long it runs, a bar to click or drag
  to any point, buttons to jump back or forward 1 minute or 10 seconds, and
  play/pause (after the end, play starts again from the beginning). A capture
  input has no length, so it shows none of this.
- **Waveform**: brightness of every column of the picture, bottom to top on a
  PQ-spaced scale (equal steps look equally different), labelled in nits on
  the left. Choices above it, remembered by the browser:

  | Choice | What it shows |
  |---|---|
  | **Brightest** | The brightest of red, green and blue in each pixel: what tone mapping measures, and what clips first. |
  | **Luma** | Luminance, the brightness the eye sees. Saturated colours sit lower than in Brightest. |
  | **RGB** | Red, green and blue drawn over each other. Where they meet they add up: red + green = yellow, green + blue = cyan, all three = white, so a white trace means neutral grey. |
  | **Parade** | Red, green and blue side by side, each across the full picture width. Easy to compare channel levels, e.g. a colour cast in greys. |
  | **Source nits** | The scale runs 0 to 10,000 nits: the signal as mastered. The dashed slate line is the peak the tone curve is fitted to; anything above it is compressed. |
  | **On the display** | The picture after the tone curve, from 0 to the display's peak (Display → Display peak). The rust line along the top is the display's peak: anything there is clipped. |
  | **Picture colours** | Brightest and Luma only: draw each part of the trace in the average colour of the pixels in it. |
  | **Trace** | Trace brightness, to bring out faint parts. |

  Rust ticks along the top edge mark columns with pixels at the top of the
  scale (clipped on the display, or at 10,000 nits); slate ticks along the
  bottom mark pixels at black. On the display scale the trace follows the tone
  curve as the graph below draws it; the real output can differ slightly where
  colours are pulled into the display's gamut.
- **Graph** (one at a time):
  - **Tone curve**: how source brightness (across, in nits, log scale) maps to
    display brightness (up). The dashed diagonal is "as mastered" (1:1); the
    dashed slate line is the fitted peak; the dotted rust line is the display's
    peak. Where the curve bends away from the diagonal, highlights are being
    compressed to fit the display.
  - **Histogram**: how many pixels sit at each brightness in the source. Bars
    in rust are brighter than the fitted peak.
  - **Peak, 20 s**: grey is each frame's peak, rust the fitted peak, slate bars
    scene cuts. A rust line that rises *before* the grey spikes is the
    look-ahead doing its job.

---

## Tone mapping

![Tone mapping page](img/ui/tab-tone.png)

Fits HDR films (mastered for up to 4,000 or 10,000 nits) to what your display
can really show. SDR sources are not tone mapped.

### Curve

| Control | Range | Default | What it does |
|---|---|---|---|
| Tone mapping | on / off | on | Off: HDR is clipped at the display's peak instead of fitted. Only useful for comparison. |
| Curve shape | spline, bt2390, bt2446a, st2094_40, reinhard, mobius, hable, clip | spline | The shape of the roll-off. **Spline** is the general-purpose choice. **BT.2390** is the broadcast reference and slightly softer. **ST 2094-40** follows HDR10+ style behaviour. The others are mainly for comparison. |
| Brightness | −2 to +2 stops | 0 | Treats the content as brighter (−) or dimmer (+) than measured. +0.5 brightens dark films on a dim projector; −0.5 gives more highlight detail. |
| Contrast recovery | 0 to 2 | 0.3 | Brings back fine detail that compression flattens in highlights (clouds, skies). Too high looks sharpened. Turn it off if you see flickering blocks in bright areas (see `docs/debugging.md`). |
| Knee | 0.5 to 2 | 1 | Where compression starts for the spline and BT.2390 curves. Lower keeps more mid-tone brightness and compresses highlights harder. |

### Measuring

| Control | Range | Default | What it does |
|---|---|---|---|
| Peak percentile | 90 to 100 | 99.99 | The brightest share of pixels ignored when measuring a frame, so a few specular glints don't dim the whole picture. 99.9 ignores more. Only the picture is measured: black bars, and subtitles in them, are left out while bar detection is on. |
| Lowest peak | 50 to 1000 nits | 100 | Never fit a frame as if it were dimmer than this. Stops dark scenes being blown up. |
| Highest peak | 400 to 10000 nits | 4000 | Treat anything brighter as this, so rare extreme highlights (a few masters reach 10,000 nits) don't pull the whole curve down. 10000 follows every highlight. |

### Timing

| Control | Range | Default | What it does |
|---|---|---|---|
| Look-ahead | 0 to 16 frames | 8 | Frames measured before they are shown, so the curve is ready for a bright moment instead of reacting to it: it makes room over these frames (8 ≈ a third of a second at 24 fps). Each frame adds one frame of delay; game mode uses none. |
| Smoothing | 1 to 500 frames | 60 | How slowly the curve relaxes after a bright moment within a scene (60 ≈ 2.5 s at 24 fps). Higher is calmer but slower to recover in dark scenes. A cut resets it at once. |
| Scene change from | 0 to 20 % PQ | 1 | Average-light jump where the curve starts blending towards the new scene. |
| Hard cut at | 0 to 20 % PQ | 3 | Average-light jump treated as a new scene: the curve jumps instead of gliding. Must be at least "Scene change from" (the engine swaps them otherwise). |
| Cut compared with | 1 to 240 frames | 12 | The jump is measured against the average light of about this many recent frames (12 ≈ half a second at 24 fps), so slow changes of light are not taken for cuts. |
| Scene memory | 0 to 120 s | 20 | Brightness belongs to a scene, not to a shot. When a cut returns to a shot seen within this time (the other side of a conversation, say), the shots since then are fitted to the brightest of them, so the same face keeps the same brightness as the camera cuts back and forth. 0 fits every shot on its own. |

**Tips.** Set Display → Display peak to your display's *measured* white first;
everything here depends on it. Watch Peak over time while changing Smoothing:
the teal line should follow scenes without visibly pumping.

## Picture shape

![Picture shape tab](img/ui/tab-shape.png)

Where the picture goes on the screen: screen shape, zoom, black-bar detection,
non-linear stretch and masks.

### Screen

| Control | Range | Default | What it does |
|---|---|---|---|
| Screen shape | 1.0 to 3.0 | 1.78 | The physical screen's aspect ratio: 1.78 for 16:9, 2.35 or 2.40 for a scope screen. |
| Anamorphic lens | 1.0 to 2.0 | 1.0 | 1.0 without a lens. With an anamorphic lens, its stretch factor (commonly 1.25, 1.33 or 1.5). Kestrel then squeezes the picture so the lens stretches it back. |
| Fit | fit, fill_height, fill_width, nls, crop_fill | fit | **fit**: whole picture, bars where shapes differ. **fill_height**: fill the screen's height (scope films on a scope screen). **fill_width**: fill the width. **nls**: fill the screen without black bars by stretching the edges more than the centre, horizontally or vertically, and optionally squeezing the other axis a little (see below). **crop_fill**: fill the screen, cropping whatever doesn't fit. |
| Vertical position | center, top, bottom | center | For a scope picture on a 16:9 screen (constant image width): move it to the top or bottom of the screen. |

### Detection

| Control | Range | Default | What it does |
|---|---|---|---|
| Detect black bars | on / off | on | Find the film's real shape from its black bars and follow changes (IMAX scenes that open up). |
| Bar threshold | 0.005 to 0.2 (PQ) | 0.04 | Rows darker than this count as bar. Raise it if dark film grain at the edges is mistaken for picture. |
| Hold before shrinking | 1 to 240 frames | 6 | A *smaller* picture must last this long before the zoom follows, so a dark scene doesn't make the picture jump. A *larger* picture is followed at once, so nothing is ever cut off. |
| Ignore dark frames | 0 to 50 nits | 8 | Frames with nothing brighter than this keep the current shape: in a night scene the picture's edges can't be told from the bars. 0 judges every frame. |
| Keep subtitles in view | on / off | on | When subtitles sit in the lower bar of a scope film, shrink the picture just enough to keep them on the screen. |

### Non-linear stretch

Used with Fit = nls. It works in both directions:

- **Picture narrower than the screen** (16:9 on a scope screen): the sides are
  stretched outwards, most of it near the edges where it is least noticed.
- **Picture wider than the screen** (a 2.40 film on a 16:9 TV or projector
  screen): the top and bottom are stretched outwards instead.

The change of shape can be shared between the two axes: widening one and
squeezing the other a little each looks more natural than doing it all on one
axis. A crop (zoom) can take part of it first, at the cost of losing a little
picture.

| Control | Range | Default | What it does |
|---|---|---|---|
| NLS strength | 0 to 1 | 0.5 | 0: even stretch across the picture. 1: the centre keeps its true shape and the edges take everything. |
| Protected centre | 0 to 1 | 0.6 | Part of the picture (across its width and height) kept (almost) unstretched. |
| Squeeze share | 0 to 1 | 0.3 | 0: only the stretched axis changes. Higher: that share of the change of shape (in stops) is done by squeezing the other axis — the top and bottom for 16:9 on scope, the sides for scope on 16:9 — again mostly at its edges. |
| Crop first | 0 to 0.25 | 0 | Share of the picture cut off before stretching: top and bottom for a narrower picture, the sides for a wider one. Less is then left to stretch. Never cuts more than a plain zoom to fill would. |

### Masks

Black masks over the edges of the output (top, bottom, left, right), each 0 to
0.45 of the output size. Use them to hide light spilling onto the screen frame
or a soft picture edge.

## Geometry

![Geometry tab](img/ui/geometry-keystone.png)

Geometry correction reshapes the picture so it lands square on the screen:
keystone, lens distortion, curved screens, fine local corrections and panel
convergence. It works on the picture after scaling and tone mapping, with
sharp (bicubic) resampling, smooth anti-aliased edges, and extra samples
wherever the correction shrinks the picture so fine detail does not shimmer.

> **Fix it optically first.** Every pixel of digital correction is resampled,
> and pulling corners in means the picture uses fewer of the display's pixels.
> Use the projector's lens shift, zoom and physical placement to get as close
> as you can, keep the projector's own keystone **off**, then use Kestrel for
> what is left. Small corrections are invisible; large ones cost sharpness.

### Correction

| Control | What it does |
|---|---|
| Geometry correction | Switches everything on this page on or off at once (the pattern still shows when off, unwarped). Handy for a before/after comparison. |
| Pattern on the screen | Replaces the picture with an alignment pattern drawn *through* the correction, so the pattern shows exactly where the picture will go. **Off**: the picture. **Grid**: a crosshatch with a border, centre cross and a circle (which must look round). **Points**: a dimmer grid with every control point marked, and the one selected in the editor highlighted in yellow. **Convergence**: a 1-pixel white crosshatch for colour alignment. |

The patterns are a live aid only. They are never saved with Save or in a
profile, so the box can never start up showing one. If one is left on, the
**Back / Stop** key on the remote clears it (the next press stops playback as
usual). Patterns also show while nothing is playing, so you can align the
projector before starting a film.

![Points pattern as projected](img/ui/pattern-points.png)

*The Points pattern as sent to the projector: corners pulled in by keystone,
the centre grid point moved, and that point selected (yellow).*

### The editor

The editor shows the output (dashed outline: everything the projector can
light) and the shape the picture takes inside it, as a mesh. Lens distortion
is not drawn in the editor; check it with the pattern on the screen.

Choose what the points are with the three buttons above it:

- **Keystone (8 points)**: the four corners and four edge centres. Moving one
  bends the whole picture smoothly. Use this first.
- **Fine grid**: a grid of points spread evenly over the whole screen for local
  corrections the 8 points can't make (a wavy screen, a lens with uneven
  distortion, a curved screen that isn't a perfect cylinder).
- **Convergence**: red and blue alignment (see below).

To move a point:

1. **Click** it. It turns orange in the editor and, with the Points pattern on,
   gets a yellow ring on the real screen so you know which one you have.
2. **Drag** it, or use the **arrow buttons** / **arrow keys**. The read-out
   under the editor shows its offset in output pixels.

| Key (editor focused) | Action |
|---|---|
| ← → ↑ ↓ | Move the selected point one step |
| Shift + arrow | Move four steps |
| `]` or Tab | Next point |
| `[` or Shift + Tab | Previous point |
| `0` | Put the selected point back where it started |
| Esc | Deselect |

| Setting under the editor | Meaning |
|---|---|
| **Step** | How far one arrow press moves a point, in output pixels (0.25, 0.5, 1, 4 or 16). Use 4 or 16 to get close, then 1 or less to finish. |
| **Magnify** | Draws the offsets 2, 4 or 8 times larger in the editor so small corrections are visible. It changes only the drawing, not the correction. |
| **‹ ›** | Previous / next point. |
| **Centre point** | Put the selected point back (same as `0`). |

Keystone points move up to a quarter of the screen in any direction; fine-grid
points up to a tenth.

### Fine grid

![Fine grid](img/ui/geometry-grid.png)

Pick a size under **Grid points**: 3 × 3, 5 × 3, 5 × 5, 9 × 5, 9 × 9, 17 × 9 or
17 × 17 (columns × rows). The points are spread evenly over the whole output,
corners included, and the surface between them is a smooth spline that passes
exactly through every point, so moving one point bends only its neighbourhood.

Changing the size keeps the shape: the corrections already made are carried
over to the new points. A sensible order is to start at 5 × 5 for the broad
shape, then go up to 9 × 9 or 17 × 9 only where a local wobble remains. Choosing
**Off** removes the grid and its corrections.

The grid adds to keystone and curved-screen correction rather than replacing
them.

### Lens

For projector lenses that bow straight lines.

| Control | Range | Default | What it does |
|---|---|---|---|
| Barrel / pincushion | −0.5 to 0.5 | 0 | Straightens lines that bow. Positive bows the edges of the picture outward, which corrects a lens that bows them inward (pincushion); negative bows them inward, correcting barrel distortion. |
| Corner distortion | −0.5 to 0.5 | 0 | A second, higher-order term that acts mostly in the far corners. Set Barrel first so the edge centres are straight, then use this if the corners still bend. |
| Lens centre height | −0.5 to 0.5 | 0 | Where the distortion is centred, as a fraction of the height from the middle (− up, + down). A projector using lens shift sees the picture through the top or bottom of its lens, so the distortion centre is off the picture's middle. If correcting the top edge makes the bottom edge worse, move this. |

### Curved screen

For a cylindrical (horizontally curved) screen. The sides of the screen are
closer to the projector, so the picture there comes out shorter, and if the
projector is above or below the middle, horizontal lines bend.

| Control | Range | Default | What it does |
|---|---|---|---|
| Curved screen: edge height | −0.15 to 0.15 | 0 | Makes the picture taller (+) or shorter (−) at the sides, growing towards the edges. Set it so the top and bottom edges of the Grid pattern follow the screen's top and bottom. |
| Curved screen: bend | −0.15 to 0.15 | 0 | Bends horizontal lines down (+) or up (−) at the sides: a "smile" or "frown". |

The centre column of the picture is never moved by either. If the screen's
curve isn't quite regular, finish with the fine grid.

![Grid pattern with curved-screen correction](img/ui/pattern-grid.png)

### Convergence

![Convergence](img/ui/geometry-convergence.png)

Three-panel projectors (LCD, LCoS) can show the red, green and blue images
slightly misaligned, which gives white text coloured edges. Kestrel can shift
red and blue against green by fractions of a pixel.

| Control | Range | Step | What it does |
|---|---|---|---|
| Red across / Red up / down | −4 to 4 px | 0.25 | + moves red right / down |
| Blue across / Blue up / down | −4 to 4 px | 0.25 | + moves blue right / down |

Turn on the **Convergence** pattern and stand close to the screen. Adjust until
the white lines show no red or blue fringe on either side.

![Convergence pattern, magnified](img/ui/pattern-convergence-zoom.png)

*The convergence pattern magnified, with red 1.5 px right and blue 1 px up:
the fringes you are trying to remove.*

These four shifts apply to the whole picture.

**Zones.** Panels often converge differently across the screen: fine in the
middle, a pixel off in a corner. Choose a grid of **zone points** (3 × 3, 5 × 3,
5 × 5, 9 × 5 or 9 × 9) spread over the whole screen. Each point has its own red
and blue shifts (−4 to 4 px, 0.25 steps), blended smoothly between points and
added to the whole-picture shifts. Click a point on the small map to select it;
the convergence pattern marks it with a yellow ring on the screen. Coloured
strokes on the map show the shift at each point (red and blue, exaggerated).

Work in this order: whole-picture shifts with the centre of the screen
converged, then only the zones that still show fringes. Changing the grid size
keeps the shifts already set. **This point** and **All zones** reset them.

Sub-pixel shifts slightly soften each colour, so use the smallest values that
remove the fringe.

### Reset

**Keystone**, **Fine grid** and **Everything** put that part back to no
correction. Each needs a second click within three seconds to confirm.
"Everything" resets every geometry setting, including lens, curved screen,
convergence (with the zones) and the grid size.

### Suggested order

1. Projector: lens shift, zoom, focus; its own keystone and warping off.
2. Picture shape tab: set Screen shape, lens and Fit.
3. Geometry on, pattern **Grid**.
4. **Keystone**: move the four corners onto the screen's corners, then the
   edge centres to straighten the edges.
5. **Lens**: if edges still bow evenly, Barrel; then Lens centre height; then
   Corner distortion.
6. **Curved screen** if you have one.
7. **Fine grid** for whatever is left, pattern **Points**.
8. **Convergence** with the Convergence pattern, close to the screen.
9. Pattern **Off**, check with a film, then **Save**. Save a profile too if you
   use more than one screen shape (for example a lens memory for scope).

### Cost

When no geometry, NLS or mask is in use, the warp pass is skipped entirely.
When it runs it is one compute pass over the output (a few tenths of a
millisecond at 4K on a mid-range Nvidia GPU, by estimate); convergence makes
it three samples per pixel, and areas the correction shrinks by more than a
quarter take four to nine.

## Projector

![Projector tab](img/ui/tab-projector.png)

Two things over the network: for a constant-height scope screen with a
projector that zooms its lens, Kestrel recalls the projector's lens memory to
match each film's shape; and it can switch the projector's picture mode
between SDR and HDR content. Supported: **JVC D-ILA** projectors (their Installation memories) and
**Sony** projectors (their Picture Positions, over PJ Talk).

Set up the memories on the projector first (zoom, focus and shift for 16:9,
and for scope), make sure network control is switched on there, then fill in
this page.

### Connection

| Control | Default | What it does |
|---|---|---|
| Projector | none | **jvc**, **sony**, or none (off). |
| Address | (empty) | The projector's IP address. Give it a fixed address in your router. |
| Port | 0 | 0 uses the maker's default: JVC 20554, Sony 53484. |
| Password / community | (empty) | **JVC:** the network password, if one is set on the projector (2021 and later models), up to 16 characters. **Sony:** the PJ Talk community, four characters, "SONY" unless you changed it. |

### Lens memories

| Control | Range | Default | What it does |
|---|---|---|---|
| Memory for 16:9 and 1.85 | 0 to 10 | 0 | Memory for pictures narrower than 1.9:1. 0 leaves the lens alone. |
| Memory for 2.00 to 2.20 | 0 to 10 | 0 | For in-between shapes (2.00:1 films). 0 uses the scope memory. |
| Memory for scope | 0 to 10 | 0 | For 2.2:1 and wider (2.35, 2.39, 2.40). |
| Move the lens | film, always, off | film | **film:** move only to a *wider* memory within a film, never back until the next film starts. A studio logo in 16:9 followed by a scope film moves the lens once, and an IMAX section that opens up to 1.90 does not swing the lens back and forth. **always:** follow every lasting change. **off:** never move it. |
| Wait before moving | 0 to 120 s | 5 | A new shape must last this long first. |

Memory numbers: **JVC** 1–10 are the Installation memories 1–10. **Sony** 1 =
1.85:1, 2 = 2.35:1, 3 onwards = Custom 1, 2, 3 (as the projector names its
Picture Positions).

The shape comes from black-bar detection (Picture shape → Detect black bars),
so keep that on. Commands go out on their own thread: a projector that is off
or unreachable never holds up the picture.

### Picture mode

| Control | Default | What it does |
|---|---|---|
| For SDR films and sources | leave as it is | Picture mode sent when the content becomes SDR. |
| For HDR films and sources | leave as it is | Picture mode sent when the content becomes HDR. Kestrel already tone maps HDR, so this is usually a calibrated SDR / BT.2020 user mode rather than the projector's own HDR mode. |

**JVC:** a list of the modes in JVC's control specification (Film, Cinema,
Natural, HDR10, Frame Adapt HDR, User 1–6, HLG); not every model has every
mode. **Sony:** the Calib. Preset number, which depends on the model (see its
protocol manual). The mode is sent when the content changes between SDR and
HDR, and when you change the choice; **Send now** tries it straight away.
Details and command bytes: [docs/automation.md](automation.md#projector-picture-mode).

### Test

The buttons 1–5 recall that memory straight away. The line under "Recall a
memory now" says what happened last: the memory recalled, or why it failed
(cannot connect, wrong password, projector in standby, no such memory).

What is sent, for checking against the maker's documents:

| | Connection | Command |
|---|---|---|
| JVC | TCP; projector sends `PJ_OK`, Kestrel sends `PJREQ` (or `PJREQ_` + password, padded to 16 with NUL), projector sends `PJACK` | `21 89 01 49 4E 4D 4C 3n 0A` (Installation Mode Load, n = memory − 1); acknowledged `06 89 01 49 4E 0A` |
| Sony | TCP, SDCP version 2 | `02 0A` + community + `00 00 66 02 00 0n` (Picture Position, n = memory − 1); the reply's 7th byte is `01` when accepted |

JVC models from 2024 on that ask for a hashed password are not tested; if the
projector refuses the password, clear it on the projector while testing.

## Room

![Room tab](img/ui/tab-room.png)

Room control: triggers that send messages to other devices when something
changes, and the automation server for control systems. The full guide, with
the protocol, is [docs/automation.md](automation.md).

- **Now**: the current events: content (HDR / SDR), film shape (narrow,
  medium, scope), playback, input, game mode.
- **Triggers**: each one is *when* an event takes a value (or changes at all),
  optionally *wait* a few seconds, then *send* a TCP or UDP message or an HTTP
  request. Messages take escapes (`\r`, `\n`, `\xHH`) and fields (`{aspect}`,
  `{ratio}`, `{hdr}`, …). The switch turns a trigger off; **Test** sends it now;
  the line under it shows when it last fired and whether that worked.
- **Automation server**: on / off and the TCP port (44077), with how many
  control systems are connected.

Room settings are kept as soon as you change them (no Save needed) and are
part of backups.

## Motion

![Motion tab](img/ui/tab-motion.png)

Motion interpolation makes in-between frames so 24 fps films move smoothly at
120 Hz. See `docs/interpolation.md` for how it works and its limits.

| Control | Range | Default | What it does |
|---|---|---|---|
| Interpolation | on / off | off | Make in-between frames. |
| Method | repeat, blend, flow | flow | **flow**: motion-compensated (the real thing). **blend**: cross-fade between frames, for comparison. **repeat**: show each frame several times, as without interpolation. |
| Output rate | Standard rates: 24, 25, 30, 48, 50, 59.94, 60, 72, 90, 100, 119.88, 120, 144, 240 Hz | 120 | The display rate to aim for. Kestrel picks, from the modes the display really offers, the standard rate nearest to it that is at least twice the source rate: a whole multiple (24 → 120, 25 → 100) or a half step (23.976 → 59.94) is preferred when about as close, but any standard rate works, since Motion makes every frame at its own moment (23.976 → 60.000 on a 4K link that stops at 60 Hz). Rates a hair off a multiple (24.000 on 119.88) are never picked. 1:1 only when nothing else is offered: there is nothing to make there. "Whole multiples of the source only" (0): no other rates. |
| Smoothness | 0 to 1 | 1 | 1: full motion. Lower values keep the in-between frames nearer the real ones, keeping some of the film's cadence. |
| Motion estimator | cpu, tensorrt, nvof | cpu | **cpu**: works on any machine, lowest quality. **tensorrt**: RIFE on the GPU, the quality target (needs a model, see `docs/build.md`). **nvof**: not built yet; falls back to cpu. |
| Model / engine file | path | (empty) | ONNX model or TensorRT engine for the tensorrt estimator. |
| Estimation width | 128 to 3840 px | 480 | Motion is measured on a copy of the picture this wide. Wider is more accurate and slower. |
| Occlusion mask | on / off | on | With RIFE (ncnn): each made pixel is taken from the frame where it is visible, using RIFE's own occlusion mask and its motion from the in-between picture, instead of a mix of both frames, which shows as a double image around anything being covered or uncovered (a person walking behind a car). Off: the older blend, for comparison. No effect with the CPU estimator or a model exported without the mask (the log says so). |
| Confidence | 0 to 1 | 0.5 | Where the forward and backward motion disagree by more than this allows, those pixels fall back to the nearest real frame (fewer artefacts, a little less smoothness). CPU estimator only: RIFE's forward and backward motion are the same field, so the check can't see occlusions there; the occlusion mask does that job. |
| Scene cut | 0.5 to 50 % PQ | 6 | Never make in-between frames across a jump this large in average light. |

If Late in the live strip climbs, motion estimation is too slow for the frame
rate: lower Estimation width or the Output rate.

## Display

![Display tab](img/ui/tab-display.png)

What the display is and what is sent to it. Set these first: tone mapping,
gamut and timing all depend on them.

| Control | Range | Default | What it does |
|---|---|---|---|
| Signal sent | sdr_bt709, sdr_bt2020, hdr10 | sdr_bt2020 | **sdr_bt2020**: SDR gamma with the wide BT.2020 gamut, the usual choice for a projector calibrated to it. **sdr_bt709**: plain SDR for displays without wide gamut. **hdr10**: send HDR10 and let the display finish the tone mapping (Kestrel still fits the content to Display peak). |
| Display peak | 20 to 10000 nits | 100 | The display's measured white. On a projector this is typically 50–200 nits depending on screen size and lamp. |
| Display black | 0 to 5 nits | 0.005 | The display's measured black. Lets the curve keep shadow detail above the display's floor. |
| Gamma (SDR) | bt1886, 2.2, 2.4 | bt1886 | The display's calibrated gamma for SDR outputs. |
| Display gamut | bt709, p3, bt2020 | bt2020 | The colours the display really covers. Colours outside it are mapped in gracefully instead of clipped. |
| Width / Height | 640–7680 / 360–4320 | 3840 × 2160 | Output resolution. |
| Refresh | From the source, or a standard rate | From the source | From the source: chosen for each film (and from Motion → Output rate). Otherwise a fixed rate; without Motion, a rate that isn't a whole multiple of the film (24 on 60) gives 3:2 judder. |
| Frames rendered ahead | 2 to 8 | 3 | How many finished frames the display queue holds. Each frame is rendered that many refreshes before it is shown, so one slow frame (a scene change, the GPU busy with motion estimation) is absorbed instead of shown late. Each one adds a refresh of delay (3 at 120 Hz: 25 ms). Raise it if Status shows *late refreshes*; game mode always uses 2. With the sound as master the picture is timed for when it is shown, so lip sync does not change with this setting. |
| Upscaler | ewa_lanczossharp, ewa_lanczos, lanczos, spline36, bicubic, mitchell, bilinear | ewa_lanczossharp | Filter for enlarging (1080p → 4K). The EWA filters are the sharpest without artefacts. |
| Downscaler | mitchell, hermite, lanczos, ewa_lanczos, bicubic, bilinear | mitchell | Filter for shrinking. |
| Anti-ringing | 0 to 1 | 0.6 | Suppresses halos next to sharp edges caused by the sharper filters. |
| Deband | on / off | on | Smooths banding in skies and gradients from compressed sources. |

## Audio

![Audio tab](img/ui/tab-audio.png)

For files played on the box. Capture sources send their audio straight to the
receiver (see `docs/capture.md`).

| Control | Range | Default | What it does |
|---|---|---|---|
| Audio device | ALSA name | default | The HDMI output, e.g. `hdmi:CARD=NVidia,DEV=0`. `aplay -L` on the box lists the names. |
| Bitstream | on / off | on | Send Dolby Digital, DD+, TrueHD (Atmos), DTS and DTS-HD MA untouched for the receiver to decode. Off: decode to PCM on the box. |
| Lip sync | −500 to 500 ms | 0 | Positive delays the sound. Use it to match the display's and receiver's own delays. |
| Preferred languages | list | (empty) | Audio languages in order of preference, such as `en, ja`. Codes can be two or three letters, or English names. Empty: the film's own default track. Ties go to the default track, then the one with most channels. |

To pick an audio track for the film that is playing, use the [Subtitles](#subtitles) tab.

## Subtitles

![Subtitles tab](img/ui/tab-subs.png)

Kestrel draws subtitles itself when it plays a file: text subtitles (SRT,
ASS/SSA with their styles and embedded fonts, WebVTT) and image subtitles
(Blu-ray PGS, DVD, DVB). Subtitle files next to the film are found
automatically when they are named after it: `Film.srt`, `Film.en.srt`,
`Film.en.forced.srt`, `Film.fr.sdh.ass`. Capture sources arrive with any
subtitles already in the picture.

Subtitles are added after the picture has been measured for tone mapping, so
they never change it, and they are drawn before geometry correction, so they
follow the screen's shape.

### This film

| Control | What it does |
|---|---|
| Audio track | Automatic (by preferred language), or a particular track. Changing it restarts the film from the same point after a short pause. |
| Subtitle track | Automatic (by the rules below), Off, or a particular track. Each is listed with its language, format and flags (forced, SDH, file, default). |

These choices last for the film that is playing. The next film starts with
automatic choices again, and they are never saved.

### Choosing

| Control | Range | Default | What it does |
|---|---|---|---|
| Show subtitles | auto, off, forced, on | auto | **auto:** if the film's audio is in one of your languages, show only *forced* subtitles (signs, foreign-language lines); otherwise show full subtitles in your first language that has them. **forced:** forced subtitles only. **on:** always full subtitles. **off:** none. |
| Preferred languages | list | en | Your languages in order, such as `en, fr`. |

Full subtitles prefer the track marked default, then normal over SDH (for the
deaf and hard of hearing), then tracks inside the file over separate files.
A track counts as forced when the file marks it so, or its name contains
"forced".

### Look

| Control | Range | Default | What it does |
|---|---|---|---|
| Size | 0.5 to 2 | 1 | Relative to the size the subtitles were made with. |
| Brightness | 20 to 400 nits | 80 | How bright white text is. Subtitles at full HDR brightness are glaring in a dark room; 60–100 nits is comfortable. On an SDR output it cannot go above Display peak. |
| Keep inside | screen, picture | screen | **screen:** subtitles stay inside the screen area. On a 16:9 screen a letterboxed scope film then gets its subtitles in the black bar below the picture. **picture:** subtitles stay on the picture itself. Either way, image subtitles that would fall off a cropped or zoomed screen are moved up into view. |
| Bottom gap | 0 to 0.3 | 0.04 | Distance from the bottom of that area, as a fraction of its height. |

With an anamorphic lens, text is drawn squeezed so the lens restores its
proportions.

On the remote: **S** (or a Subtitle key) cycles through the subtitle tracks
and Off; **A** cycles the audio tracks.

## Calibration

![Calibration tab](img/ui/tab-cal.png)

Calibration software (Calman, ColourSpace, HCFR, DisplayCAL) measures the
display through Kestrel and makes a 3D LUT that corrects it. The full
procedure, per program, is in [calibration.md](calibration.md).

### 3D LUT

| Control | Default | What it does |
|---|---|---|
| Use 3D LUT | off | Correct the output with the LUT chosen below. |
| LUT for SDR | none | The LUT used for SDR signals, and for HDR10 when that has none of its own. |
| LUT for HDR10 | same as SDR | The LUT used when Display → Signal sent is `hdr10`. A LUT is made for one kind of signal, so SDR and HDR10 each need their own. |
| Add a LUT | | Upload a 3D `.cube` file (up to 64 MB, 2 to 256 points). It is checked first: a 1D LUT, or a file with the wrong number of entries, is refused. |

The list shows the LUTs on the box (`/var/lib/kestrel/luts`), with their size,
and a Delete button for each. The LUT is applied to the output signal after
tone mapping and before geometry correction and subtitles.

### Pattern generator

| Control | Default | What it does |
|---|---|---|
| Pattern generator | off | `resolve`: connect to calibration software waiting for a "Resolve" pattern generator and show its patches. |
| Calibration computer | (empty) | IP address of the computer running the software. |
| Port | 20002 | The software's port for the Resolve protocol. |
| Apply the LUT to patches | off | Off to measure the display as it is (making a LUT); on to measure through the LUT (checking it). |
| Status | | *Connected*, the number of patches received and the last one (code values, bit depth, window size), or why it cannot connect. |

While the generator is on, the film pauses and the screen shows only the
patches, exactly as sent: no tone mapping, scaling, geometry, subtitles or
menu. Turning it off carries on with the film. It is never saved as on.

## Input

![Input tab](img/ui/tab-input.png)

| Control | Range | Default | What it does |
|---|---|---|---|
| Source | testpattern, file, decklink, v4l2, kodi, idle, patterns | testpattern | **file**: play a file (normally started from Kodi with `kestrel-play`, see `docs/kodi.md`). **decklink**: the capture card. **v4l2**: any Video4Linux2 capture device, such as the HDMI input of RK3588 boards (see `docs/capture.md`). **kodi**: Kodi's menus, from Kodi running headless (`docs/kodi.md`, "Kodi inside Kestrel"). **testpattern**: a moving built-in pattern. **idle**: nothing; the output window hides so the desktop or Kodi is visible. **patterns**: the set-up patterns (see [Patterns](#patterns)). |
| File | path | (empty) | The file to play, as a path on the box. |
| Loop file | on / off | off | Start the file again at its end. |
| After a film | auto, idle, kodi | auto | What the screen goes back to when a film stops (the remote's Back/Stop, or the end of a film started from Kodi): **auto** (Kodi's menus when Kodi is connected to Kestrel, else black), **idle** (black; a Kodi window on the desktop shows again) or **kodi** (Kodi's menus through Kestrel). |
| Remote control | auto, on, off | auto | Read the remote straight from the box's input devices (USB IR receivers such as FLIRC, MCE remotes, keyboards; they are grabbed, so the console does not see them). **auto:** with the direct display output. While Kodi's menus are shown the keys go to Kodi; during a film, to Kestrel. The kestrel user needs group `input` (the package adds it). |
| Kodi runs in | kestrel, sway | kestrel | **kestrel:** Kestrel hosts Kodi itself (a small Wayland server; Kodi's GPU pictures are used directly; `kestrel-kodi.service`). **sway:** the older way, Kodi in a headless sway, copied; does not work on NVIDIA. |
| Kodi socket | path | /run/kestrel/kodi-wayland | Where Kestrel listens for Kodi (Kodi runs in = kestrel). |
| sway compositor | path | /run/kestrel-kodi | Kodi runs in = sway only: the folder of the headless sway, or its Wayland socket. |
| Hardware decoding | auto, cuda, vaapi, vulkan, v4l2request, no | auto | **auto** tries the Nvidia decoder, then VA-API, Vulkan and V4L2 request (ARM boards; needs an FFmpeg built with it, see `docs/build.md`), and falls back to the CPU. |
| DeckLink device | 0 to 15 | 0 | Which DeckLink input, when there is more than one. |
| V4L2 device | path | /dev/video0 | Which V4L2 device, for source v4l2. `v4l2-ctl --list-devices` lists them. |
| Capture signal | auto, sdr, hdr10, hlg | auto | What a capture input carries. **auto:** as the device reports it. Some HDMI receivers do not report HDR; if HDR looks washed out, set **hdr10** (or **hlg**). |
| Game mode | auto, off, on | auto | For games: no tone-mapping look-ahead, no motion interpolation and the shortest queue, so the picture leaves as soon as it arrives. **auto:** on for capture input above 30 fps (consoles and PCs), off for films. |

Changing the source or file switches straight away. Input settings belong to
the box and are never part of a profile.

## Patterns

![Patterns tab](img/ui/tab-patterns.png)

Set-up patterns like the ones on a test disc, built in. **Show** on a pattern
switches the input to it; the switch at the top goes back to the previous
input (a film that was playing has to be started again).

The patterns are 10-bit limited-range video, as on a disc (black is code 64,
white 940), drawn at the output size so one pattern pixel is one output pixel.
They go through the whole chain: tone mapping, the 3D LUT, picture shape and
geometry, so they show what a film would look like. While a pattern is shown,
black-bar detection and contrast recovery are off, so the pattern is not
cropped or sharpened.

| Pattern | Use |
|---|---|
| **Black clipping** | Bars at codes 56 to 92 on black (64). Raise the display's brightness until bar 68 just shows, then lower it until 64 and the bars below disappear. Bars below 64 are blacker than black: Kestrel's processing clips them, so they always match the background. |
| **White clipping** | Bars at 920 to 1016 on white (940). Lower the display's contrast until the bars above 940 stay distinct, or as far as it allows. |
| **Grey steps** | 0 to 100 % in 5 % steps: every step distinct and neutral grey. |
| **Grey ramp** | A smooth ramp (top) and the shadows 0 to 20 % stretched out (bottom): look for bands, steps or colour tints. |
| **Colour bars** | 75 % bars over 100 % bars: white, yellow, cyan, green, magenta, red, blue. |
| **Colour saturation** | Red, green, blue, cyan, magenta, yellow from 0 to 100 % saturation at 75 % level. |
| **Sharpness** | Line pairs 1, 2, 3 and 4 pixels wide (vertical and horizontal) and a 1-pixel checkerboard: crisp lines, no halos, none missing. Set geometry correction off first, or judge what it does to fine detail. |
| **Framing** | A 1-pixel border at the very edge (all four sides must be visible), lines at 2.5 % and 5 % in, a centre cross and a circle that should look round. |
| **Window** | A 10 % window at the chosen **Level** on black. |
| **Full field** | The whole screen at the chosen **Level**: uniformity and the colour of white. |
| **HDR highlights** | Boxes at 100 to 10,000 nits, each with a slightly brighter centre. Where the centre disappears, highlights are clipped. Always HDR10. |

| Control | Range | Default | What it does |
|---|---|---|---|
| Signal | sdr, hdr10 | sdr | SDR (BT.709) or HDR10 (PQ, BT.2020), like a test disc of that kind. In HDR10 the colour patterns use the 203-nit HDR reference white. |
| Level | 0 to 100 % | 50 | Signal level of the window and full-field patterns. |

Dynamic tone mapping adapts to HDR patterns as it does to films. To see the
display alone, set Tone mapping off (or Debug → Bypass → Tone mapping).

## Profiles & backups

![Profiles tab](img/ui/tab-profiles.png)

### Settings and base

| Item | What it does |
|---|---|
| **Saved / Changed since the last save** | Whether the settings in use differ from the saved ones. **Save** and **Revert** do what the buttons in the top bar do. |
| **Keep current as base** | Stores the settings in use as the box's base settings (click twice to confirm). Do it once the projector is set up and calibrated. |
| **Restore base** | Makes the base settings active again; press Save to keep them. The input stays as it is. The line above lists which settings now differ from the base. |

The base is kept in `/var/lib/kestrel/base.json`. It never holds an alignment
or calibration pattern, nor a film's track numbers.

### Backups

A backup holds the saved settings, the base settings and every profile. One
is made each day when something has changed (by the web UI service, so it has
to be running), and the newest 30 are kept in `/var/lib/kestrel/backups`.

- **Back up now** makes one straight away.
- **Download** saves it as a JSON file; **Upload a backup…** adds one, for
  example to move a set-up to a new box.
- **Restore** (click twice) puts back the base and the profiles (profiles with
  the same name are replaced) and makes the backed-up settings active; press
  Save to keep them. The input stays as it is.

Calibration LUT files are not in backups: copy `/var/lib/kestrel/luts` if you
need them elsewhere. `apt purge` deletes backups along with everything else.

### Profiles

A profile is a named set of picture settings: tone mapping, picture shape,
geometry, motion, display, scaling, audio and calibration. Typical uses: Film
vs Daytime TV, or one profile per lens memory on a scope screen.

- **Save as profile**: type a name (letters, digits, spaces, `_ - .`, up to 64
  characters) and press the button. Saving under an existing name replaces it.
- **Load** (here or from the **Profile…** menu at the top): applies it live.
- **Delete**: removes it.

Profiles never contain the input, output or server settings, nor an alignment
pattern. They are JSON files in `/var/lib/kestrel/profiles`, one per profile,
so they can be copied between boxes or edited by hand.

## Security

![Security tab](img/ui/tab-security.png)

By default anyone on the network can open the page. Set a password here and
the web UI, the REST API and the automation server all ask for it.

| Section | What it does |
|---|---|
| **Password** | Set one (at least 6 characters), change it (needs the current one) or remove it. Changing it signs out every other browser and connection; this browser stays in. |
| **Sign out** | Ends the session in this browser. |

- Browsers stay signed in for 30 days (an HttpOnly cookie).
- Scripts send the password with HTTP Basic authentication, any user name:
  `curl -u :PASSWORD http://box:8080/api/status`.
- After five wrong passwords within a minute, that address has to wait a
  minute.
- Forgotten it? On the box: `sudo -u kestrel python3 -m kestrel_ui --clear-password`
  (or `--set-password` to set a new one). The running UI picks it up straight
  away.
- The password is stored as a scrypt hash in `/var/lib/kestrel/auth.json`,
  readable only by the `kestrel` user.

The box speaks plain HTTP, which is not encrypted, so the password crosses the
network as typed. Keep the box on your home network; to reach it from outside,
use a VPN (WireGuard, Tailscale) rather than opening a port on your router.

## Logs

The last lines of the engine and of the web UI server, newest first, every
2 seconds (switch **Live** off to read without the list moving). **Show**
picks the lowest level (All includes debug lines; **Problems** = warnings
and errors), **From** the program, **Containing** filters by text. **Log
level** sets what the engine logs, at once. **Download for a bug report**
saves both logs and the engine status as a text file. **Debug turns off
after** puts debug logging back to info after that many hours (default 24).
**Daily log files**: each day's log is written to a file and, after midnight,
moved to the folder you set (e.g. a NAS share mounted on the box: **Test**
checks that Kestrel can write there) or deleted when no folder is set; **Keep
there for** removes Kestrel's older files from that folder. The full history
stays in the journal on the box (`docs/debugging.md`, "Logs").

## Debug

![Debug tab](img/ui/tab-debug.png)

For finding out where something goes wrong. More in `docs/debugging.md`.

| Section | What it does |
|---|---|
| **Load** | Kestrel's three deadlines and how busy the box is. **GPU per refresh**: Kestrel's GPU work for one picture against one refresh (16.7 ms at 60 Hz). **Motion per film frame**: motion estimation (RIFE or the CPU estimator) for one pair against one film frame (41.7 ms at 23.976); it runs outside the GPU timer, so it is shown on its own. **Render step (CPU)**: the present thread's time per picture against one refresh. Then the box: CPU (all cores), the engine's CPU (100 % = one core) and memory, its busiest threads, and the GPU (busy, video decoder, memory, temperature, clock, power, and whether it is slowed down by heat or power) from `nvidia-smi`, or from sysfs on AMD. Amber from 80 %, red over 100 %. The header shows a short version (CPU, GPU, temperature) on every page, coloured by the worst of these. |
| **Bypass a stage** | Switch off tone mapping, interpolation, geometry / NLS or the 3D LUT without losing their settings. Turn the switch off to bring the stage back. Bypasses are not saved. |
| **Freeze & step** | Freeze holds the current frame on the screen; Step advances one frame while frozen. |
| **Frame trace** | Writes one line of JSON per output frame (which source frames, interpolation position, whether motion was used, peak, fitted peak, stage timings) to the path on the box. Stop ends it. |
| **Save a frame (PFM)** | Saves the next frame at one stage as a floating-point image in `/tmp` on the box: **working** (decoded, in BT.2020 / PQ), **flow** (motion vectors), **synth** (an interpolated frame), **final** (what is sent to the display, only for outputs that can be read back). |
| **Timings** | Milliseconds per frame for each stage. On real hardware the per-frame total must stay under one refresh (8.3 ms at 120 Hz). |

---

## On-screen menu

![The on-screen menu](img/ui/osd-main.png)

While a film plays, press **Menu** on the remote (or **M** on a keyboard) to
open a menu on the picture itself, so the everyday adjustments need no phone.
It is drawn on top of everything, inside the visible screen (above a mask and
never warped by geometry correction), at about 100 nits, and closes by itself
after 30 seconds without a key.

| Key | In the menu |
|---|---|
| ↑ ↓ | Choose a line |
| OK | Open a page, switch something on or off |
| ← → | Change the value (step by step; choices go round) |
| Back | Up one page; on the first page, close |
| Menu | Close |
| Info (or **I**) | Open the Information page straight away |

Changes apply at once, like in the web UI, and are kept after a restart only
when you press Save there.

| Page | What is on it |
|---|---|
| Picture | Tone mapping on/off, curve, brightness (0.1 stop steps), contrast recovery, display peak (5 nits), 3D LUT on/off |
| Picture shape | Fit, screen shape (1.78, 1.85, 1.90, 2.00, 2.20, 2.35, 2.37, 2.39, 2.40), vertical position, black-bar detection, keeping subtitles in view, NLS strength, NLS squeeze, NLS crop |
| Motion | Interpolation on/off, method, smoothness, game mode |
| Subtitles and audio | Subtitle track (round through Off), audio track, which subtitles to show, size, brightness, lip sync (10 ms steps) |
| Geometry | Correction on/off, alignment pattern |
| Information | Source and output format, frame peak and fitted peak, shape, interpolated / late / dropped frames, clock and game mode. Updates twice a second. |

![Picture page](img/ui/osd-picture.png)
![Information page](img/ui/osd-info.png)

The full settings (geometry points, projector, calibration and so on) stay in
the web UI.

**Remotes.** Kestrel's window takes key presses: a keyboard, or a TV remote
through HDMI-CEC with a CEC-to-keyboard bridge. The direct display output has
no keyboard input of its own; use the web UI's **Remote** (on the Input tab),
or send keys over the API (`POST /api/key/<name>`) from a CEC bridge or home
automation.

![Remote in the web UI](img/ui/tab-input.png)

## Remote and keyboard

These work on Kestrel's own output window (keyboard, or a remote through HDMI
CEC that sends key presses). With the [on-screen menu](#on-screen-menu) open,
the arrows, OK and Back work the menu instead.

| Key | Action |
|---|---|
| M, Menu | Open / close the on-screen menu |
| I, Info | Information page |
| Space, P, Play/Pause, OK / Enter | Pause / play |
| → / Forward | Forward 10 s |
| ← / Rewind | Back 10 s |
| ↑, Page Up, Next | Forward 60 s |
| ↓, Page Down, Previous | Back 60 s |
| Back, Esc, Backspace, X, Q, Stop | Stop. If an alignment pattern is showing, the first press clears it instead. |
| S, T, Subtitle | Next subtitle track (round through Off) |
| A, Audio track | Next audio track (restarts from the same point) |

## REST API

The web page uses a small JSON API that you can call yourself, for example
from home automation. Every response is JSON; errors come back as
`{"error": "..."}` with status 400 (bad request), 404, or 503 (engine not
answering).

When a password is set (Security tab), every call except `/api/auth*` needs
the session cookie or HTTP Basic authentication (`curl -u :PASSWORD`);
without it the answer is 401 `{"error": "sign in needed", "auth": true}`, and
429 while an address is waiting after too many wrong passwords.

| Method and path | Does |
|---|---|
| `GET /api/status` | Live state: source, output, counters, tone, aspect, clock, timings, bypasses, histogram |
| `GET /api/scopes` | Tone curve, waveform and the preview image (a JPEG data URL, or PNG when Pillow isn't installed). Query: `preview=<width>` (64–1280, default 320), `waveform=max\|luma\|rgb\|parade`, `scale=source\|display`, `colour=1`. The waveform comes as base64 bytes: one trace (max, luma) or three (R, G, B) of `columns × levels` densities, bottom level first, plus per-column `clipped` and `black` counts and `top_nits` |
| `GET /api/settings` | All current settings |
| `POST /api/settings` | Change settings: body is a partial settings object, merged in. Returns the full settings as applied |
| `GET /api/schema` | Type, range or choices of every setting (the page builds its controls from this) |
| `POST /api/save` | Keep the current settings after a restart |
| `POST /api/revert` | Back to the saved settings |
| `GET /api/layers` | `{"unsaved": bool, "base": bool, "base_differs": [setting paths]}` |
| `POST /api/base` | Keep the current settings as the base |
| `POST /api/base/restore` | Make the base settings active (Save keeps them) |
| `DELETE /api/base` | Forget the base |
| `GET /api/backups` | List backups, newest first |
| `POST /api/backups` | Back up now |
| `GET /api/backups/<name>` | Download one (JSON) |
| `POST /api/backups/import` | Upload one (the JSON as the body) |
| `POST /api/backups/<name>/restore` | Restore one (base and profiles back, settings made active) |
| `DELETE /api/backups/<name>` | Delete one |
| `GET /api/profiles` | List profile names |
| `POST /api/profiles/<name>` | Save the current settings as a profile |
| `POST /api/profiles/<name>/load` | Load a profile |
| `DELETE /api/profiles/<name>` | Delete a profile |
| `POST /api/debug/<cmd>` | `bypass`, `trace`, `tap`, `freeze` or `step`; body holds the arguments as in `docs/debugging.md` |
| `POST /api/projector` | `{"memory": n}` recalls lens memory n now (1–10); `{"picture_mode": "0C"}` switches the picture mode now; `{"memory": 0}` only reports the last result |
| `GET /api/room` | Room control: configuration (`automation`, `triggers`), current events (`state`), last result of each trigger, automation server state |
| `POST /api/room` | Replace the room configuration (checked; see docs/automation.md) |
| `POST /api/room/test/<n>` | Send trigger n now (counting from 0) |
| `GET /api/logs` | Recent log lines of both programs: `?engine_after=SEQ&ui_after=SEQ` returns only newer ones; each line has `seq`, `time` (Unix seconds), `level`, `module`, `message` |
| `GET /api/logs/download` | Both logs and the engine status as a text file, for a bug report |
| `GET /api/logs/files` | Daily log files: configuration (`folder`, `keep_days`, `compress`), today's size, files waiting, last move |
| `POST /api/logs/files` | Set that configuration (the folder is checked by writing to it) |
| `POST /api/logs/files/test` | `{"folder": "/mnt/nas/kestrel-logs"}` → `{"error": ""}` or why Kestrel can't write there |
| `POST /api/logs/files/move` | Move (or delete) finished days now |
| `GET /api/luts` | Calibration LUTs on the box: name, path, points, size |
| `POST /api/luts/<name>` | Upload a `.cube` (the file is the request body, up to 64 MB) |
| `DELETE /api/luts/<name>` | Delete a LUT |
| `GET /api/auth` | `{"required": bool, "signed_in": bool}` |
| `POST /api/auth/login` | `{"password": "..."}`; sets the session cookie |
| `POST /api/auth/logout` | Ends this session |
| `POST /api/auth/password` | `{"current": "...", "new": "..."}`; an empty `new` removes the password. Signs out everyone else |
| `POST /api/seek` | `{"to": seconds}` jumps to that point of the film playing; `{"by": seconds}` jumps from where it is (negative goes back). Returns `{"to": seconds}` |
| `POST /api/pause` | `{"on": true}` pauses, `{"on": false}` plays, `{}` toggles. Returns `{"paused": bool}` |
| `GET /api/load` | How busy the box is, sampled once a second: `cpu` (% of all cores), `cpus`, `memory` {used_mb, total_mb}, `engine` {cpu (100 = one core), rss_mb, threads [{name, cpu}]}, `gpu` {name, busy, decoder, mem_used_mb, mem_total_mb, temp_c, clock_mhz, clock_max_mhz, power_w, slowed}. Fields the hardware doesn't report are left out |
| `GET /api/remote-debug` | What Claude's debugging tools on the box may do (`access`: `off`, `read` or `control`; `source`, `until`, `until_restart`, `locked` when the admin file sets it) and their recent control commands (`commands`, newest first). See docs/debugging.md |
| `POST /api/remote-debug` | `{"access": "off"}` or `"read"`; `{"access": "control", "for": "1h" \| "4h" \| "restart"}` (needs a password set). 409 while `/etc/kestrel/remote-debug.json` sets it |
| `POST /api/key/<name>` | A remote key: `menu`, `info`, `up`, `down`, `left`, `right`, `ok`, `back` (the on-screen menu, or playback when it is closed) |

`GET /api/status` also reports `tracks` (the film's audio and subtitle tracks
with `id`, `lang`, `codec`, `forced`, `sdh`, `external`, `channels`, and the
current ones), `game_mode` (true while it is in effect), `menu_open`,
`calibration` (generator state, connection, patches received, last patch) and
`projector` (last memory recalled and the last error).

Examples:

```sh
B=http://box:8080/api

# Brighter tone mapping and a scope screen
curl -s -X POST $B/settings -H 'Content-Type: application/json' \
     -d '{"tonemap":{"brightness":0.5},"aspect":{"screen_aspect":2.4,"mode":"fill_height"}}'

# Show the grid pattern, then clear it
curl -s -X POST $B/settings -d '{"geometry":{"pattern":"grid"}}' >/dev/null
curl -s -X POST $B/settings -d '{"geometry":{"pattern":"off"}}' >/dev/null

# Switch to a profile when the room lights go on
curl -s -X POST $B/profiles/Daytime/load >/dev/null

# Subtitles off for this film; prefer Japanese audio from now on
curl -s -X POST $B/settings -d '{"subtitles":{"track":-2}}' >/dev/null
curl -s -X POST $B/settings -d '{"audio":{"languages":"ja, en"}}' >/dev/null

# Recall lens memory 2 (scope)
curl -s -X POST $B/projector -d '{"memory":2}'
```

### Geometry settings in JSON

```json
"geometry": {
  "enabled": true,
  "points": [[0.01, 0.0], [0, 0], [-0.01, 0.0], [0, 0], [0, 0], [0, 0], [0, 0], [0, 0]],
  "barrel": 0.0, "barrel_k2": 0.0, "lens_center_y": 0.0,
  "curve_edge_height": 0.0, "curve_smile": 0.0,
  "grid_cols": 5, "grid_rows": 5,
  "grid": [[[0, 0], [0, 0], [0, 0], [0, 0], [0, 0]], "... 5 rows of 5 [dx, dy] pairs ..."],
  "red_x": 0.0, "red_y": 0.0, "blue_x": 0.0, "blue_y": 0.0,
  "pattern": "off", "pattern_focus": -1
}
```

- `points`: keystone offsets `[dx, dy]` as fractions of the output width and
  height, in the order top-left, top, top-right, right, bottom-right, bottom,
  bottom-left, left. Each between −0.25 and 0.25.
- `grid`: rows of `[dx, dy]` (fractions, −0.1 to 0.1), `grid_rows` rows of
  `grid_cols` points, top row first. `grid_cols` / `grid_rows` are 0 (off) or 3
  to 17. Send only new `grid_cols` / `grid_rows` and the engine resamples the
  existing grid to the new size.
- `red_*`, `blue_*`: output pixels, −4 to 4.
- `pattern`: `off`, `grid`, `points` or `convergence`. `pattern_focus`: the
  highlighted point, 0–7 for keystone points, 100 + *k* for grid point *k*
  (row × columns + column), −1 for none.
- A positive `dx` / `dy` moves that part of the picture right / down on the
  screen.

## Troubleshooting

| Symptom | Likely cause |
|---|---|
| Red dot, controls missing | The engine isn't running or the UI uses the wrong socket. `systemctl status kestreld`, and check `--socket`. |
| A control shows "–" | The engine doesn't offer that setting (an older engine with a newer UI). Update both together with `scripts/install.sh`. |
| Changes are gone after a restart | Press **Save** after adjusting. |
| A grid stays over the film | An alignment pattern was left on: Geometry → Pattern **Off**, or press Back / Stop on the remote. |
| Picture soft after geometry correction | Large corrections resample a lot. Correct optically first (lens shift, zoom, placement) and keep digital corrections small. |
| Geometry looks fine in the UI preview but wrong on the screen | The preview shows the picture before geometry correction. Judge geometry on the screen with a pattern. |
| Something misbehaves and you don't know why | Set-up → Logs, **Show: Problems**. Set Log level to debug while you repeat it, then download the log for a bug report. |
| Late or dropped counts rising | The GPU can't keep up: lower Motion → Estimation width or Output rate, or check Debug → Timings for the slow stage. |
| Flickering blocks in bright areas | Contrast recovery; set it to 0 to confirm (see `docs/debugging.md`). |
| No subtitles | Subtitles → Show subtitles may be "auto" with audio in your language (only forced ones then); pick the track by hand to check. Text subtitles need the engine built with libass, and a font on the box (`fonts-dejavu-core` is enough). |
| Subtitle file not found | It must sit in the film's folder and start with the film's file name: `Film.mkv` → `Film.en.srt`. |
| Pattern generator stays "Connecting…" | Start the software's Resolve pattern generator first, check the IP address, and allow incoming TCP 20002 in that computer's firewall. |
| Measured levels look shifted | Set the software to full-range (PC level) patches; Kestrel converts to the output's levels itself. |
| Menu doesn't appear | It shows only while a film plays. With the direct display output, use the web UI's Remote (Input tab) or the API: that output has no keyboard. |
| Lens doesn't move | Projector tab → press a test button and read the line under it. Network control must be on in the projector's menu; JVC accepts one controller at a time. In "film" mode the lens never moves back to a narrower memory during a film, by design. |
