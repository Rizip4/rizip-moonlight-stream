# Rizip Moonlight Stream for OBS Studio

[![License: GPL v3](https://img.shields.io/badge/License-GPL%20v3-blue.svg)](LICENSE)
[![OBS Studio](https://img.shields.io/badge/OBS%20Studio-31.x-purple.svg)](https://obsproject.com/)
[![Platform](https://img.shields.io/badge/platform-Windows%2010%2F11%20x64-lightgrey.svg)]()
[![Release](https://img.shields.io/badge/release-v1.0.0-brightgreen.svg)](../../releases)

**Stream your Sunshine game PC straight into an OBS scene — no capture card, no second app.**

Rizip Moonlight Stream is an OBS Studio source plugin that pairs with a [Sunshine](https://github.com/LizardByte/Sunshine) host over the [Moonlight](https://moonlight-stream.org) streaming protocol and renders the incoming desktop/game stream as a native OBS source — ready to mix, record, or broadcast with OBS's own encoder.

## How it works

```
 GAMING PC (Sunshine)                    STREAMING PC (OBS + this plugin)
┌────────────────────────┐               ┌──────────────────────────────────────┐
│ Game / desktop render  │               │  1. Pair with host (NVHTTP, HTTPS)   │
│ Sunshine encoder       │  H.264/HEVC/  │  2. Launch session (/launch + rikey) │
│ H.264 / HEVC / AV1 +   │ ────────────► │  3. moonlight-common-c (RTSP/ENet)   │
│ Opus audio             │  LAN / VPN    │  4. FFmpeg decodes to raw frames     │
└────────────────────────┘               │  5. obs_source_output_video/audio()  │
                                         │  6. OBS composites & re-encodes      │
                                         └──────────────────────────────────────┘
                                                    │
                                                    ▼
                                          Twitch / YouTube / recording
```

## Features

- **Pair with any Sunshine host** — full 5-phase NVHTTP handshake with server certificate pinning
- **Desktop or per-app streaming** — pick the app to launch directly from the OBS properties dialog
- **Codec selection** — H.264, HEVC, or AV1, with optional HDR (HEVC/AV1)
- **Stream controls** — resolution, FPS, and bitrate configurable per source
- **Saved host manager** — paired hosts persist between sessions
- **Auto-reconnect** — exponential backoff (2s → 10s) recovers from dropped connections
- **Single self-contained DLL** — OpenSSL, libcurl, expat, Opus and zlib are linked statically, so the plugin never conflicts with other OBS plugins' DLLs

## Requirements

- Windows 10/11 x64
- [OBS Studio](https://obsproject.com/) 31.x (built against 31.1.1)
- A [Sunshine](https://github.com/LizardByte/Sunshine) host on your LAN or VPN

## Installation

### Pre-built (recommended)

1. Download `RizipMoonlightStream-v1.0-Setup.exe` from [Releases](../../releases)
2. Run it and point it at your OBS install (default: `C:\Program Files\obs-studio`)
3. Restart OBS

### Manual

1. Copy `RizipMoonlightStream.dll` to `C:\Program Files\obs-studio\obs-plugins\64bit\`
2. Copy `data\locale\en-US.ini` to `C:\Program Files\obs-studio\data\obs-plugins\RizipMoonlightStream\locale\`
3. Restart OBS

## Building from source

### Prerequisites

- Visual Studio 2022 (or newer) with C++ workload
- [CMake](https://cmake.org/) 3.28 – 3.30
- [Git](https://git-scm.com/) and [vcpkg](https://vcpkg.io/)

### Steps

```batch
git clone <repository-url>
cd <repository-directory>

:: One-time: static third-party libraries
vcpkg install openssl:x64-windows-static curl:x64-windows-static ^
              expat:x64-windows-static opus:x64-windows-static zlib:x64-windows-static

:: Configure (first run downloads the pinned OBS deps into .deps/)
cmake --preset windows-x64

:: Build
cmake --build --preset windows-x64
```

The built plugin lands in `build_x64\RelWithDebInfo\RizipMoonlightStream.dll`.

**Notes**

- The link step expects `libssl.lib`, `libcrypto.lib`, `libcurl.lib`, `libexpatMT.lib`, `opus.lib`, and `zs.lib` in `<vcpkg>/installed/x64-windows-static/lib` (default location `C:/vcpkg/installed/x64-windows-static`). If your vcpkg install uses different file names, adjust `target_link_libraries` in `CMakeLists.txt` or pass `-DSTATIC_VCPKG=<path>` to configure.
- FFmpeg comes from the auto-downloaded OBS dependencies (see `buildspec.json`) and is delay-loaded at runtime, so the plugin loads even if those DLLs are missing.

### Building the installer

With [Inno Setup 6](https://jrsoftware.org/) installed:

```batch
iscc installer.iss
```

The setup executable is written to `installer_output\`.

## Usage

1. In OBS: **Sources → + → Rizip Moonlight Stream**
2. Enter your host's **IP address** and **port** (Sunshine default: `47989`), then click **Pair**
3. Enter the PIN shown in the OBS properties dialog into the Sunshine web UI
4. Choose app, resolution, FPS, codec, HDR, and bitrate — the stream appears in your scene

## Project structure

```
obs-moonlight-source/
├── src/                        Plugin source (C)
│   ├── plugin-main.c           Module entry point
│   ├── moonlight-source.c      OBS source: UI, stream thread, decode → OBS
│   ├── nvhttp-adapter.c        NVHTTP/Sunshine HTTPS client (OpenSSL)
│   └── host_store.c            Saved-host persistence
├── vendor/moonlight-common-c/  Vendored Moonlight streaming library (GPL-3.0)
├── cmake/                      OBS plugin template build system
├── data/locale/                Plugin locale
├── installer.iss               Inno Setup installer script
└── CMakeLists.txt / presets    Build configuration
```

## Troubleshooting

**Plugin doesn't appear in OBS**
- Check the OBS log (`Help → Log Files`) for DLL load errors
- Make sure `RizipMoonlightStream.dll` sits next to OBS's other plugins in `obs-plugins\64bit\`
- Ensure the Visual C++ Redistributable is installed

**Pairing fails**
- Confirm the host is reachable (`http://<host>:47989/serverinfo` in a browser)
- Enter the PIN in the Sunshine web UI within the timeout
- Delete the old pairing under `%APPDATA%\RizipMoonlightStream\` and re-pair if the host was reinstalled

**Connects but no video**
- Check the OBS log for decode errors — the plugin logs every RTSP/video stage
- Verify the selected codec is supported by your host's encoder

## Roadmap

- Hardware-accelerated decoding (D3D11VA)
- Input forwarding (control the host from OBS)
- mDNS auto-discovery of Sunshine hosts
- Real HDR metadata passthrough
- Per-app codec/HDR preferences

## Acknowledgements

- [moonlight-common-c](https://github.com/moonlight-stream/moonlight-common-c) — the streaming protocol implementation (vendored)
- [Sunshine](https://github.com/LizardByte/Sunshine) — the host side
- [moonlight-qt](https://github.com/moonlight-stream/moonlight-qt) — reference client implementation
- [OBS Studio](https://github.com/obsproject/obs-studio) — plugin template and API

## License

GPL-3.0-or-later — see [LICENSE](LICENSE).
