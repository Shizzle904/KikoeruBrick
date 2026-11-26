# Changelog

All notable changes to `KikoeruBrick` are documented in this file.

## [v1.2.0] - 2026-11-26

### Added
- **Local Download Engine & Offline Manager**:
  - Added streaming file downloader (`http_download_file` in `src/http.h` / `src/http.c`) and persistent download queue engine (`src/download.h` / `src/download.c`).
  - Press `X` on any work, folder, or audio track to enqueue downloads into `download_dir` (default `./downloads`) with a FAT32-safe `RJ<id>/` directory layout, offline cover art, and cached LRC/VTT/SRT subtitles.
  - Added `本地` works tab, offline startup fallback when network login fails, and `下载任务管理` queue screen in `Menu` (with progress tracking and work/folder/track deletion).
  - Expanded host test suite (`src/test_api.c`) to 6 tests covering streaming download, local index persistence, offline tree/cover loading, and cleanup.
- **Wireless Atomic SSH Deployment**:
  - Added `scripts/deploy_ssh.py` to deploy `dist/Kikoeru` over Dropbear SSH (`cat > *.tmp && mv -f`) while preserving user runtime files (`config.ini`, `kikoeru.cfg`, `downloads/`).

### Fixed
- **Stock OS RGB LED Sync Regression (`src/platform.c`)**:
  - Fixed hardware LEDs staying frozen on BrickTools's last effect/color (`anim_frames_enable == 1` left by `MainUI` / `hardwareservice` blocked kernel `frame_hex` hardware flushes).
  - Updated `led_disable_effects()` to clear `anim_frames_enable=0`, `effect_enable=0`, `enable=1`, and all 6 LED zones (`m`, `f1`, `f2`, `lr`, `l`, `r`).
  - Updated `platform_led_init()` / `platform_led_shutdown()` to save and restore `anim_frames_enable`, updated `frame_hex` writes to end with a trailing space per `/sys/class/led_anim/help`, and added drift self-healing for `effect_enable`, `anim_frames_enable`, and `enable`.

## [v1.1.0] - 2026-11-26

### Added & Fixed
- Pause/resume BrickTools `led_daemon.sh` and `cpumax_boot.sh` via `/proc/[0-9]*/cmdline` matching in `pkg/launch.sh` and add runtime `led_override` toggle.
- Added `START` dim bedside focus mode (low hardware backlight + black dimming veil + locked anti-accidental keys).
- Added 5-level CPU frequency governor selector in `Menu` with automatic exit restore.
