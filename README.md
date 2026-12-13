# KikoeruBrick

专为 **Trimui Brick**（`TG3040` / Allwinner A133P，Stock OS）打造的原生 **C99/C++14 + SDL2** 局域网音声客户端，对接 [kikoeru-express](https://github.com/Number178/kikoeru-express) 后端服务。

> **🎧 推荐/最低版本依赖：[UsbAudioBrick >= v2.0.0](https://github.com/Shizzle904/UsbAudioBrick)（内置声卡 24-bit 无损直通 + Type-C USB DAC 独立 EQ 深度联动）**
>
> `KikoeruBrick` 内置与 `UsbAudioBrick` 的**零强耦合深度联动引擎**：自动检测安装与应用内一键拉起服务；支持 `hw:N,0` 直接独占 `S32_LE`（最高 `384 kHz`）与 **Native DSD64 / DSD128 / DSD256 (`11.29 MHz`)** 直驱；支持热插拔无缝续播、拔出瞬间暂停防社死、USB DAC 线控 HID 按键（`/tmp/kikoeru.ctl`）、播放页 `X` 盲操切 EQ 及暗夜床头模式自动切 EQ。

---

## 📸 界面预览

| 作品浏览（破框封面 & 主题色光效） | 正在播放（氛围模糊背景 & 声动光效 / 双语字幕） |
| :---: | :---: |
| ![作品浏览](docs/preview_works.png) | ![正在播放](docs/preview_now.png) |

| 主功能菜单 (`MENU`) | 播放快捷控制 (`X`) |
| :---: | :---: |
| ![主功能菜单](docs/preview_menu.png) | ![播放快捷控制](docs/preview_quick.png) |

---

## ✨ 核心特性一览

### 1. 音声浏览、离线下载与双语字幕
- **6 大作品分类页签 + 多级目录浏览**：支持 `最新`、`发售`、`随机`、`历史`、`收藏`、`本地`；支持在线/离线混合播放（优先调用本地缓存解码）、入社团/声优筛选与页码快跳。
- **后台离线下载与 LRU 内存预缓存**：任意作品/文件夹/单曲按 `X` 加入后台下载队列（FAT32 安全目录结构，自动保存封面、元数据与字幕），断网自动切入本地离线模式；内置 12 槽 `/tmp`（tmpfs）LRU 预缓存池（动态上限约 `320–360 MB`），整首无损 WAV 完整缓存内存，大幅减少 WiFi 唤醒。
- **双语同步字幕 & 断点续播**：自动匹配 LRC / VTT / SRT 字幕（原文/译文分行 + `±0.5s` 偏移微调）；本地 `resume.json` 记忆最近 48 部作品进度并同步 `PUT /api/histroy` 至服务端。

### 2. 无损高解析管线 & SoC 实时超采样 / 原生 DSD256 引擎
- **零损直通播放引擎**：内置 8 MB `F32` 滞回环形缓冲；USB DAC 优先直连 `hw:N,0` `S32_LE` 原生采样率自适应（最高 `384 kHz`），内置声卡严格对齐 `48 kHz`；输出端采用 **Lipshitz 5-tap 心理声学噪声整形 TPDF 抖动** 与 `1.5 ms` 前瞻 **动态真峰值（True-Peak ISP）防削波限幅器**。
- **11 种高精 SoC 实时超采样与 1-bit DSD 算法**（与 `SonataBrick` 同源引擎）：
  - **高精 PCM**：`SoXR 33-bit`（线性 / 混合相位）、`r8brain 64-bit 218 dB`（最小相位 / 线性）、`131K 64-bit Sinc-L (WTA 级)`、`65K 64-bit 高斯消振 (Gauss-XLA)`。
  - **1-bit DSD 与前瞻 EC**：双核 `CLANS-7` 与 `Trellis-4` 前瞻 EC（`DSD64 / DSD64-EC / DSD128 / DSD128-EC`）及动态解锁的 **`Native DSD256 (11.29 MHz)`**。
- **全档位原生 DSD 优先 + Native / DoP 一键切换**：支持内核 ALSA 原生 DSD 与零依赖 **Linux `usbdevfs` UAC2 独占原生 DSD 后端**（绕过 Linux 4.9 内核 quirk 限制，支持 TRN Black Pearl 等现代小尾巴以 `88.2k / 176.4k / 352.8k` 异步锁相直驱原生 DSD64/128/256 并同步机身硬件音量键）；在「SoC 超采样」页选用 DSD 算法时，第 2 行自动切换为 **DSD 传输模式**（原生优先 / DoP v1.1）。

### 3. 三标签硬件中心、CPU 降压与床头护眼体验
- **精简主设置菜单 + 统一硬件中心**：主设置菜单采用**十字键纯导航 + `L1/R1` 快切选项 + `A` 弹窗选择**，全部电源/调频/超采样设置统一收口至 3 标签「硬件与超采样」页（`电源与性能` / `SoC 超采样` / `USB 音频`），并保留 USB 音频快捷入口与精准匹配 DSD 档位的 DAC 硬件详情页。
- **4 档息屏省电 + 5 档亮屏 CPU + `tcs4838` 独立 CPU 降压**：支持息屏极致 `408 MHz` 双核省电与 `tcs4838` 硬件降压（关闭 / 保守 / 推荐稳压，含锁频护栏与崩溃兜底恢复）。
- **`START` 暗夜床头模式 & `SELECT` / 电源键安全息屏**：`EVIOCGRAB` 独占电源键防 S3 休眠断流（短按安全息屏、长按 `1.5s` 确认关机）；暗夜床头模式支持双击 `A` 暂停防误触、睡眠定时淡出（到时可选暂停或保存关机）及 6 区立体声 VU 实时 RGB 氛围灯。

---

<details>
<summary>📊 <strong>展开查看：SoC 超采样与 DSD 算法实机性能对比（Trimui Brick A133P 实测）</strong></summary>

| # | 算法名称 | 阻带抑制 / 音频段 SNR | 408M·2C | 600M·3C | 816M·4C | 1.2G·4C | 2.0G·4C (CPU%) | 最低无爆音省电档 |
|---:|---|---:|---:|---:|---:|---:|---:|---|
| 1 | **SoXR 33-bit 线性超清** (`SoXR33-L`) | `-180.3 dB` | **2.98×** | **4.26×** | **5.74×** | **8.07×** | **12.44×** (8.0%) | 408M·2C 极致省电 |
| 2 | **r8brain 64-bit 218dB 最小相位** (`r8b218-M`) | `-180.4 dB` | **2.66×** | **4.05×** | **5.71×** | **7.41×** | **11.20×** (8.9%) | 408M·2C 极致省电 |
| 3 | **r8brain 64-bit 218dB 线性** (`r8b218-L`) | `-180.5 dB` | **2.19×** | **4.45×** | **5.80×** | **7.98×** | **11.22×** (8.9%) | 408M·2C 极致省电 |
| 4 | **SoXR 33-bit 混合相位 25%** (`SoXR33-I`) | `-182.0 dB` | **1.92×** | **2.61×** | **3.29×** | **4.56×** | **6.98×** (14.3%) | 408M·2C 极致省电 |
| 5 | **131K 64-bit Sinc-L / WTA** (`Sinc131K`) | `-144.7 dB` | **1.57×** | **2.29×** | **2.91×** | **3.91×** | **5.79×** (17.3%) | 408M·2C 极致省电 |
| 6 | **65K 64-bit 高斯消振** (`Gauss65K`) | `-144.7 dB` | 1.42× | **2.25×** | **2.94×** | **3.90×** | **5.64×** (17.7%) | 600M·3C 均衡省电 |
| 7 | **DSD64 (CLANS-7)** (`DSD64`) | `+127.8 dB` SNR | 0.39× | 1.06× | **1.51×** | **2.21×** | **3.64×** (27.5%) | 816M·4C 轻度省电 |
| 8 | **DSD64 (Trellis-4 前瞻 EC)** (`DSD64-EC`) | `+129.1 dB` SNR | 0.34× | 0.83× | 1.20× | **1.79×** | **2.96×** (33.8%) | 1.2G 亮屏 / 关闭息屏降频 |
| 9 | **DSD128 (CLANS-7)** (`DSD128`) | `+148.8 dB` SNR | 0.26× | 0.63× | 0.89× | 1.31× | **2.18×** (45.9%) | 默认动态 / 关闭息屏降频 |
| 10 | **DSD128 (Trellis-4 前瞻 EC)** (`DSD128-EC`) | `+148.8 dB` SNR | 0.19× | 0.48× | 0.70× | 1.03× | **1.71×** (58.4%) | 高性能 2.0G / 关闭息屏降频 |
| 11 | **Native DSD256 (CLANS-7)** (`DSD256`, 动态解锁) | `+149.4 dB` SNR | 0.14× | 0.34× | 0.50× | 0.73× | **1.20×** (83.2%) | 高性能 2.0G / 关闭息屏降频 |

</details>

<details>
<summary>🎮 <strong>展开查看：完整手柄按键说明</strong></summary>

| 页面 / 场景 | 按键 | 功能 |
| :--- | :--- | :--- |
| **全局快捷键** | `SELECT` / `电源键(短按)` | 安全黑屏息屏 / 唤醒屏幕（开启防休眠接管后不断流） |
| | `电源键(长按 1.5s)` | 亮屏并弹出「确认关机」弹窗，确认后保存续播进度安全关机 |
| | `MENU` | 打开 / 关闭双列主功能菜单 |
| **主功能菜单 (`MENU`)** | `方向键` | 上下选择条目，左右在两列间纯导航切换 |
| | `L1 / R1` | 在停留的可调选项上快捷切换数值 |
| | `A` / `B` | 弹出选择列表或进入「硬件与超采样」/「USB 音频」/ 关闭菜单 |
| **硬件与超采样（3 标签）** | `L1 / R1` | 切换分页（电源与性能 / SoC 超采样 / USB 音频） |
| | `上 / 下` / `左 / 右` / `A` | 选择条目 / 快捷微调（DSD 模式下第 2 行切换 Native / DoP） / 弹出算法或选项列表 |
| **作品列表 & 本地页签** | `上 / 下` / `L1 R1` / `L2 R2` | 移动光标（首尾翻页）/ 切 6 大页签 / 翻页、换随机或进下载队列 |
| | `A` / `X` / `Y` / `START` | 打开作品 / 下载或管理菜单 / 回正在播放 / 进暗夜床头模式 |
| **正在播放页** | `A` / `左 右` / `L1 R1` / `L2 R2` | 暂停续播（暗夜双击 `A`）/ `±10s` / 上下轨 / `±60s` |
| | `X` / `START` / `B` | 快捷控制（队列、模式、字幕偏移、USB EQ、定时）/ 暗夜模式 / 返回 |

</details>

---

## 📦 Trimui Brick (Stock OS) 安装指南

1. **拷贝程序目录**：下载 Release 压缩包 `KikoeruBrick_v1.6.0.zip`，解压得到 `Kikoeru` 文件夹，完整复制到 TF 卡的 `/mnt/SDCARD/Apps/Kikoeru/`（已内置 ARM64 静态 `bin/ffmpeg` 7.0.2-static，开箱即用；使用内置声卡 24-bit 独占直通与独立 EQ 需安装 **`UsbAudioBrick >= v2.0.0`**）。
2. **创建配置文件**：将 `config.ini.example` 重命名为 `config.ini`，填写你的局域网 / Tailscale 服务端地址与凭据：
   ```ini
   server=http://192.168.1.100:8888
   username=your_username
   password=your_password
   # download_dir=./downloads
   ```
   > **安全提示**：当前客户端通过明文 HTTP 通信，请仅在受信任的局域网或 Tailscale / WireGuard 加密内网隧道中使用。

<details>
<summary>🔤 <strong>展开查看：字体回退机制与本地 Docker 交叉编译</strong></summary>

### 字体回退顺序
自动按 `./fonts/font.otf` → `/mnt/SDCARD/Apps/Vibe/fonts/font.otf` → `/mnt/SDCARD/Apps/FileManager/res/DroidSansFallback.ttf` → 系统 Noto CJK / DejaVu 顺序探测，并支持 `./fonts/fb_*.ttf` 补充字形回退。

### 本地 Docker 交叉编译
```bash
docker run --rm -v "$PWD:/work" ghcr.io/loveretro/tg5040-toolchain:latest bash /work/docker-build.sh
```
编译产物将输出至 `dist/Kikoeru/` 与 `dist/Kikoeru.zip`（不会打包个人 `config.ini`）。

</details>

---

## 🙏 致谢与第三方开源声明

完整许可声明请参阅 [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)：
- [kikoeru-express](https://github.com/Number178/kikoeru-express)、[FFmpeg](https://ffmpeg.org/)（GPL-3.0-or-later）、[libsoxr](https://sourceforge.net/projects/soxr/)（LGPL-2.1）、[r8brain-free-src](https://github.com/avaneev/r8brain-free-src)（MIT）& PFFFT Double
- [cJSON](https://github.com/DaveGamble/cJSON)（MIT）、[stb_image](https://github.com/nothings/stb)（MIT）、[SDL2 & SDL2_ttf](https://www.libsdl.org/)（zlib）、[LoveRetro/tg5040-toolchain](https://github.com/LoveRetro/tg5040-toolchain)、[Ponjen/Vibe](https://github.com/Ponjen/Vibe-A-Vibecoded-Music-Player-for-the-TrimUI-Brick)、[hugorosario/BrickTools](https://github.com/hugorosario/BrickTools)

---

## 🔗 Trimui Brick 配套自制应用推荐

| 项目 | 简介 | 许可协议 |
| :--- | :--- | :--- |
| **[KikoeruBrick](https://github.com/Shizzle904/KikoeruBrick)** *(本项目)* | Trimui Brick 原生 Kikoeru (ASMR) 播放器：离线下载、双语字幕、SoC 超采样/Native DSD256、暗夜床头模式与 VU 律动灯光 | GPL-3.0 |
| **[SonataBrick](https://github.com/Shizzle904/SonataBrick)** | Trimui Brick 原生高解析本地音乐播放器：SoC 11 算法超采样、Native DSD64/128/256 直驱、CPU 降压、自适应灯效与 MTP 传歌 | GPL-3.0 |
| **[UsbAudioBrick](https://github.com/Shizzle904/UsbAudioBrick)** | Trimui Brick Type-C / USB DAC 音频增强工具：`libshmvar` 全声卡顺序音量同步、HID 线控捕获、系统级 10 段 ALSA EQ 与精准 DSD DAC 详情 | CC BY-NC-SA 4.0 |
| **[TailscaleBrick](https://github.com/Shizzle904/TailscaleBrick)** | Trimui Brick 原生 Tailscale 异地组网客户端：离线二维码扫码登录、Headscale 支持、后台常驻与节点测速 | CC BY-NC-SA 4.0 |

---

## 📄 许可协议

本项目基于 **[GNU General Public License v3.0 (GNU GPL-3.0)](LICENSE)** 协议开源发布（随 Release 分发的 `FFmpeg 7.0.2-static` 同属 GNU GPL-3.0）。
