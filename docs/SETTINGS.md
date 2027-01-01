# Settings

There are two settings files, read by different code:

| file | read by | holds |
|---|---|---|
| `nxrt.ini` | the runtime (`third_party/fefw-recomp/runtime/src/**`) | rendering, upscaler, media, memory, filesystem paths |
| `controls.ini` | the play layer (`src/gfx/play/**`) | the F1 settings page: window, resolution, audio, HDR, input |

`nxrt.ini` sits in the install folder. It is rendered by setup from `config/nxrt.ini.in`; the launcher edits values and
leaves other lines alone. An `NXRT_*` environment variable wins over the file. Every key is documented in
`third_party/fefw-recomp/runtime/docs/CONFIG.md`, and `config/keys.tsv` is the key table.

`controls.ini` is written by the F1 page and read back at start. The repository root holds a development copy.

## In game

| key | action |
|---|---|
| `F1` | settings overlay |
| `F10` | FPS counter on/off |

Default controls (`controls.ini`, `[bindings.all]`):

| action | keyboard / mouse | gamepad |
|---|---|---|
| A (confirm) | left mouse, `E`, `Enter` | A |
| B (back) | `Space`, `Esc` | B |
| Plus | `Tab` | Plus |
| Move | `WASD` / arrow keys | left stick |
| Camera | `IJKL` | right stick |

## Keys you are most likely to touch

| setting | where | meaning |
|---|---|---|
| `[xc3] fps` | `nxrt.ini` | frame rate: `display` (default) matches your display, a number from `30` up (e.g. `72`, `144`, `165`) sets the rate, `unlimited` has no limit, `0` is 30 fps; `[display] fps_limit` in `controls.ini` still applies, the lower one wins |
| `[xc3] cutscene_fps` | `nxrt.ini` | frame rate of cutscenes and films when the game runs above 60 fps: `60` (default), `0` for the same rate as the game |
| `[xc3] panini` | `nxrt.ini` | on screens wider than 16:9: `0` to `1`, how much the stretched left and right edges of the 3D picture are bent back (default `0.75`; `0.3` leaves as much stretch as the edges have at 16:9); a higher value costs a little detail in the middle and some graphics card time, `0` turns it off; it stays off with `[dlss] frame_gen` |
| `[xc3] camera_lower` | `nxrt.ini` | `0` to `20`: how much lower the camera of the field and of fights looks, in percent of the picture's height (default `6` on screens wider than 16:9, else `0`); a higher value shows more of the ground in front of the character |
| `[gfx] present_mode` | `nxrt.ini` | `fifo` (default), `fifo_relaxed` for VRR |
| `[dlss] upscaler` | `nxrt.ini` | `taau` (default), `fsr3`, `dlss` (with `render_quality = native` this is DLAA) or `bilinear` (no anti-aliasing) |
| `[upscale] render_quality` | `nxrt.ini` | internal resolution: `native`, `quality`, ... (the F1 page writes it) |
| `[upscale] fsr_dll`, `dlss_dll` | `nxrt.ini` | where the FSR 3 / Streamline DLLs are, if not in `upscalers\` |
| `[dlss] frame_gen` | `nxrt.ini` | `0` (default), `dlss`, `fsr3` or `framewarp` (NVIDIA Reflex 2 Frame Warp, with `dlss` upscaling) |
| `[latency] mode` | `nxrt.ini` | `off` (default), `on` or `boost`: NVIDIA Reflex or AMD Anti-Lag 2; `framewarp` turns it on by itself, `[dlss] frame_gen = dlss` keeps it off |
| `[hdr] mode` | `controls.ini` | HDR output: `auto` (default, on when Windows has HDR on), `on` or `off`; set from F1 |
| `[hdr] paper_white_nits`, `peak_nits` | `controls.ini` | brightness of normal white (`0` = 203) and of the brightest highlights (`0` = what the display reports) |
| `[display] window_mode`, `width`, `height` | `controls.ini` | window |

Settings that exist in both files are noted in the file itself; where they disagree, the `nxrt.ini` value wins and
the F1 page will not stick, so leave those lines commented out unless you mean to pin them.

## Graphics Options

If you want to change the game's look beyond the console's, set these `[xc3]` keys in `nxrt.ini` (the launcher's
Graphics options section writes them). Each default is the console's look, and the game reads them at start:

| key | default | what it does |
|---|---|---|
| `motion_blur` | `1` | `0` removes the blur of fast camera turns |
| `depth_of_field` | `1` | `0` keeps the background sharp |
| `sharp_depth_of_field` | `0` | `1` narrows the depth of field blur |
| `sharpening` | `1` | `0` to `2`: strength of the game's own sharpening of the 3D picture (`0` turns it off) |
| `screen_effects` | `1` | `0` removes the screen effects of cutscenes and events, chromatic aberration among them |
| `max_lod` | `0` | `1` keeps models and terrain at their detailed versions farther away |
| `better_shadows` | `0` | `1` tightens the shadow filter and the cascades near the camera |
| `shadow_resolution` | `1` | `2` or `4`: shadow maps that many times larger (x4 needs about 2 GB of video memory) |
| `shadow_distance` | `1` | `1` to `4`: how far shadows reach |
| `draw_distance` | `1` | `0.5` to `10`: how far terrain, props and buildings are drawn |
| `enemy_distance` | `1` | `0.5` to `3`: how far enemies and people appear (above `1`, more can be out at once) |
| `grass_distance` | `1` | `0.5` to `10`: how far grass reaches |
| `grass_density` | `1` | `1` to `10`, recommended: `3`: how many blades of grass stand near the camera for each one the console draws |

The game always has room for the larger distances: its spawner table, physics contact pool, two heaps, GPU
instance buffers and grass arena are larger than the console's, as in the pull request.

Two more picture options live elsewhere: `[dlss] upscaler = cmaa2` anti-aliases each frame without a history
(no ghosting), and `[display] deband` in `controls.ini` (on by default) hides the colour bands in dark skies and
fog in SDR. These options are ported from jmars125's xc3-recomp pull request 151.

## Adding a setting

1. **Default**: the field and its factory value in `play_types.h` (`Settings` and the section struct).
2. **Parse**: one branch in `apply_fixed()` in `play_config.cpp`.
3. **Save**: one `kv("name", ...)` in the same file's writer.
4. **Card**: one `card_toggle` / `card_choice` / `card_slider_*` in `play_ui.cpp`. Live settings call `set_*_live(host, ...)`;
   the rest wait for **Apply & Save**.

A parsed key that is never written (or the reverse) makes the menu silently forget the value, so do both.
If a change alters a default that existing files already hold, add an entry to `kRuntimeFactoryChanges` and bump
`kRuntimeFactoryRev` in `play_config.cpp` instead of changing the constant: an old `controls.ini` then moves once and
a value the player picked stays.

If the runtime needs to see the setting too, it belongs in `nxrt.ini`: add a row to `config/keys.tsv` and document it in
`CONFIG.md`.

## When the page misbehaves

- **A setting does not stick**: check that the card calls `apply` / `set_*_live`, and that the key is both parsed and
  written.
- **The menu renders but the picture does not change**: the setting may apply only at the next start (the game builds
  its render targets once); then check the log for the value the runtime reports.
- **The overlay is missing**: the game still runs. Edit the two files by hand.
