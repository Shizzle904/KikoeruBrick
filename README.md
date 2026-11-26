# KikoeruBrick

专为 **Trimui Brick**（`TG3040` / Allwinner A133P，Stock OS）打造的原生 **C99 + SDL2** 局域网音声客户端，对接 [kikoeru-express](https://github.com/Number178/kikoeru-express) 后端服务。

---

## 📸 界面预览

| 作品浏览 | 播放与同步字幕 |
| :---: | :---: |
| ![作品浏览](docs/preview_works.png) | ![播放与同步字幕](docs/preview_now.png) |

---

## 核心特性

- **原生手柄交互与高清中文排版**：`1024×768` 界面，内置字体纹理缓存与 CJK 按字符智能换行，纯手柄全链路操作。
- **6 大作品分类页签**：支持 `最新`、`发售`、`随机`、`历史`、`收藏`、`本地` 6 个页签，配备右侧滚动条与页码/条目位置指示。
- **多级目录浏览与混合播放**：支持多层嵌套文件夹与音频轨道浏览（在线 / 本地离线双模式），在线列表自动标注 `已下载` / `部分下` / `已下` 状态，播放时若本地已有缓存音轨则优先走本地解码。
- **离线下载引擎与任务管理**：
  - 在任意作品、文件夹或单曲上按 `X` 键即可加入后台下载队列，保存到 `download_dir`（默认 `./downloads`）。
  - 采用 FAT32 安全的 `RJ<id>/` 目录结构，自动保存封面图、作品元数据与 LRC/VTT/SRT 字幕，断网/外出也可在 `本地` 页签完整浏览与播放。
  - 若开机连接服务器失败且本地存在已下载作品，自动切换至 `本地` 页签进入离线模式。
  - 在 `Menu` 菜单（或 `本地` 页签按 `L2/R2`）可进入 **下载任务管理**，实时查看速率与进度、取消/重试任务、清理已完成项，或按单曲/文件夹/整部作品精准删除本地文件。
- **无缝 `ffmpeg` 音频引擎 + 同步字幕**：
  - 通过独立子进程调用 `ffmpeg` 解码为 `44.1 kHz` 立体声 S16LE PCM 写入环形缓冲，支持多轨无缝切换（Gapless）与 HTTP Range 拖拽跳转（`±10s` / `±60s`）。
  - 自动匹配并解析 LRC / VTT / SRT 时间轴字幕（优先读取离线缓存，其次请求 `/api/media/check-lrc/:id/:index`），居中紧凑排版。
- **`START` 暗夜床头模式**：一键切换极低硬件背光 + 全屏黑色柔光遮罩 + 防误触按键锁定，左侧显示大图封面、右侧显示多行上下文滚动歌词，夜间枕边聆听不刺眼。
- **`SELECT` 安全息屏**：通过 `/dev/disp` ioctl 安全关闭显示输出（不触碰易导致 Stock OS 卡死的 `/sys/class/graphics/fb0/blank`），息屏期间忽略其他按键防止误触，再按 `SELECT` 唤醒。
- **立体声 VU 实时 RGB 灯光 + CPU 五档调频**：
  - 依据封面提取的主题色与左右声道实时 VU 电平驱动机身 6 区 RGB 灯效；可在 `Menu` 中切换「全局灯光」开关，息屏或暗夜模式自动降至低亮度。
  - 在 `Menu` 中提供 5 档 CPU 调频策略（`系统默认`、`极度省电 600M`、`省电降温 816M`、`均衡模式 1.2G`、`高性能 (最高频)`），退出应用自动恢复系统原始策略；启动脚本 `launch.sh` 会安全暂停并恢复 BrickTools 的 `led_daemon.sh` 与 `cpumax_boot.sh` 避免抢占冲突。

---

## 手柄按键说明

以下按键绑定均对应 `src/main.c` 与 `pkg/buttons.ini`：

| 页面 / 场景 | 按键 | 功能 |
| :--- | :--- | :--- |
| **全局快捷键** | `SELECT` | 安全息屏 / 唤醒屏幕（息屏状态下忽略其他所有按键） |
| | `MENU` | 打开 / 关闭功能菜单（在弹窗中按 `B` 或 `MENU` 关闭弹窗） |
| **作品列表** (`最新`/`发售`/`随机`/`历史`/`收藏`) | `上 / 下` | 移动光标（首尾继续上/下按自动翻页） |
| | `A` | 打开所选作品的目录与音轨 |
| | `X` | 打开操作弹窗（下载整部作品、查看下载队列、刷新列表） |
| | `L1 / R1` | 在 6 个页签之间切换 |
| | `L2 / R2` | 上一页 / 下一页（在 `随机` 页签按 `R2` 换一批） |
| | `Y` | 快速回到「正在播放」页面（存在播放队列时） |
| | `START` | 直接进入「暗夜床头模式」（存在播放队列时） |
| **本地页签** (`本地`) | `上 / 下` | 选择已下载作品 |
| | `A` | 离线打开作品目录与音轨 |
| | `X` | 本地作品管理（离线浏览/播放、删除整部作品、下载队列、重扫本地） |
| | `L1 / R1` | 切换页签 |
| | `L2 / R2` | 打开「下载任务管理」 |
| **目录与音轨页** | `上 / 下` | 选择文件夹或音轨 |
| | `A` | 进入子文件夹，或从所选音轨起播放当前目录队列 |
| | `B` | 返回上级目录（根目录时返回作品列表） |
| | `X` | 在线模式：下载所选/当前文件夹、整部作品或单曲；本地模式：删除音轨/文件夹/作品 |
| | `Y` / `START` | 回到「正在播放」 / 进入「暗夜床头模式」 |
| **正在播放页** | `A` | 暂停 / 继续播放 |
| | `左 / 右` | 快退 / 快进 `±10 秒` |
| | `L1 / R1` | 上一轨 / 下一轨 |
| | `L2 / R2` | 快退 / 快进 `±60 秒` |
| | `START` | 开启 / 退出「暗夜床头模式」（暗夜模式下仅响应 `START` 与 `SELECT`） |
| | `B` | 返回目录或作品列表（暗夜模式下先退出暗夜模式） |
| **下载任务管理** | `上 / 下` | 选择下载任务 |
| | `A` | 已完成：离线打开作品；失败/已取消：重试；下载中/排队中：确认取消 |
| | `X` | 下载中/排队中：确认取消；失败/已取消：重试；已完成：清理已完成任务 |
| | `L2` | 清理所有已完成任务 |
| | `B` | 返回上一页面 |
| **功能菜单 (`MENU`)** | `上 / 下` | 选择功能（下载管理、返回列表/重新登录、刷新、全局灯光、CPU 调频、退出） |
| | `左 / 右` / `A` | 切换「全局灯光」或 5 档「CPU 模式」，按 `A` 确认执行 |
| | `B` / `MENU` | 关闭功能菜单 |

---

## Trimui Brick (Stock OS) 安装指南

1. **拷贝程序目录**：下载 Release 压缩包 `KikoeruBrick_v1.2.0.zip`，解压得到 `Kikoeru` 文件夹，将其完整复制到设备 TF 卡的 `/mnt/SDCARD/Apps/Kikoeru/`。
   - Release 压缩包**已内置 ARM64 静态编译版 `bin/ffmpeg`**（`FFmpeg 7.0.2-static`），开箱即用，无需额外下载解码器。
2. **创建配置文件**：将 `/mnt/SDCARD/Apps/Kikoeru/config.ini.example` **重命名**为 `config.ini`，用文本编辑器填写你的局域网 / Tailscale HTTP 服务端地址与账号凭据：
   ```ini
   server=http://192.168.1.100:8888
   username=your_username
   password=your_password
   # download_dir=./downloads
   ```
   > **安全提示**：当前客户端仅通过**明文 HTTP** 与 `kikoeru-express` 通信，**请仅在受信任的局域网（LAN）或 WireGuard / Tailscale 等加密内网隧道中使用**，切勿在公共网络直接暴露明文接口。
3. **内置 `ffmpeg` 与回退机制**：
   - Release 包已随附 `Kikoeru/bin/ffmpeg`（`launch.sh` 启动时会自动赋予可执行权限）。
   - 若自行从源码编译且未放入 `pkg/bin/ffmpeg`，可将适用于 `aarch64` Linux 的静态编译版 `ffmpeg`（如 [johnvansickle.com/ffmpeg](https://johnvansickle.com/ffmpeg/)）放入 `Kikoeru/bin/ffmpeg`；如果同一张 TF 卡中已安装 [Vibe](https://github.com/Ponjen/Vibe-A-Vibecoded-Music-Player-for-the-TrimUI-Brick)，程序也会自动回退调用 `/mnt/SDCARD/Apps/Vibe/bin/ffmpeg`。

---

## 字体回退机制

`ui_gfx.c` 会按以下优先级自动探测并加载 CJK 字体，无需手动硬编码配置（可通过放入 `./fonts/font.otf` 自定义字体）：

1. **主字体搜索顺序**：
   - `./fonts/font.otf`
   - `/mnt/SDCARD/Apps/Vibe/fonts/font.otf`
   - `/mnt/SDCARD/Apps/FileManager/res/DroidSansFallback.ttf`
   - `/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc`
   - `/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc`
   - `/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf`
2. **补充字形回退链（Fallback）**：
   - 自动扫描 `./fonts/fb_*.ttf` 与 `/mnt/SDCARD/Apps/Vibe/fonts/fb_*.ttf`（最多 10 组），用于补全生僻汉字、日文假名及特殊符号。

---

## 本地 Docker 交叉编译

使用官方社区工具链镜像 `ghcr.io/loveretro/tg5040-toolchain:latest` 即可在任意支持 Docker 的 Linux / macOS / WSL2 环境一键编译：

```bash
# 可选：若希望本地打包时顺带包含 ffmpeg，请提前将 aarch64 静态 ffmpeg 放入 pkg/bin/ffmpeg
# 可选：若要同步运行 host test_api 测试，可先准备 pkg/config.ini 或传入 KIKOERU_SERVER 等环境变量

docker run --rm -v "$PWD:/work" ghcr.io/loveretro/tg5040-toolchain:latest bash /work/docker-build.sh
```

编译完成后，产物将输出至：
- `dist/Kikoeru/`（可直接拷入 `/mnt/SDCARD/Apps/Kikoeru/`，仅含 `config.ini.example`，不会打包个人 `config.ini`）
- `dist/Kikoeru.zip`

---

## 致谢与第三方开源声明

本项目站在诸多优秀开源项目与社区工具的肩膀上，详细许可声明与版权归属请参阅 [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)：

- [kikoeru-express](https://github.com/Number178/kikoeru-express) — 服务端 REST API 协议参考
- [FFmpeg](https://ffmpeg.org/)（GPL-3.0-or-later，GitHub Release 压缩包内已捆绑 `bin/ffmpeg` 7.0.2-static）— 运行时音频流/本地解码引擎
- [cJSON](https://github.com/DaveGamble/cJSON)（v1.7.19，MIT）— 轻量级 JSON 解析
- [stb_image](https://github.com/nothings/stb)（v2.34，MIT / Public Domain）— 封面图片内存解码
- [SDL2 & SDL2_ttf](https://www.libsdl.org/)（zlib）— 图形渲染、音频输出与字体排版
- [LoveRetro/tg5040-toolchain](https://github.com/LoveRetro/tg5040-toolchain) — AArch64 交叉编译容器环境
- [Ponjen/Vibe](https://github.com/Ponjen/Vibe-A-Vibecoded-Music-Player-for-the-TrimUI-Brick) — Trimui Brick UI/平台/启动器架构及共享字体、`ffmpeg` 回退路径参考
- [hugorosario/BrickTools](https://github.com/hugorosario/BrickTools) — Stock OS 灯光守护进程与 CPU 调频共存机制参考

---

## 🔗 Trimui Brick 配套自制应用推荐

| 项目 | 简介 | 许可协议 |
| :--- | :--- | :--- |
| **[KikoeruBrick](https://github.com/Shizzle904/KikoeruBrick)** *(本项目)* | Trimui Brick 原生 Kikoeru (ASMR) 播放器：6 页签浏览、离线下载管理、LRC/VTT/SRT 字幕同步、暗夜床头模式与 VU 律动灯光 | GPL-3.0 |
| **[TailscaleBrick](https://github.com/Shizzle904/TailscaleBrick)** | Trimui Brick 原生 Tailscale 异地组网客户端：内置离线二维码扫码登录、Headscale 支持、后台常驻与节点测速（配合 KikoeruBrick 可异地直连家中 NAS） | CC BY-NC-SA 4.0 |
| **[UsbAudioBrick](https://github.com/Shizzle904/UsbAudioBrick)** | Trimui Brick Type-C / USB DAC 音频增强工具：事件驱动音量同步、无硬件音量小尾巴软件音量回退与系统级 10 段 ALSA GEQ/PEQ（接小尾巴听感更佳） | CC BY-NC-SA 4.0 |

---

## 📄 许可协议

本项目基于 **[GNU General Public License v3.0 (GNU GPL-3.0)](LICENSE)** 协议开源发布：你可以自由使用、修改与再分发本项目的源代码与二进制文件，但任何修改版本与再分发产物均须保留原始版权与许可声明，并继续以 **GNU GPL-3.0**（或更高版本）协议开源发布。

GitHub Release 压缩包中捆绑的 `FFmpeg 7.0.2-static` 二进制文件同样基于 **GNU GPL-3.0** 协议分发，对应源码获取地址及完整第三方组件许可声明请参阅 [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)。
