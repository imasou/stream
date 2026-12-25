# Installing stream

## Dependencies

- C17 compiler, GNU Make, pkg-config
- libxcb with: composite, damage, xfixes, render, render-util, shape, dri3, present,
  randr
- Vulkan loader and headers
- `glslc` only if you change the shaders (`make shaders`)

| Distribution | Command |
|--------------|---------|
| Arch Linux | `sudo pacman -S base-devel libxcb xcb-util-renderutil vulkan-icd-loader vulkan-headers` |
| Debian/Ubuntu | `sudo apt install build-essential pkg-config libxcb1-dev libxcb-composite0-dev libxcb-damage0-dev libxcb-xfixes0-dev libxcb-render0-dev libxcb-render-util0-dev libxcb-shape0-dev libxcb-dri3-dev libxcb-present-dev libxcb-randr0-dev libvulkan-dev` |
| Fedora | `sudo dnf install gcc make pkgconf libxcb-devel xcb-util-renderutil-devel vulkan-loader-devel` |

## Build and install

```sh
make
sudo make install                 # /usr/local/bin/stream
make PREFIX=/usr install          # elsewhere
```

The X server needs the Composite, DAMAGE, XFIXES and RENDER extensions
(standard on Xlibre and X.Org). The Vulkan backend additionally needs DRI3
1.2 and a driver with `VK_EXT_external_memory_dma_buf` and
`VK_EXT_image_drm_format_modifier`.

## GNU Guix

The [guix-channel](https://github.com/imasou/guix-channel) repository has a
`stream` package and describes how to use it. To build a checkout instead, run
`guix shell -D stream -- make CC=gcc`.
