# KikoeruBrick

专为 **Trimui Brick**（`TG3040` / Allwinner A133P，Stock OS）打造的原生 **C99 + SDL2** 局域网音声客户端，对接 [kikoeru-express](https://github.com/Number178/kikoeru-express) 后端服务。

> **🎧 强烈推荐搭配：[UsbAudioBrick](https://github.com/Shizzle904/UsbAudioBrick)（Type-C USB DAC 深度联动）**
>
> 如果你使用 Type-C 耳机或小尾巴 USB DAC 听音声/ASMR，强烈推荐一并安装 [UsbAudioBrick](https://github.com/Shizzle904/UsbAudioBrick)（`v1.1.0+`）。KikoeruBrick 内置与 `UsbAudioBrick` 的**零强耦合深度联动引擎**：
> - **自动检测与应用内一键拉起**：自动检测本地是否安装 `UsbAudioBrick`；未安装时完全隐藏相关入口与模块，零额外开销；已安装但未启动后台时，可在 `MENU` 中按 `A` 直接拉起服务并进入联动设置页。
> - **32-bit 浮点高精度管线 + 原生采样率自适应直通**：开启后由 `ffmpeg` 输出 `f32le` → SDL `AUDIO_F32SYS` → `UsbAudioBrick` 64-bit DSP + TPDF 抖动直出 DAC，并自动按曲目原生采样率匹配 DAC 支持列表（`44.1 / 48 / 88.2 / 96 kHz` 等），保留耳语极弱细节。
> - **热插拔无缝切换 & 拔出自动暂停防社死**：插入小尾巴自动无缝迁移至 USB DAC 续播；播放中拔出小尾巴瞬间暂停并保存进度，防止声音突然从机身外放漏出。
> - **全界面 `DAC` 状态栏高亮 + 硬件详情页**：全程序顶部状态栏接入外部 USB DAC 时高亮显示 `DAC` 徽章；独立 `USB 音频联动设置` 页顶部实时显示当前播放文件的编码/采样率/位深/码率，并可进入 `USB DAC 硬件详情` 查看设备全部 Playback Altsets、支持位深、采样率与无损 PCM 比特率。
> - **播放页 `X` 盲操切 EQ & 暗夜模式自动切 EQ**：播放中按 `X` 可直接零延迟切换全局 10 段 EQ 开关与 7+4 套预设（与 `UsbAudioBrick` 双向同步）；按 `Start` 进入暗夜床头模式时可自动切换至「深夜轻听」等预设，退出自动还原。

---

## 📸 界面预览

| 作品浏览（破框封面 & 主题色光效） | 正在播放（氛围模糊背景 & 声动光效 / 双语字幕） |
| :---: | :---: |
| ![作品浏览](docs/preview_works.png) | ![正在播放](docs/preview_now.png) |

| 主功能菜单 (`MENU`) | 播放快捷控制 (`X`) |
| :---: | :---: |
| ![主功能菜单](docs/preview_menu.png) | ![播放快捷控制](docs/preview_quick.png) |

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
- **无缝 `48 kHz` `ffmpeg` 音频引擎 + 动态 LRU 内存缓存池 + 双语同步字幕**：
  - 对齐设备原生 `48000 Hz` ALSA 采样率消除双重重采样，支持多轨无缝切换（Gapless）、暂停 `1.5s` 自动挂起声卡 DMA、缓冲内零延迟快进与 300ms 防抖拖拽预览（`±10s` / `±60s`）。
  - 内置 `43.69s`（8 MB）滞回环形缓冲与动态内存感知的 12 槽 `/tmp`（tmpfs）LRU 预缓存池（动态上限约 320–360 MB，支持整首 ~300MB 无损 WAV 完整缓存在内存，显著降低流媒体 WiFi 唤醒）。
  - 自动匹配并解析 LRC / VTT / SRT 时间轴字幕（支持双语原文/译文分行与 `±0.5s` 偏移微调）。
- **断点续播追踪与后端历史同步**：
  - 本地 `resume.json` 持久化最近 48 部作品进度，列表/各级文件夹/目标音轨均显示 `续播` 徽章；打开续播音轨默认从 `00:00` 播放并弹出 8 秒 `按 A 跳转续播` 提示。
  - 支持通过 `PUT /api/histroy` 自动将播放进度同步回后端（含 401 静默重登重试）。
- **视觉升级（封面渐变光效 & 氛围背景）**：
  - 9-Slice 抗锯齿圆角卡片、主界面选中封面破框放大（`1.22×`）与主题色渐变光晕、播放页 40×40 模糊封面氛围背景、对称双声道 VU 律动条及随音量动态呼吸的封面边缘光效。
- **`START` 暗夜床头模式 & 睡眠定时**：
  - 一键切换极低硬件背光 + 全屏黑色柔光遮罩 + 大号时钟/电量/定时显示，支持**双击 `A` 暂停/继续**防误触。
  - 睡眠定时支持 `15/30/45/60m`、`播完本轨`、`播完本作`（最后 15 秒平滑淡出），到时操作独立可选 `暂停播放` 或 `保存并关机`。
- **`SELECT` 安全息屏 & 多档息屏省电 & 离线模式**：
  - 通过 `/dev/disp` ioctl 安全关闭显示输出；内置 4 档独立「息屏省电」策略（`关闭` / `轻度 816M·4核` / `均衡 600M·3核` / `极致 408M·双核·关灯`），自动合并唤醒与停算 VU，亮屏与退出自动恢复。
  - 启动无 WiFi 或多次连服失败自动进入「离线模式」（亦可在菜单手动开关，空闲时软关 WiFi 省电，退出自动恢复）。
- **立体声 VU 实时 RGB 灯光 + 亮屏 CPU 五档调频**：
  - 依据封面提取的主题色与左右声道实时 VU 电平驱动机身 6 区 RGB 灯效；可在 `Menu` 中切换「全局灯光」与 5 档亮屏 CPU 策略，退出应用自动恢复系统原始策略；启动脚本 `launch.sh` 安全兼容 BrickTools 守护进程并带异常退出兜底恢复。

---

## 手柄按键说明

以下按键绑定均对应 `src/main.c` 与 `pkg/buttons.ini`：

| 页面 / 场景 | 按键 | 功能 |
| :--- | :--- | :--- |
| **全局快捷键** | `SELECT` / `电源键(短按)` | 安全黑屏息屏 / 唤醒屏幕（开启「防休眠接管」后短按电源键即可黑屏不断流播放；息屏状态下忽略其他按键） |
| | `电源键(长按 1.5s)` | 亮屏并弹出「确认关机」弹窗，手动确认后保存续播进度并安全关机 |
| | `MENU` | 打开 / 关闭双列分类功能菜单（在弹窗中按 `B` 或 `MENU` 关闭弹窗） |
| **作品列表** (`最新`/`发售`/`随机`/`历史`/`收藏`) | `上 / 下` | 移动光标（首尾继续上/下按自动翻页） |
| | `A` | 打开所选作品的目录与音轨 |
| | `X` | 作品操作（换一批随机、下载整部作品、下载队列、同社团/同声优筛选、跳转页码） |
| | `L1 / R1` | 在 6 个页签之间切换 |
| | `L2 / R2` | 上一页 / 下一页（在 `随机` 页签按 `L2/R2` 换一批） |
| | `Y` | 快速回到「正在播放」页面（存在播放队列时） |
| | `START` | 直接进入「暗夜床头模式」（存在播放队列时） |
| **本地页签** (`本地`) | `上 / 下` | 选择已下载作品 |
| | `A` | 离线打开作品目录与音轨 |
| | `X` | 本地管理（离线播放、排序方式、下载队列、重扫本地、删除整部作品） |
| | `L1 / R1` | 切换页签 |
| | `L2 / R2` | 打开「下载任务管理」 |
| **目录与音轨页** | `上 / 下` | 选择文件夹或音轨 |
| | `A` | 进入子文件夹，或从所选音轨起播放当前目录队列 |
| | `B` | 返回上级目录（根目录时返回作品列表，记忆光标与滚动位置） |
| | `X` | 在线模式：下载此音轨/文件夹/整部作品；本地模式：删除音轨/文件夹/作品 |
| | `Y` / `START` | 回到「正在播放」 / 进入「暗夜床头模式」 |
| **正在播放页** | `A` | 暂停 / 继续播放（续播提示期间按 `A` 跳转上次进度；暗夜模式双击 `A` 暂停/继续） |
| | `左 / 右` | 快退 / 快进 `±10 秒`（300ms 防抖预览） |
| | `L1 / R1` | 上一轨 / 下一轨 |
| | `L2 / R2` | 快退 / 快进 `±60 秒` |
| | `X` | 播放快捷控制（队列选轨、播放模式、字幕偏移、**USB EQ 预设/开关**、睡眠定时、到时操作、下载本作） |
| | `START` | 开启 / 退出「暗夜床头模式」（支持联动自动切换与还原 USB EQ 预设） |
| | `B` | 返回目录或作品列表（暗夜模式下先退出暗夜模式） |
| **下载任务管理** | `上 / 下` | 选择下载任务 |
| | `A` | 已完成：离线打开作品；失败/已取消：重试；下载中/排队中：确认取消 |
| | `X` | 下载中/排队中：确认取消；失败/已取消：重试；已完成：清理已完成任务 |
| | `L2` | 清理所有已完成任务 |
| | `B` | 返回上一页面 |
| **USB 音频联动设置** | `上 / 下` | 选择联动项（USB DAC 硬件详情、联动总开关、32-bit 高位深管线、原生采样率直通、热插拔响应、USB EQ 开关/预设、暗夜自动切 EQ） |
| | `左 / 右` / `A` | 切换参数，或在「USB DAC 硬件详情」项按 `A` 查看设备全部位深、采样率与比特率 |
| | `B` | 返回上一页面 |
| **功能菜单 (`MENU`)** | `上 / 下` | 在当前列内选择功能（左列音声与播放：睡眠定时、到时操作、下载管理、刷新、离线模式、返回/重登；右列系统与硬件：防休眠接管、息屏省电、亮屏 CPU、**CPU 降压**、全局灯光、**USB 音频联动**、退出） |
| | `L1 / R1` | 在左列（音声与播放）与右列（系统与硬件）之间快速切换 |
| | `左 / 右` / `A` | 切换各档位/开关，按 `A` 确认执行（已安装 UsbAudioBrick 但未启动时可直接拉起服务） |
| | `B` / `MENU` | 关闭功能菜单 |

---

## Trimui Brick (Stock OS) 安装指南

1. **拷贝程序目录**：下载 Release 压缩包 `KikoeruBrick_v1.4.2.zip`，解压得到 `Kikoeru` 文件夹，将其完整复制到设备 TF 卡的 `/mnt/SDCARD/Apps/Kikoeru/`。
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
