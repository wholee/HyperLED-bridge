# `hyperled-bridge` CLI Switches, Socket Protocol & Build Flags

Reference for all command-line flags, `FLATBUF_*` environment variables, UNIX domain sockets, and compile-time feature flags supported by `hyperled-bridge` (see [`src/`](../src/)).

---

## CLI Switches & Environment Variables

`hyperled-bridge` supports command-line switches and `FLATBUF_*` environment variables (for example, via `Environment=` lines in a systemd unit). Command-line flags override environment variables.

> [!NOTE]
> `-h` sets the capture **height** in pixels, not `--help`. Passing an unknown flag (such as `-?`) prints the built-in usage summary.

### Connection & FlatBuffers Stream Switches

| Switch | Argument | Env Variable | Default | Valid Range / Notes |
| :--- | :--- | :--- | :--- | :--- |
| **`-u`** | `<unix_sock>` | `FLATBUF_UNIX_SOCK` | *(unset)* | Path to HyperHDR's FlatBuffers UNIX domain socket (e.g. `/tmp/hyperhdr-domain`, max 107 chars). Takes precedence over `-i`/`-p`. Passing `-i` without `-u` on the CLI clears `FLATBUF_UNIX_SOCK` and switches to TCP mode. |
| **`-i`** | `<host>` | `FLATBUF_HOST` | `127.0.0.1` | Hostname or IP address of the FlatBuffers TCP server (used when no UNIX socket is active). |
| **`-p`** | `<port>` | `FLATBUF_PORT` | `19400` | FlatBuffers server TCP port (`1`–`65535`). |
| **`-t`** | `<ms>` | `FLATBUF_STARTUP_TIMEOUT_MS` | `2000` | Startup TCP connect and initial send timeout (`SO_SNDTIMEO`, clamped to at least `200` ms) in milliseconds (`1`–`60000`). Used for the initial blocking TCP connection before entering the capture loop. |
| **`-T`** | `<ms>` | `FLATBUF_RUNTIME_TIMEOUT_MS` | `500` | Runtime TCP connect and send timeout (`SO_SNDTIMEO`, clamped to at least `200` ms) in milliseconds (`1`–`60000`) used for async reconnects, runtime frame writes, and live updates. |
| **`-O`** | `<origin>` | `FLATBUF_ORIGIN` | `HyperLED` | Client origin string (`1`–`63` chars) sent in the FlatBuffers `Command_Register` handshake upon connecting. |
| **`-y`** | `<priority>` | `FLATBUF_PRIORITY` | `150` | FlatBuffers `Command_Register` priority channel (`100`–`199`). Lower numbers take higher precedence in HyperHDR/Hyperion while staying below foreground startup effects (`50`) and above background effects (`240`). |
| - | - | `FLATBUF_DEDUP` | `auto` | Static-frame deduplication policy: `auto` (skip re-sending identical downscaled RGB24 frames over TCP while preserving 1 Hz keepalives), `on`/`1` (deduplicate on both TCP and UNIX), or `off`/`0` (send every frame). |

### Capture, Monitor, HDR & Logging Switches

