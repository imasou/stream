# stream

**stream** is a lightweight compositor for X11 / [Xlibre](https://github.com/X11Libre/xserver).
It follows the [River](https://isaacfreund.com/blog/river-window-management/)
split: the compositor renders, a separate window manager decides policy.
stream works with any WM or desktop; [glasses](../../../glasses) is the WM built
alongside it.

> **Status:** early development. The Vulkan backend has crashed the GPU on
> NVIDIA hardware (see [Roadmap](#roadmap)); use `--backend=xrender` there if
> you need stability. AMD and Intel are untested.

## Features

- **Works with any WM** — tracks the real X window tree (map, configure,
  stacking, damage); no WM cooperation required.
- **Damage-driven and event-driven** — sleeps in `poll()` until something
  changes, then repaints only the damaged region. No busy loop, no fixed
  frame timer.
- **Two backends**
  - `vulkan` (default): window pixmaps are shared with the GPU through
    DRI3/dma-buf and copied on the GPU when they change; pixels never pass
    through the CPU. With NVIDIA's proprietary driver, X copies windows into
    stream's own buffers instead of sharing them directly. Wallpaper supported.
    FIFO (vsync) or immediate (`--no-vsync`) presentation.
  - `xrender`: fully server-side, clipped to damage. Used automatically
    when Vulkan/DRI3 is unavailable. Vsync through the Present extension
    (copies only the damaged area at vblank).
- **Vsync by default** — tear-free (except XRender on NVIDIA, see
  [Roadmap](#roadmap)), and compositing is capped at the
  refresh rate even when clients draw faster. `--no-vsync` for minimum latency.
- **Fullscreen unredirect** — an opaque window covering the screen, or a
  window covering a monitor that sets `_NET_WM_BYPASS_COMPOSITOR` (games), is
  scanned out directly: zero compositing cost. Works per monitor (RandR 1.5).
- **Frame-perfect layout changes** — while a WM marks a layout transaction
  (see below), or while a resized window hasn't redrawn yet, stream keeps
  showing the previous frame (bounded by `--hold-ms`), so tiling changes
  appear as one clean frame.
- Input-transparent overlay, wallpaper (`_XROOTPMAP_ID`) support,
  `_NET_WM_CM_Sn` ownership (refuses to start if another compositor runs).

## Build & run

See [INSTALL.md](INSTALL.md) for dependencies.

```sh
make
./stream                    # Vulkan, falls back to XRender if unavailable
./stream --backend=xrender
./stream --help
```

| Option | Meaning |
|--------|---------|
| `--backend=vulkan\|xrender` | renderer (also `STREAM_BACKEND=xrender`) |
| `--no-vsync` | present immediately (lowest latency, may tear) |
| `--no-unredirect` | always composite, even fullscreen windows |
| `--hold-ms=N` | max time to hold a frame for a transaction (default 50) |
| `--background=RRGGBB` | colour when no wallpaper is set (default `202020`) |
| `-v` | debug logging |

For debugging, `STREAM_VK_VALIDATION=1` enables the Khronos validation layer
and `STREAM_VK_FORCE_COPY` overrides how windows reach the GPU: `1` never
reads X's buffers directly (the default with NVIDIA's proprietary driver), `0`
reads them directly where possible (the default elsewhere).

In a session script, start stream before (or after) the WM — order does not
matter:

```sh
export XDG_CURRENT_DESKTOP=stream   # fetch tools then report "Desktop Environment: stream"
stream &
exec glasses
```

## Protocol for window managers (optional)

| Property (on root) | Type | Meaning |
|--------------------|------|---------|
| `_STREAM_WM_TRANSACTION` | CARDINAL | WM sets `1` before a batch of configure/map requests and `0` after. stream holds output until the batch is complete and resized windows have redrawn (or `--hold-ms` expires). |

That's all: geometry, stacking and visibility come from the X server itself.
A WM that never sets the property still gets correct compositing.

## Layout

| File | Purpose |
|------|---------|
| `src/compositor.{h,c}` | core: window tracking, damage, hold logic, unredirect, main loop |
| `src/render_xrender.c` | XRender backend |
| `src/render_vulkan.c` | Vulkan backend (DRI3 import + copy path) |
| `src/shaders/quad.{vert,frag}` | GLSL sources; `make shaders` regenerates `src/shaders.h` |
| `src/main.c` | options, signals |

## Roadmap

Milestones are in priority order. Each one is complete when its exit criteria
are met on real hardware, not only in the headless test suite.

| # | Milestone | Status |
|---|-----------|--------|
| 1 | Stable Vulkan backend on NVIDIA | In progress |
| 2 | Tear-free XRender on NVIDIA | Planned |
| 3 | Lower GPU cost | Planned |
| 4 | Optional effects | Planned |
| 5 | Hardware validation | Planned |
| 6 | Guix package | Planned |

### 1. Stable Vulkan backend on NVIDIA

Earlier bare-metal sessions hit GPU memory faults (Xid 13) that froze the
screen, and the bar was drawn more than once. Later short sessions ran without
faults but stalled for about two refreshes per frame. The cause of the faults
is not confirmed; importing X's buffers directly is the main suspect.

- [x] Synchronise with the X driver through dma-buf sync files
- [x] Restart with XRender when the GPU stops responding (simulated only)
- [x] Use the copy path by default with NVIDIA's proprietary driver
- [x] Wait for the GPU and for presentation without blocking the event loop
- [ ] Confirm both on NVIDIA hardware
- [ ] Find and fix the duplicated bar
- [ ] Synchronise with X through explicit fences, then re-evaluate direct import

**Exit criteria:** repeated long sessions with WebGL, games and window resizing
show no GPU faults, freezes, stalls or duplicated windows.

### 2. Tear-free XRender on NVIDIA

Frames are copied to the screen through the Present extension, and still tear
on NVIDIA.

- [ ] Test the driver's `ForceFullCompositionPipeline` option as a workaround
- [ ] Investigate page flipping instead of copying

**Exit criteria:** no visible tearing with XRender, or the workaround is
documented.

### 3. Lower GPU cost

- [ ] Redraw only damaged areas in the Vulkan backend
- [ ] Skip windows hidden behind opaque ones
- [ ] Replace the copy path's X round trip with explicit GPU sync

**Exit criteria:** each change shows a measured improvement and no regressions
in the test suite.

### 4. Optional effects

Off by default and controlled by window properties, so any window manager or
script can use them.

- [ ] Opacity (`_NET_WM_WINDOW_OPACITY`) and rounded corners
- [ ] Shadows, dimming and a custom shader option
- [ ] Animated layout changes, opening and closing
- [ ] Background blur (Vulkan only)

**Exit criteria:** each effect is documented, and costs nothing when unused.

### 5. Hardware validation

- [ ] Fullscreen games bypass compositing (`_NET_WM_BYPASS_COMPOSITOR`)
- [ ] Several physical monitors, including mixed refresh rates
- [ ] Vsync per monitor instead of following a single one
- [ ] AMD and Intel GPUs

**Exit criteria:** each configuration is tested and its limitations documented.

### 6. Guix package

- [ ] `guix.scm` that builds the shaders from source
- [ ] Tagged releases

**Exit criteria:** `guix build -f guix.scm` succeeds from a clean checkout.

## License

GPLv3+. See [LICENSE](LICENSE).
