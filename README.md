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
  stacking, damage); no WM cooperation required. Shaped windows are drawn
  inside their outline (XRender only; the Vulkan backend draws them as
  rectangles).
- **Damage-driven and event-driven** — sleeps in `poll()` until something
  changes, then repaints only the damaged region. No busy loop, no fixed
  frame timer.
- **Two backends**
  - `vulkan` (default): window pixmaps are shared with the GPU through
    DRI3/dma-buf and copied on the GPU when they change; pixels never pass
    through the CPU. Wallpaper supported.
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
  (see below), or until a resized window first draws again, stream keeps
  showing the previous frame (bounded by `--hold-ms`), so tiling changes
  normally appear as one clean frame.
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
| `--version` | print version |

For debugging, `STREAM_VK_VALIDATION=1` enables the Khronos validation layer
and `STREAM_VK_FORCE_COPY=1` disables direct import of window buffers.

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
| 3 | Hardware validation | Planned |
| 4 | Lower latency and GPU cost | Planned |

### 1. Stable Vulkan backend on NVIDIA

Earlier bare-metal sessions hit GPU memory faults (Xid 13) that froze the
screen, and the bar was drawn more than once. One short session has since run
without faults. The cause is not confirmed; importing X's buffers directly is
the main suspect.

- [x] Synchronise with the X driver through dma-buf sync files
- [x] Restart with XRender when the GPU stops responding (simulated only)
- [ ] Compare direct import with the copy path (`STREAM_VK_FORCE_COPY=1`)
- [ ] Fix direct import, or use the copy path by default on NVIDIA
- [ ] Find and fix the duplicated bar

**Exit criteria:** repeated long sessions with WebGL, games and window resizing
show no GPU faults, freezes or duplicated windows.

### 2. Tear-free XRender on NVIDIA

Frames are copied to the screen through the Present extension, and still tear
on NVIDIA.

- [ ] Test the driver's `ForceFullCompositionPipeline` option as a workaround
- [ ] Investigate page flipping instead of copying

**Exit criteria:** no visible tearing with XRender, or the workaround is
documented.

### 3. Hardware validation

- [ ] Fullscreen games bypass compositing (`_NET_WM_BYPASS_COMPOSITOR`)
- [ ] Several physical monitors, including mixed refresh rates
- [ ] AMD and Intel GPUs

**Exit criteria:** each configuration is tested and its limitations documented.

### 4. Lower latency and GPU cost

- [ ] Wait for Vulkan presentation without blocking the event loop
- [ ] Replace the copy path's X round trip with explicit GPU sync
- [ ] Redraw only damaged areas in the Vulkan backend
- [ ] Skip windows hidden behind opaque ones
- [ ] Vsync per monitor instead of following a single one

**Exit criteria:** each change shows a measured improvement and no regressions
in the test suite.

## License

GPLv3+. See [LICENSE](LICENSE).
