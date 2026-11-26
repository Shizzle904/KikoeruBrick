# Licensing & Third-Party Notices

## Project License Scope

Original source code (`src/main.c`, `src/ui_gfx.*`, `src/platform.*`, `src/http.*`, `src/kikoeru.*`, `src/engine.*`, `src/download.*`, `src/test_api.c`), build scripts (`Makefile`, `docker-build.sh`), launcher/configuration templates (`pkg/launch.sh`, `pkg/config.json`, `pkg/buttons.ini`, `pkg/config.ini.example`), icons (`pkg/icon.png`), and documentation (`README.md`, `CHANGELOG.md`) in **KikoeruBrick** are licensed under the **GNU General Public License v3.0 or later (GNU GPL-3.0-or-later)**. See [LICENSE](LICENSE) for the full license text.

Third-party libraries, upstream protocol references, toolchain containers, and bundled external runtime binaries remain under their respective licenses as listed below.

---

## Third-Party Libraries & Components

### 1. cJSON (v1.7.19)
- **Files**: `src/cJSON.c`, `src/cJSON.h`
- **Upstream**: https://github.com/DaveGamble/cJSON
- **License**: MIT License (Copyright (c) 2009-2017 Dave Gamble and cJSON contributors)

### 2. stb_image (v2.34)
- **Files**: `src/stb_image.h`
- **Upstream**: https://github.com/nothings/stb
- **License**: Dual-licensed under MIT License (Copyright (c) 2017 Sean Barrett) or Public Domain (The Unlicense)

### 3. SDL2 & SDL2_ttf
- **Usage**: Linked dynamically against target system libraries on Trimui Brick Stock OS (`/usr/trimui/lib` / sysroot)
- **Upstream**: https://www.libsdl.org/
- **License**: zlib License

### 4. FFmpeg (Bundled in GitHub Release `KikoeruBrick_v1.2.0.zip`)
- **Usage**: Invoked at runtime as an external subprocess (`./bin/ffmpeg` or fallback `/mnt/SDCARD/Apps/Vibe/bin/ffmpeg`) to decode audio streams and local files to 44.1 kHz stereo S16LE PCM.
- **Bundled Binary**: The GitHub Release archive (`KikoeruBrick_v1.2.0.zip`) **bundles** `Kikoeru/bin/ffmpeg` (`FFmpeg 7.0.2-static` `aarch64` static build from https://johnvansickle.com/ffmpeg/, built with `--enable-gpl --enable-version3 --enable-static`). It is not committed in the Git source tree.
- **License**: GNU General Public License v3.0 or later (**GNU GPL-3.0-or-later**).
- **Corresponding Source (GPLv3 §6 Notice)**:
  - Official FFmpeg 7.0.2 source tarball: https://ffmpeg.org/releases/ffmpeg-7.0.2.tar.xz
  - John Van Sickle static build & corresponding source / build scripts page: https://johnvansickle.com/ffmpeg/
  - Upstream project: https://ffmpeg.org/

---

## Upstream & Architectural References

- **kikoeru-express**: https://github.com/Number178/kikoeru-express — Backend media server REST API protocol (`/api/auth/me`, `/api/works`, `/api/tracks/:id`, `/api/cover/:id`, `/api/media/check-lrc/:id/:index`, `/api/media/stream/:id/:index`).
- **LoveRetro/tg5040-toolchain**: https://github.com/LoveRetro/tg5040-toolchain (`ghcr.io/loveretro/tg5040-toolchain:latest`) — AArch64 cross-compilation Docker toolchain targeting Allwinner A133P (`tg5040` / `tg3040`) Stock OS.
- **Ponjen/Vibe**: https://github.com/Ponjen/Vibe-A-Vibecoded-Music-Player-for-the-TrimUI-Brick — Reference for Trimui Brick SDL2 UI/platform/launch architecture as well as shared font (`/mnt/SDCARD/Apps/Vibe/fonts/`) and `ffmpeg` (`/mnt/SDCARD/Apps/Vibe/bin/ffmpeg`) fallback paths.
- **hugorosario/BrickTools**: https://github.com/hugorosario/BrickTools — Reference for Trimui Brick LED daemon (`led_daemon.sh`) and CPU governor (`cpumax_boot.sh`) coexistence on Stock OS.