| Switch | Argument | Env Variable | Default | Valid Range / Notes |
| :--- | :--- | :--- | :--- | :--- |
| **`-w`** | `<width>` | `FLATBUF_WIDTH` | `128` | Downscaled output width in pixels (`1`–`3840`). |
| **`-h`** | `<height>` | `FLATBUF_HEIGHT` | `72` | Downscaled output height in pixels (`1`–`2160`). |
| **`-f`** | `<fps>` | `FLATBUF_FPS` | `30` | Maximum capture frame rate in FPS (`0`–`240`). `0` disables rate limiting for PipeWire so frames are processed as fast as PipeWire delivers them (timer/poll-driven `kms`/`x11` Desktop Mode capture treats `0` as `60` FPS). |
| **`-a`** | `<appid>` | `FLATBUF_APPID` | `0` | Gamescope focus AppID filter (`0`–`9223372036854775807`). `0` captures the full Gamescope composite output (including Steam menus and overlays). A value `> 0` instructs Gamescope to stream only the focused game window for that Steam AppID, excluding overlays. |
| **`-D`** | *(none)* | `FLATBUF_DESKTOP_CAPTURE` | *(enabled)* | Disable Desktop Mode capture fallback (DRM/KMS, X11, and Wayland ScreenCast portal) when `gamescope` is not running. Set `FLATBUF_DESKTOP_CAPTURE=0` when using the env variable. |
| **`-N`** | *(none)* | `FLATBUF_PORTAL_CAPTURE` | *(enabled)* | Never request Wayland `xdg-desktop-portal` ScreenCast sharing (prevents Wayland screen-sharing permission dialogs; direct DRM/KMS and X11 Desktop Mode still work without prompting). Set `FLATBUF_PORTAL_CAPTURE=0` when using the env variable. Note: HyperLED passes `-N` in Decky mode and whenever `hyperled-bridge` has `cap_sys_admin+ep`, and omits `-N` in unprivileged Desktop mode so Wayland `xdg-desktop-portal` capture works out of the box. |
| **`-m`** | `<policy>` | `FLATBUF_MONITOR` | `auto` | DRM/KMS monitor selection policy: `auto` (prefer active external connector, fallback to internal/first), `external`, `internal`, or a DRM / Xorg-RandR connector name (`DP-1`, `DisplayPort-0`, `HDMI-A-1`, `HDMI-1`, `eDP-1`, `card1:DP-1`). Since `v2.2.0`, KMS capture also automatically prefers active YUV/video `DRM_PLANE_TYPE_OVERLAY` planes (NV12/P010/P012/P016) for Kodi DRM Prime playback while falling back to the primary GUI plane. |
| **`-H`** | `<mode>` | `FLATBUF_HDR_MODE` | `auto` | HDR detection & GLES2 shader tone-mapping policy: `auto` (detect PipeWire `SMPTE2084`/HLG and DRM `HDR_OUTPUT_METADATA`, report `hdr=0\|1` in `STATUS`, and tone-map BT.2020 PQ/HLG → sRGB in GLES2 when HDR is active), `passthrough` (report `hdr=0\|1` in `STATUS` while passing raw pixels through so HyperLED/HyperHDR's 3D LUT handles tone-mapping without double conversion), `on` (force GLES2 HDR tone-mapping on), or `off` (force SDR). |
| **`-v`** | *(none)* | `FLATBUF_VERBOSE` | *(off)* | Enable verbose per-frame logging and immediate error logging (instead of throttling repeated errors to 5-second intervals). Set `FLATBUF_VERBOSE=1` when using the env variable. |

### Control Socket Switches

`hyperled-bridge` enforces single-instance operation on its control socket by default (exiting with an error if another daemon is already listening on `-s`). Passing `-s -` (or `FLATBUF_CTL_SOCK=-`) explicitly disables the control socket when running multiple independent instances.

Instead of starting a new capture loop, `-P`, `-R`, `-S`, and `-q` act as client commands that connect to a running `hyperled-bridge` instance over its control UNIX socket:

| Switch | Argument | Env Variable | Default | Description |
| :--- | :--- | :--- | :--- | :--- |
| **`-s`** | `<ctl_sock\|->` | `FLATBUF_CTL_SOCK` | `$XDG_RUNTIME_DIR/hyperled-bridge.sock` *(or `/tmp/hyperled-bridge.sock` if `XDG_RUNTIME_DIR` is unset)* | Control UNIX socket path (max 107 chars), or `-` to disable the control socket. |
| **`-P`** | *(none)* | - | - | **Pause** the active bridge instance. Stops sending frames and closes the FlatBuffers connection, while keeping the PipeWire stream attached for fast resume. |
| **`-R`** | *(none)* | - | - | **Resume** (and optionally reconfigure) a paused or running bridge instance. Updates **only** the flags explicitly passed on the command line (e.g. `hyperled-bridge -R -f 60` updates `fps` to `60` without clobbering target or resolution). |
| **`-S`** | *(none)* | - | - | **Status** query. Prints `OK connected=<0\|1> paused=<0\|1> target=<unix:path\|host:port> source=<none\|gamescope\|kms\|x11\|portal> monitor=<conn\|-> res=<WxH> fps=<N> sent_fps=<F> path=<egl\|cpu\|none> hdr=<0\|1> hdr_mode=<mode> verbose=<0\|1>` and exits `0` if running (`1` otherwise). |
| **`-q`** | *(none)* | - | - | **Quit** gracefully. Signals the running bridge to disconnect from PipeWire/DRM/X11, clean up its control socket, and exit. |

---

## Using Sockets with `hyperled-bridge`

`hyperled-bridge` uses **two** separate UNIX domain sockets:

1. **FlatBuffers Frame Socket (`-u`):** Sends `Command_Register` and captured `Command_Image` frames to a local HyperHDR daemon.
2. **Control Socket (`-s`):** Sends runtime commands (`STATUS`, `SET`, `PAUSE`, `RESUME`, `MONITOR`, `MONITORS`, `HDR`, `VERBOSE`, `QUIT`) to a running `hyperled-bridge` process.

### 1. FlatBuffers Frame Socket (`-u`) - Local Video Streaming

When an upstream HyperHDR FlatBuffers Server is enabled (default), it creates a local UNIX domain socket at **`/tmp/hyperhdr-domain`** (HyperLED's bundled headless HyperHDR instead uses a private `0700` socket at `$XDG_RUNTIME_DIR/hyperled/hyperhdr-flatbuf.sock` via `HYPERLED_FLATBUF_UNIX_SOCKET`). Pointing `hyperled-bridge` at a local socket with `-u <path>` streams frames locally without TCP/IP overhead or `NetOrigin`/token checks.

- **Start the bridge in UNIX socket mode:**
  ```bash
  ~/.local/bin/hyperled-bridge -u /tmp/hyperhdr-domain -w 128 -h 72 -f 30
  ```
- **Switching from UNIX socket to TCP:** If `FLATBUF_UNIX_SOCK` is set in the environment, passing `-i <REMOTE_IP>` without `-u` overrides it and connects over TCP/IP instead.

### 2. Control Socket (`-s`) - Runtime Control & Live Reconfiguration

While running, `hyperled-bridge` listens on a `SOCK_STREAM` UNIX socket at `$XDG_RUNTIME_DIR/hyperled-bridge.sock` (falling back to `/tmp/hyperled-bridge.sock` when `XDG_RUNTIME_DIR` is unset).

#### Option A: Control via `hyperled-bridge` CLI flags

- **Check bridge telemetry, active monitor, render path, and HDR status:**
  ```bash
  ~/.local/bin/hyperled-bridge -S
  ```
  Example output:
  ```text
  OK connected=1 paused=0 target=unix:/tmp/hyperhdr-domain source=gamescope monitor=- res=128x72 fps=30 sent_fps=30.0 path=egl hdr=1 hdr_mode=passthrough verbose=0
  ```
- **Pause capture:**
  ```bash
  ~/.local/bin/hyperled-bridge -P
  ```
- **Resume and partially update settings live (omitted settings are preserved):**
  ```bash
  ~/.local/bin/hyperled-bridge -R -f 60
  ```
- **Stop the running bridge gracefully:**
  ```bash
  ~/.local/bin/hyperled-bridge -q
  ```

#### Option B: Send raw commands directly over the control socket

Any tool or script that speaks to UNIX stream sockets can send newline-terminated commands directly to the control socket:

| Command | Reply | Behavior |
| :--- | :--- | :--- |
| `STATUS` | `OK connected=<0\|1> paused=<0\|1> target=<...> source=<...> monitor=<conn\|-> res=<WxH> fps=<N> sent_fps=<F> path=<egl\|cpu\|none> hdr=<0\|1> hdr_mode=<mode> verbose=<0\|1>` | Reports connection state, pause state, target, active capture backend, active KMS monitor, output dimensions, target/transmitted FPS, downscaling path (`egl` GPU zero-copy vs `cpu`), effective HDR signal state, HDR handling mode, and verbose logging state. |
| `SET key=val [...]` | `OK` or `ERR ...` | Atomically validates and hot-applies one or more settings without touching omitted keys. Supported keys: `host`, `port`, `unix_sock` (or `-` for TCP), `width`/`w`, `height`/`h`, `fps`, `startup_timeout_ms`, `runtime_timeout_ms`, `appid`, `desktop_capture`, `portal_capture`, `monitor`, `hdr_mode`/`hdr`, `origin`, `priority`, `dedup`, `verbose`, `resume`. |
| `MONITORS` | `OK <conn1,conn2,...>` | Enumerates active PRIME-exportable DRM/KMS monitor connectors across `/dev/dri/card0..7` (comma-separated). |
| `MONITOR <policy\|next>` | `OK monitor=<name>` or `ERR ...` | Updates the KMS monitor policy (`auto`, `external`, `internal`, `<connector>`, or `next` to cycle active outputs). Switches immediately in-place when KMS capture is active. |
| `HDR [passthrough\|auto\|on\|off]` | `OK hdr=<0\|1> hdr_mode=<mode>` | Queries or updates the live HDR signaling / GLES2 tone-mapping policy. |
| `VERBOSE [0\|1]` | `OK verbose=<0\|1>` | Queries or toggles verbose frame/error logging without restarting the daemon. |
| `PAUSE` | `OK` | Pauses frame capture and drops the FlatBuffers connection while keeping the PipeWire stream attached. |
| `RESUME` | `OK` | Resumes capture using the current configuration unchanged. |
| `RESUME <host> <port> <w> <h> <fps> [unix_sock\|-] [startup_ms] [runtime_ms] [appid] [desktop_capture] [portal_capture] [monitor] [hdr_mode]` | `OK` or `ERR ...` | Positional full-reconfigure + resume command used by the daemon controller. |
| `QUIT` or `STOP` | `OK` | Gracefully tears down capture backends, closes sockets, removes the control socket, and exits. |

---

## Desktop Mode Capture, Hardware Rotation/Cropping & Build Variants

When `gamescope` is not running and `-D` is not set, `hyperled-bridge` automatically probes Desktop Mode capture backends in priority order and switches back to `gamescope` as soon as Gaming Mode returns:

1. **`kms` (DRM/KMS GPU zero-copy - no prompts):** Reads the active CRTC scanout framebuffer via `drmModeGetFB2` / `drmPrimeHandleToFD`, crops to the active plane `SRC_X/Y/W/H` or CRTC viewport, composes hardware plane `rotation`/`reflect` with the connector's physical `"panel orientation"` (handling portrait-mounted handheld panels like Steam Deck's `800×1280` eDP display automatically), reads `HDR_OUTPUT_METADATA`, and downscales via headless EGL/GLES2 (`EGL_PLATFORM_SURFACELESS_MESA` with `EGL_PLATFORM_DEVICE_EXT` fallback for headless NVIDIA and automatic cross-GPU EGL re-binding). Requires `CAP_SYS_ADMIN` (`cap_sys_admin+ep`).
2. **`x11` (Xorg MIT-SHM / `XGetImage` - no prompts):** Used on Xorg Desktop Mode when `kms` is unavailable (automatically skipped on XWayland).
3. **`portal` (Wayland `xdg-desktop-portal` ScreenCast):** Unprivileged Wayland fallback when `-N` is omitted, persisting a `restore_token` at `$XDG_STATE_HOME/hyperled/portal-restore-token`.

### Compile-Time Backend Feature Flags (`Makefile`)

The repository [`Makefile`](../Makefile) supports building either the full multi-backend daemon or a minimal KMS-only binary (no `libpipewire`, `libsystemd`, or `libX11`, using a standalone `poll()` event loop):

- **Full build (`PipeWire + Portal + KMS + X11`):**
  ```bash
  make
  ```
- **Minimal KMS-only build (`libdrm + EGL + GLESv2` only):**
  ```bash
  make kms
  ```
- **Custom backend combination:** override `HYPERLED_ENABLE_PIPEWIRE`, `HYPERLED_ENABLE_PORTAL`, `HYPERLED_ENABLE_X11`, and/or `HYPERLED_ENABLE_KMS` (`0` or `1`).
