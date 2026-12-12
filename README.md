# HyperLED-bridge

Zero-copy PipeWire, DRM/KMS, X11, and Wayland Portal screen-capture daemon streaming downscaled RGB24 frames over UNIX domain sockets or TCP/IP FlatBuffers to [HyperHDR](https://github.com/awawa-dev/HyperHDR) / Hyperion.

Part of the [**HyperLED**](https://github.com/wholee/HyperLED) project—usable both embedded inside HyperLED and standalone on any Linux desktop, SteamOS handheld/console, HTPC, or Batocera appliance.

## Highlights

- **Multi-Backend Capture Cascade:**
  1. **Gamescope PipeWire (`CAPTURE_GAMESCOPE`):** Zero-copy DMA-BUF capture with `SPA_FORMAT_VIDEO_gamescope_focus_appid` overlay exclusion and XWayland HDR atom detection.
  2. **Silent DRM/KMS (`CAPTURE_KMS`):** Direct `drmModeGetFB2` → PRIME DMA-BUF → EGL scanout capture across multi-GPU setups with hardware plane rotation/reflection, CRTC viewport cropping, and live `MONITOR`/`MONITORS` IPC switching.
  3. **X11 MIT-SHM (`CAPTURE_X11`):** Low-overhead Xorg root-window fallback.
  4. **Wayland ScreenCast Portal (`CAPTURE_PORTAL`):** `org.freedesktop.portal.ScreenCast` via `sd-bus` with persisted restore tokens.
- **10-bit HDR Signaling & GLES2 Tone-Mapping:** Detects 10-bit PQ (`SMPTE2084`) and HLG signals from PipeWire `colorTransfer` and DRM `HDR_OUTPUT_METADATA`, supporting both `passthrough` signaling (for HyperHDR's 3D LUT) and on-GPU GLES2 BT.2020 PQ/HLG → sRGB tone-mapping.
- **Universal Binary Baseline (`glibc 2.36`):** Release binaries are built in Debian 12 (`bookworm`) for broad compatibility across SteamOS, Arch/CachyOS, Fedora/Bazzite, Ubuntu 22.04+/24.04+, Debian 12+, and Batocera v37–v43+.
- **Three Native Binaries:**
  - `hyperled-bridge-linux-<arch>` — Full capture daemon (PipeWire + DRM/KMS + X11 + Wayland Portal).
  - `hyperled-bridge-kms-linux-<arch>` — Minimal KMS-only build linking only `libdrm`, `libEGL`, and `libGLESv2` (no `libpipewire`, `libsystemd`, or `libX11` dependencies).
  - `hyperled-tray-linux-<arch>` — Zero-dependency `sd-bus` (`libsystemd.so.0`) `org.kde.StatusNotifierItem` + `com.canonical.dbusmenu` system tray daemon with an embedded 24×24 ARGB32 `IconPixmap` for SteamOS Desktop Mode / KDE Plasma.

## Documentation

- [**CLI Switches, Socket Control Protocol & Compile-Time Flags**](docs/cli-and-sockets.md)
- [**Main HyperLED Repository & Releases**](https://github.com/wholee/HyperLED)

## Building from Source

```bash
# Full build (PipeWire + DRM/KMS + X11 + Wayland Portal)
make

# Minimal KMS-only build (no PipeWire, systemd, or X11 dependencies)
make kms

# Zero-dependency sd-bus StatusNotifierItem system tray daemon
make tray
```

## License

MIT License — see [LICENSE](LICENSE).
