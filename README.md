# usb-viewer

usb-viewer is a USB topology and descriptor inspector. Device enumeration comes
from libusb, and the whole interface is drawn by [CUI](https://github.com/yappologistic/CUI),
an immediate-mode UI library in C, so the UI is one plain C program.

![](./assets/app_view.png)

The window shows the bus/hub/device tree on the left and the selected device's
descriptors, interfaces, endpoints and a JSON report on the right. The UI
speaks English and Chinese, follows the system language on first start, and has
light and dark themes.

## Layout

| Path | Contents |
| --- | --- |
| `src/main.c` | The CUI interface: topology tree, descriptor tree, detail panes, JSON view, theme and language handling. |
| `src/usb_model.c`, `src/usb_model.h` | libusb enumeration, hotplug-stable device identities, BOS/hub parsing and JSON reports. |
| `src/usb_ids.c`, `src/usb_ids.h` | usb.ids vendor and product names, with a small built-in table as fallback. |
| `third_party/cui` | CUI v1.5.0 as a git submodule; xmake compiles it as the static `cui` target. |
| `assets/usb-viewer.ico`, `usb-viewer.rc` | Windows window icon. |
| `xmake.lua` | The build script for CUI and the app. |

## Building

You need [xmake](https://xmake.io) and a C11 compiler (MSVC, GCC/Clang or
MinGW). libusb 1.0.30 is fetched by xmake from xmake-repo and linked
statically.

Clone with the submodule, or initialize it in an existing checkout:

```sh
git submodule update --init --recursive
```

Then build:

```sh
xmake
```

The release binary is written under `build/`, for example
`build/windows/x64/release/usb-viewer.exe` on Windows. A debug build is:

```sh
xmake f -m debug
xmake
```

Release builds are packed with UPX when it is on `PATH`; without it the build
just skips the compression step.

