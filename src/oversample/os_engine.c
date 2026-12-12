/*
 * HQPlayer-Style Two-Stage Decoupled Oversampling Engine Facade:
 *   Stage 1 (OsFilter)  -> Pre-filter shaping 0~22 kHz frequency, phase & ringing character
 *   Stage 2 (OsOutMode) -> PCM multi-rate output (+ True-Peak Limiter) or 1-bit DSD SDM (CLANS-7 / Trellis-4 EC)
 */
#include "os_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* CpuMode: 0=Default, 1=UltraLow(600M), 2=Low(816M), 3=Balanced(1.2G), 4=Perf(Max)
 * EcoMode: 0=Off, 1=Light(816M·4C), 2=Balanced(600M·3C), 3=Extreme(408M·2C) */

static const OsOutMeta OUT_TABLE[OS_OUT_COUNT] = {
    {
        .id = OS_OUT_OFF, .is_dsd = 0, .dsd_osr = 0, .is_trellis = 0, .requires_native = 0,
        .base_cpu_pct = 0, .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "关闭 (原生直通 · 100% 绕过)", .name_en = "Off (Bit-Exact Bypass)",
        .short_badge = "",
        .spec_zh = "客观：1x 比特直通 · 0 LSB 误差 · 零额外算力与功耗",
        .spec_en = "Spec: 1x Bit-Exact · 0 LSB · Zero extra CPU",
        .desc_zh = "听感：完全绕过 SoC 超采样，由 USB DAC 片内硬件滤波直出，最省电且数字域 0 改动。",
        .desc_en = "Sound: 100% DSP bypass directly to DAC hardware filter; lowest power & zero digital change."
    },
    {
        .id = OS_OUT_PCM, .is_dsd = 0, .dsd_osr = 0, .is_trellis = 0, .requires_native = 0,
        .base_cpu_pct = 0, .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "PCM 高倍超采样 (2x~8x)", .name_en = "PCM Oversampling (2x-8x)",
        .short_badge = "PCM",
        .spec_zh = "客观：整数倍升频至最高 352.8/384 kHz · 绕过 DAC 低速滤波",
        .spec_en = "Spec: Integer upsampling up to 352.8/384 kHz · Bypasses low-rate DAC FIR",
        .desc_zh = "听感：保留最高动态与响度，最完整展现前置滤波器风格；轻载省电、全小尾巴通用。",
        .desc_en = "Sound: Full loudness & dynamics; cleanly renders pre-filter character with low CPU load."
    },
    {
        .id = OS_OUT_DSD64_CLANS, .is_dsd = 1, .dsd_osr = 64, .is_trellis = 0, .requires_native = 0,
        .base_cpu_pct = 28, .min_cpu_mhz = 816, .rec_cpu_mode = 2, .max_eco_mode = 1,
        .name_zh = "DSD64 (CLANS-7 · 2.82MHz)", .name_en = "DSD64 (CLANS-7 · 2.82MHz)",
        .short_badge = "DSD64",
        .spec_zh = "客观：双核 7 阶 CLANS · 128 dB SNR · 约 28% CPU · Native/DoP",
        .spec_en = "Spec: Dual-core 7th-order CLANS · 128 dB SNR · ~28% CPU · Native/DoP",
        .desc_zh = "听感：切入 DAC 独立 DSD 通路绕过 PCM 滤波，声底柔顺模拟感更强，功耗最轻的 DSD 档。",
        .desc_en = "Sound: Enters DAC DSD path bypassing PCM filter; smooth analog flow at lowest DSD power."
    },
    {
        .id = OS_OUT_DSD64_TRELLIS, .is_dsd = 1, .dsd_osr = 64, .is_trellis = 1, .requires_native = 0,
        .base_cpu_pct = 34, .min_cpu_mhz = 1200, .rec_cpu_mode = 3, .max_eco_mode = 0,
        .name_zh = "DSD64 (Trellis-4 前瞻 EC)", .name_en = "DSD64 (Trellis-4 EC)",
        .short_badge = "DSD64-EC",
        .spec_zh = "客观：2 步 4 路径前瞻 EC · 129 dB SNR · 约 34% CPU · 抑空闲音",
        .spec_en = "Spec: 2-step 4-path Trellis EC · 129 dB SNR · ~34% CPU · Low idle tone",
        .desc_zh = "听感：类 HQPlayer ASDM7EC 思路压低基底互调，背景更黑、弱音微动态与顺滑度优于普通 DSD64。",
        .desc_en = "Sound: Suppresses modulation distortion & idle tones for darker background and finer decay."
    },
    {
        .id = OS_OUT_DSD128_CLANS, .is_dsd = 1, .dsd_osr = 128, .is_trellis = 0, .requires_native = 0,
        .base_cpu_pct = 46, .min_cpu_mhz = 1600, .rec_cpu_mode = 0, .max_eco_mode = 0,
        .name_zh = "DSD128 (CLANS-7 · 5.64MHz)", .name_en = "DSD128 (CLANS-7 · 5.64MHz)",
        .short_badge = "DSD128",
        .spec_zh = "客观：5.64 MHz 双倍调制 · 149 dB SNR · 约 46% CPU · Native/DoP",
        .spec_en = "Spec: 5.64 MHz 2x DSD · 149 dB SNR · ~46% CPU · Native/DoP",
        .desc_zh = "听感：将量化噪声推至极高超声段，高频空气感与声场通透度较 DSD64 明显提升。",
        .desc_en = "Sound: Pushes quantization noise far into ultrasonics; noticeably cleaner treble air and stage."
    },
    {
        .id = OS_OUT_DSD128_TRELLIS, .is_dsd = 1, .dsd_osr = 128, .is_trellis = 1, .requires_native = 0,
        .base_cpu_pct = 58, .min_cpu_mhz = 1900, .rec_cpu_mode = 4, .max_eco_mode = 0,
        .name_zh = "DSD128 (Trellis-4 前瞻 EC)", .name_en = "DSD128 (Trellis-4 EC)",
        .short_badge = "DSD128-EC",
        .spec_zh = "客观：5.64 MHz + 前瞻 EC · 149 dB SNR · 约 58% CPU · 旗舰纯净",
        .spec_en = "Spec: 5.64 MHz + Trellis EC · 149 dB SNR · ~58% CPU · Flagship purity",
        .desc_zh = "听感：便携端 DSD 纯净度甜点天花板，兼顾极高信噪比、漆黑背景与细腻柔润的微动态。",
        .desc_en = "Sound: Flagship balance of 149 dB purity, black silence, and silky micro-dynamics."
    },
    {
        .id = OS_OUT_DSD256_CLANS, .is_dsd = 1, .dsd_osr = 256, .is_trellis = 0, .requires_native = 1,
        .base_cpu_pct = 83, .min_cpu_mhz = 1900, .rec_cpu_mode = 4, .max_eco_mode = 0,
        .name_zh = "Native DSD256 (CLANS-7 · 11.29MHz)", .name_en = "Native DSD256 (CLANS-7 · 11.29MHz)",
        .short_badge = "DSD256",
        .spec_zh = "客观：11.29 MHz 原生 DSD_U32 直驱 · >150 dB SNR · 约 83% CPU",
        .spec_en = "Spec: 11.29 MHz Native DSD_U32 · >150 dB SNR · ~83% CPU",
        .desc_zh = "听感：绕过 DoP 封装以原生四倍速直驱 DAC，极高频延伸最宽松自然，细节密度拉满。",
        .desc_en = "Sound: Pure native 4x DSD direct drive; most effortless treble extension and fine texture."
    }
};

static const OsFilterMeta FILTER_TABLE[OS_FLT_COUNT] = {
    /* ==== 鲜明风格组 (一耳可区分 · Character & Analog Styles) ==== */
    {
        .id = OS_FLT_NOS_ZOH, .group = OS_FGRP_CHAR, .dsd_only = 0,
        .stage1_dsd_mult = 4, .dsd_extra_gain = 0.84, /* -1.5 dB anti-overload safety margin */
        .cpu_pct = 3, .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "NOS 零阶模拟 (R2R 风格)", .name_en = "NOS Zero-Order Hold (R2R)",
        .short_badge = "NOS",
        .spec_zh = "客观：零振铃 · 20kHz -3.1dB 自然滚降 · 保留镜像 · 实测 3% CPU",
        .spec_en = "Spec: 0 ringing · -3.1 dB @ 20kHz roll-off · Preserves images · 3% CPU",
        .desc_zh = "听感：中频厚暖贴耳、老式 R2R / 黑胶模拟颗粒感最强，高频柔化不刺耳，盲听差异最大。",
        .desc_en = "Sound: Thick, warm midrange with vintage R2R/vinyl body and soft, glare-free treble."
    },
    {
        .id = OS_FLT_WADIA_SPLINE, .group = OS_FGRP_CHAR, .dsd_only = 0,
        .stage1_dsd_mult = 4, .dsd_extra_gain = 0.89, /* -1.0 dB margin */
        .cpu_pct = 4, .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "Wadia 时域样条 (Spline)", .name_en = "Wadia Time-Domain Spline",
        .short_badge = "Wadia",
        .spec_zh = "客观：4 点三次样条 · 冲激 ±0.09ms · 18kHz -3.1dB · 实测 4% CPU",
        .spec_en = "Spec: 4-pt cubic spline · +/-0.09 ms impulse · -3.1 dB @ 18kHz · 4% CPU",
        .desc_zh = "听感：经典老派 Hi-End CD 机韵味，比 NOS 更通透干净，比砖墙更松弛润泽，弦乐人声耐听。",
        .desc_en = "Sound: Classic Hi-End CD polish; cleaner than NOS yet looser & smoother than brickwall."
    },
    {
        .id = OS_FLT_BESSEL_IIR, .group = OS_FGRP_CHAR, .dsd_only = 0,
        .stage1_dsd_mult = 4, .dsd_extra_gain = 0.89, /* -1.0 dB margin */
        .cpu_pct = 5, .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "模拟贝塞尔 IIR (6 阶模拟)", .name_en = "Analog Bessel IIR (6th-Order)",
        .short_badge = "Bessel",
        .spec_zh = "客观：6 阶模拟 IIR · 最平坦群延迟 · 零过冲 · 19k -3dB · 实测 5% CPU",
        .spec_en = "Spec: 6th-order IIR · Flat group delay · 0 overshoot · -3dB @ 19k · 5% CPU",
        .desc_zh = "听感：模拟电路级连贯相位与温润顺滑感，彻底化解数码紧绷与颗粒毛刺，类胆缓冲/唱放味。",
        .desc_en = "Sound: Fluid analog-circuit cohesion and warmth; eliminates digital glare and edginess."
    },
    {
        .id = OS_FLT_SHORT_MP, .group = OS_FGRP_CHAR, .dsd_only = 0,
        .stage1_dsd_mult = 2, .dsd_extra_gain = 0.94, /* -0.5 dB margin */
        .cpu_pct = 10, .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "超短瞬态最小相位 (Short-MP)", .name_en = "Ultra-Short Min-Phase (Short-MP)",
        .short_badge = "ShortMP",
        .spec_zh = "客观：31 阶最小相位 · 0% 预振铃 · <0.25ms 拖尾 · 实测 10% CPU",
        .spec_en = "Spec: 31t min-phase · 0% pre-ring · <0.25 ms tail · 10% CPU",
        .desc_zh = "听感：类 HQPlayer poly-sinc-short-mp，鼓点拳拳到肉、瞬态爆发力强、结像靠前，适合流行摇滚。",
        .desc_en = "Sound: HQPlayer short-mp style; punchy drums, snappy attack & forward focus for pop/rock."
    },
    {
        .id = OS_FLT_SOFT_HF, .group = OS_FGRP_CHAR, .dsd_only = 0,
        .stage1_dsd_mult = 2, .dsd_extra_gain = 1.0,
        .cpu_pct = 12, .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "PGGB 柔和高频切趾 (Soft-HF)", .name_en = "PGGB Soft-HF Apodizing",
        .short_badge = "SoftHF",
        .spec_zh = "客观：127 阶 64-bit 高斯切趾 · 17k 平直 · 22k -99dB · 实测 12% CPU",
        .spec_en = "Spec: 127t 64-bit Gauss apod · Flat 17k · -99dB @ 22k · 12% CPU",
        .desc_zh = "听感：保留空气感同时提前削去录音 ADC 振铃与极高频刺耳毛刺，专治 CS43131 亮刺和齿音。",
        .desc_en = "Sound: Erases recording ADC ringing & tames harsh sibilance while keeping airy vocals."
    },

    /* ==== 高精度透明基准组 (High-Precision Reference) ==== */
    {
        .id = OS_FLT_SOXR_LIN, .group = OS_FGRP_REF, .dsd_only = 0,
        .stage1_dsd_mult = 2, .dsd_extra_gain = 1.0,
        .cpu_pct = 8, .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "SoXR 33-bit 线性超清 (默认透明)", .name_en = "SoXR 33-bit Linear (Default)",
        .short_badge = "SoXR33-L",
        .spec_zh = "客观：33-bit 线性相位 · 99% 极宽通带 · -180 dB 阻带 · 8% CPU",
        .spec_en = "Spec: 33-bit linear · 99% passband · -180 dB stopband · 8% CPU",
        .desc_zh = "听感：中性透明无染色，全频段定位精准且极省电，最均衡的日常高保真参考基准。",
        .desc_en = "Sound: Neutral, transparent reference with pinpoint imaging and low battery impact."
    },
    {
        .id = OS_FLT_R8B_MIN, .group = OS_FGRP_REF, .dsd_only = 0,
        .stage1_dsd_mult = 2, .dsd_extra_gain = 1.0,
        .cpu_pct = 9, .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "r8brain 64-bit 218dB 最小相位", .name_en = "r8brain 64-bit 218dB MinPh",
        .short_badge = "r8b218-M",
        .spec_zh = "客观：64-bit 双精度 · 0.5% 极陡 · -218 dB 阻带 · 0% 预振铃 · 9% CPU",
        .spec_en = "Spec: 64-bit double · 0.5% steep · -218 dB SB · 0% pre-ring · 9% CPU",
        .desc_zh = "听感：兼具超高解析与零预振铃瞬态，鼓点紧实、人声活生感强，清晰而不生硬。",
        .desc_en = "Sound: Ultra-clean resolution with zero pre-ringing for crisp attack and vivid vocals."
    },
    {
        .id = OS_FLT_R8B_LIN, .group = OS_FGRP_REF, .dsd_only = 0,
        .stage1_dsd_mult = 2, .dsd_extra_gain = 1.0,
        .cpu_pct = 9, .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "r8brain 64-bit 218dB 线性", .name_en = "r8brain 64-bit 218dB Linear",
        .short_badge = "r8b218-L",
        .spec_zh = "客观：64-bit 线性 · 0.5% 极陡 · -218 dB 阻带 · 0 dB 纹波 · 9% CPU",
        .spec_en = "Spec: 64-bit linear · 0.5% steep · -218 dB SB · 0 dB ripple · 9% CPU",
        .desc_zh = "听感：频域纯度天花板，声底漆黑丝滑、毫无音染，大编制交响与器乐层次感极佳。",
        .desc_en = "Sound: Reference spectral purity with pitch-black background and effortless layering."
    },
    {
        .id = OS_FLT_SOXR_INT, .group = OS_FGRP_REF, .dsd_only = 0,
        .stage1_dsd_mult = 2, .dsd_extra_gain = 1.0,
        .cpu_pct = 14, .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "SoXR 33-bit 混合相位 (25%)", .name_en = "SoXR 33-bit Interm Phase (25%)",
        .short_badge = "SoXR33-I",
        .spec_zh = "客观：33-bit 中间相位(25%) · -182 dB 阻带 · 大幅缩短预振铃 · 14% CPU",
        .spec_en = "Spec: 33-bit intermediate phase (25%) · -182 dB SB · 14% CPU",
        .desc_zh = "听感：介于线性与最小相位之间的黄金折中，兼顾自然开阔声场与利落瞬态，全能耐听。",
        .desc_en = "Sound: Sweet-spot blend of coherent soundstage width and crisp transient impact."
    },
    {
        .id = OS_FLT_GAUSS_XLA, .group = OS_FGRP_REF, .dsd_only = 0,
        .stage1_dsd_mult = 2, .dsd_extra_gain = 1.0,
        .cpu_pct = 18, .min_cpu_mhz = 600, .rec_cpu_mode = 1, .max_eco_mode = 2,
        .name_zh = "65K 64-bit 高斯消振 (Gauss-XLA)", .name_en = "65K 64-bit Gauss-XLA (FDL)",
        .short_badge = "Gauss65K",
        .spec_zh = "客观：65,533 阶 64-bit FDL 高斯消振 · 20kHz 全平直 · 18% CPU",
        .spec_en = "Spec: 65,533t 64-bit FDL Gauss apodizing · Flat 20kHz · 18% CPU",
        .desc_zh = "听感：类 HQPlayer poly-sinc-gauss-xla，不损失丝毫高频延伸同时消除母带振铃，自然宽松大气。",
        .desc_en = "Sound: HQPlayer gauss-xla class; organic, spacious and grain-free with full 20kHz air."
    },
    {
        .id = OS_FLT_SINC_131K, .group = OS_FGRP_REF, .dsd_only = 0,
        .stage1_dsd_mult = 2, .dsd_extra_gain = 1.0,
        .cpu_pct = 17, .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "131K 64-bit 极长 Sinc (WTA 级)", .name_en = "131K 64-bit Sinc-L / WTA",
        .short_badge = "Sinc131K",
        .spec_zh = "客观：131,073 阶 64-bit FDL · 18 Hz 刀切过渡 · 最贴近理论 Sinc · 17% CPU",
        .spec_en = "Spec: 131,073t 64-bit FDL · 18 Hz brickwall · Ideal Sinc approx · 17% CPU",
        .desc_zh = "听感：类 HQPlayer sinc-L / Chord WTA，微秒级时间精准还原，堂音残响、纵深与结像密度极致。",
        .desc_en = "Sound: HQPlayer sinc-L / Chord WTA class; holographic depth, micro-detail & exact timing."
    },

    /* ==== DSD 轻量直连 (仅 DSD 模式下可选 · 绕过重前置) ==== */
    {
        .id = OS_FLT_DSD_DIRECT, .group = OS_FGRP_DSD_BYPASS, .dsd_only = 1,
        .stage1_dsd_mult = 1, .dsd_extra_gain = 1.0,
        .cpu_pct = 4, .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "DSD 轻量直连 (绕过重前置)", .name_en = "DSD Direct Lightweight (Bypass)",
        .short_badge = "Direct",
        .spec_zh = "客观：跳过独立前置 · 仅用 DSD 内置 191 阶半带 · 最低 DSD 功耗",
        .spec_en = "Spec: Skips Stage-1 pre-filter · Built-in 191t HB only · Lowest DSD CPU",
        .desc_zh = "听感：与旧版完全一致的中性轻量直出路径，最省电且零额外延迟，适合纯听 DSD 调制味。",
        .desc_en = "Sound: Classic v1.2 lightweight neutral path; lowest power and zero extra pre-filter delay."
    }
};

const OsOutMeta *os_out_meta(OsOutMode mode) {
    if ((int)mode < 0 || mode >= OS_OUT_COUNT) mode = OS_OUT_OFF;
    return &OUT_TABLE[mode];
}

const OsFilterMeta *os_filter_meta(OsFilter filter) {
    if ((int)filter < 0 || filter >= OS_FLT_COUNT) filter = OS_FLT_SOXR_LIN;
    return &FILTER_TABLE[filter];
}

const char *os_filter_group_label(OsFilterGroup grp, int zh) {
    switch (grp) {
    case OS_FGRP_CHAR:       return zh ? "鲜明风格组 · 一耳可区分 (NOS / 样条 / 模拟IIR / 瞬态 / 柔化)" : "Character & Analog Styles (Audibly Distinct)";
    case OS_FGRP_REF:        return zh ? "高精度透明基准组 · 33-bit~64-bit 砖墙与超长 FDL" : "High-Precision Transparent Reference";
    case OS_FGRP_DSD_BYPASS: return zh ? "DSD 轻量直连 · 绕过独立前置滤波" : "DSD Lightweight Bypass";
    default:                 return "";
    }
}

const char *os_mult_label(OsMult mult, int zh) {
    switch (mult) {
    case OS_MULT_2X:  return zh ? "2x (88.2 / 96 kHz)" : "2x (88.2 / 96 kHz)";
    case OS_MULT_4X:  return zh ? "4x (176.4 / 192 kHz)" : "4x (176.4 / 192 kHz)";
    default:          return zh ? "最高整数倍 (最高 8x / 384k)" : "Max Integer (up to 8x / 384k)";
    }
}

const char *os_headroom_label(OsHeadroomMode mode, int zh) {
    switch (mode) {
    case OS_HR_OFF:       return zh ? "关闭 (0 dB 原值)" : "Off (0 dB Raw)";
    case OS_HR_STATIC:    return zh ? "静态安全裕量 (-1.5 dB)" : "Static Headroom (-1.5 dB)";
    default:              return zh ? "动态真峰值限幅 (0 dB 无损)" : "Dynamic True-Peak (0 dB)";
    }
}

const char *os_dsd_mode_label(OsDsdMode mode, int zh) {
    switch (mode) {
    case OS_DSD_MODE_DOP: return zh ? "DoP v1.1 (ALSA 封装 · 免解绑)" : "DoP v1.1 (ALSA Encap)";
    default:              return zh ? "原生 Native DSD (默认 · 直通)" : "Native DSD (Default · Direct)";
    }
}

int os_out_available_for_dac(OsOutMode mode, unsigned int dac_fmt_mask, int max_native_dsd_osr) {
    const OsOutMeta *m = os_out_meta(mode);
    if (!m->requires_native) return 1;
    if ((dac_fmt_mask & OS_DAC_FMT_NATIVE_DSD_MASK) == 0u) return 0;
    return (max_native_dsd_osr >= m->dsd_osr) ? 1 : 0;
}

int os_filter_available_for_out(OsFilter filter, OsOutMode out_mode) {
    const OsFilterMeta *fm = os_filter_meta(filter);
    const OsOutMeta *om = os_out_meta(out_mode);
    if (fm->dsd_only && !om->is_dsd) return 0;
    return 1;
}

OsFilter os_normalize_filter_for_out(OsFilter filter, OsOutMode out_mode) {
    if ((int)filter < 0 || filter >= OS_FLT_COUNT) filter = OS_FLT_SOXR_LIN;
    if (!os_filter_available_for_out(filter, out_mode)) return OS_FLT_SOXR_LIN;
    return filter;
}

void os_combo_power_req(OsOutMode out_mode, OsFilter filter,
                        int *out_min_mhz, int *out_rec_cpu_mode, int *out_max_eco_mode) {
    int min_mhz = 0, rec_cpu = 0, max_eco = 3;
    const OsOutMeta *om = os_out_meta(out_mode);
    const OsFilterMeta *fm = os_filter_meta(os_normalize_filter_for_out(filter, out_mode));

    if (out_mode == OS_OUT_OFF) {
        min_mhz = 0; rec_cpu = 0; max_eco = 3;
    } else if (!om->is_dsd) {
        /* PCM mode: governed purely by the pre-filter's measured requirement */
        min_mhz = fm->min_cpu_mhz;
        rec_cpu = fm->rec_cpu_mode;
        max_eco = fm->max_eco_mode;
    } else {
        /* DSD mode: base DSD modulator cost + Stage-1 delta (replacing 191t HB saves ~4%) */
        int extra_pct = fm->cpu_pct - 4;
        if (extra_pct < 0) extra_pct = 0;
        int total_pct = om->base_cpu_pct + extra_pct;

        min_mhz = om->min_cpu_mhz;
        rec_cpu = om->rec_cpu_mode;
        max_eco = om->max_eco_mode;

        if (total_pct >= 55) {
            if (min_mhz < 1900) { min_mhz = 1900; rec_cpu = 4; max_eco = 0; }
        } else if (total_pct >= 42) {
            if (min_mhz < 1600) { min_mhz = 1600; rec_cpu = 0; max_eco = 0; }
        } else if (total_pct >= 32) {
            if (min_mhz < 1200) { min_mhz = 1200; rec_cpu = 3; max_eco = 0; }
        } else if (total_pct >= 24) {
            if (min_mhz < 816)  { min_mhz = 816;  rec_cpu = 2; max_eco = 1; }
        }
    }

    if (out_min_mhz)      *out_min_mhz = min_mhz;
    if (out_rec_cpu_mode) *out_rec_cpu_mode = rec_cpu;
    if (out_max_eco_mode) *out_max_eco_mode = max_eco;
}

void os_combo_badge(OsOutMode out_mode, OsFilter filter, char *buf, size_t sz) {
    if (!buf || sz == 0) return;
    if (out_mode == OS_OUT_OFF) {
        buf[0] = '\0';
        return;
    }
    filter = os_normalize_filter_for_out(filter, out_mode);
    const OsOutMeta *om = os_out_meta(out_mode);
    const OsFilterMeta *fm = os_filter_meta(filter);
    if (!om->is_dsd) {
        snprintf(buf, sz, "%s", fm->short_badge);
    } else if (filter == OS_FLT_DSD_DIRECT) {
        snprintf(buf, sz, "%s", om->short_badge);
    } else {
        snprintf(buf, sz, "%s>%s", fm->short_badge, om->short_badge);
    }
}

void os_migrate_legacy_algo(int legacy_algo, OsOutMode *out_mode, OsFilter *out_filter) {
    OsOutMode om = OS_OUT_OFF;
    OsFilter  fl = OS_FLT_SOXR_LIN;
    switch (legacy_algo) {
    case 0:  om = OS_OUT_OFF;            fl = OS_FLT_SOXR_LIN;   break;
    case 1:  om = OS_OUT_PCM;            fl = OS_FLT_SOXR_LIN;   break;
    case 2:  om = OS_OUT_PCM;            fl = OS_FLT_R8B_MIN;    break;
    case 3:  om = OS_OUT_PCM;            fl = OS_FLT_R8B_LIN;    break;
    case 4:  om = OS_OUT_PCM;            fl = OS_FLT_SOXR_INT;   break;
    case 5:  om = OS_OUT_PCM;            fl = OS_FLT_SINC_131K;  break;
    case 6:  om = OS_OUT_PCM;            fl = OS_FLT_GAUSS_XLA;  break;
    case 7:  om = OS_OUT_DSD64_CLANS;    fl = OS_FLT_DSD_DIRECT; break;
    case 8:  om = OS_OUT_DSD64_TRELLIS;  fl = OS_FLT_DSD_DIRECT; break;
    case 9:  om = OS_OUT_DSD128_CLANS;   fl = OS_FLT_DSD_DIRECT; break;
    case 10: om = OS_OUT_DSD128_TRELLIS; fl = OS_FLT_DSD_DIRECT; break;
    case 11: om = OS_OUT_DSD256_CLANS;   fl = OS_FLT_DSD_DIRECT; break;
    default: om = OS_OUT_OFF;            fl = OS_FLT_SOXR_LIN;   break;
    }
    if (out_mode)   *out_mode = om;
    if (out_filter) *out_filter = fl;
}

static unsigned int pick_best_native_dsd_fmt(unsigned int mask) {
    if (mask & OS_DAC_FMT_DSD_U32_BE) return OS_DAC_FMT_DSD_U32_BE;
    if (mask & OS_DAC_FMT_DSD_U32_LE) return OS_DAC_FMT_DSD_U32_LE;
    if (mask & OS_DAC_FMT_DSD_U16_BE) return OS_DAC_FMT_DSD_U16_BE;
    if (mask & OS_DAC_FMT_DSD_U16_LE) return OS_DAC_FMT_DSD_U16_LE;
    return 0u;
}

static int rate_supported(const int *rates, int n, int r) {
    for (int i = 0; i < n; i++) {
        if (rates[i] == r) return 1;
    }
    return 0;
}

static int pick_native_fallback(int src_rate, const int *rates, int n, int native_rate, int def_rate) {
    if (!rates || n <= 0) return def_rate;
    if (!native_rate || src_rate <= 0) {
        if (rate_supported(rates, n, 48000)) return 48000;
        if (rate_supported(rates, n, 44100)) return 44100;
        return rates[0];
    }
    if (rate_supported(rates, n, src_rate)) return src_rate;
    for (int i = 0; i < n; i++) {
        if (rates[i] > src_rate && (rates[i] % src_rate) == 0) return rates[i];
    }
    if (rate_supported(rates, n, 48000)) return 48000;
    if (rate_supported(rates, n, 44100)) return 44100;
    int best = rates[0], diff = abs(best - src_rate);
    for (int i = 1; i < n; i++) {
        int d = abs(rates[i] - src_rate);
        if (d < diff) { diff = d; best = rates[i]; }
    }
    return best;
}

void os_plan_target_v2(int src_rate, OsOutMode out_mode, OsFilter filter,
                       OsMult mult, OsDsdMode dsd_mode,
                       const int *dac_rates, int num_dac_rates,
                       unsigned int dac_fmt_mask, int max_native_dsd_osr,
                       int sw_vol_fallback,
                       int native_rate, int default_rate,
                       OsPlan *out_plan) {
    if (!out_plan) return;
    memset(out_plan, 0, sizeof(*out_plan));
    if (default_rate < 8000) default_rate = 48000;

    if (!dac_rates || num_dac_rates <= 0 || out_mode == OS_OUT_OFF) {
        int r = pick_native_fallback(src_rate, dac_rates, num_dac_rates, native_rate, default_rate);
        out_plan->target_rate = r;
        out_plan->swr_rate = r;
        out_plan->factor = 1;
        out_plan->eff_out = OS_OUT_OFF;
        out_plan->eff_filter = os_normalize_filter_for_out(filter, OS_OUT_PCM);
        return;
    }

    const OsOutMeta *m = os_out_meta(out_mode);
    filter = os_normalize_filter_for_out(filter, out_mode);

    if (m->is_dsd) {
        unsigned int nfmt = pick_best_native_dsd_fmt(dac_fmt_mask);
        int is_usbraw = ((dac_fmt_mask & OS_DAC_FMT_DSD_USBRAW) != 0u);
        int nat_ok = (nfmt != 0u && max_native_dsd_osr >= m->dsd_osr);
        int can_24_32 = (dac_fmt_mask == 0u) || ((dac_fmt_mask & (OS_DAC_FMT_S32 | OS_DAC_FMT_S24)) != 0u);
        int prefer_native = (dsd_mode != OS_DSD_MODE_DOP) || m->requires_native;

        if (prefer_native && nat_ok) {
            int bpw = (nfmt == OS_DAC_FMT_DSD_U32_BE || nfmt == OS_DAC_FMT_DSD_U32_LE) ? 32 : 16;
            out_plan->target_rate = (44100 * m->dsd_osr) / bpw;
            out_plan->swr_rate = 44100;
            out_plan->factor = m->dsd_osr;
            out_plan->is_native_dsd = 1;
            out_plan->native_dsd_fmt = nfmt | (is_usbraw ? OS_DAC_FMT_DSD_USBRAW : 0u);
            out_plan->eff_out = out_mode;
            out_plan->eff_filter = filter;
            return;
        }
        if (!sw_vol_fallback && can_24_32 && !m->requires_native) {
            if (m->dsd_osr == 128 && rate_supported(dac_rates, num_dac_rates, 352800)) {
                out_plan->target_rate = 352800;
                out_plan->swr_rate = 44100;
                out_plan->factor = 128;
                out_plan->is_dop = 1;
                out_plan->eff_out = out_mode;
                out_plan->eff_filter = filter;
                return;
            }
            if (rate_supported(dac_rates, num_dac_rates, 176400)) {
                out_plan->target_rate = 176400;
                out_plan->swr_rate = 44100;
                out_plan->factor = 64;
                out_plan->is_dop = 1;
                out_plan->eff_out = m->is_trellis ? OS_OUT_DSD64_TRELLIS : OS_OUT_DSD64_CLANS;
                out_plan->eff_filter = filter;
                return;
            }
        }
        if (nat_ok) {
            int bpw = (nfmt == OS_DAC_FMT_DSD_U32_BE || nfmt == OS_DAC_FMT_DSD_U32_LE) ? 32 : 16;
            out_plan->target_rate = (44100 * m->dsd_osr) / bpw;
            out_plan->swr_rate = 44100;
            out_plan->factor = m->dsd_osr;
            out_plan->is_native_dsd = 1;
            out_plan->native_dsd_fmt = nfmt | (is_usbraw ? OS_DAC_FMT_DSD_USBRAW : 0u);
            out_plan->eff_out = out_mode;
            out_plan->eff_filter = filter;
            return;
        }
        /* Graceful fallback to PCM oversampling with the user's chosen pre-filter */
        out_mode = OS_OUT_PCM;
        filter = os_normalize_filter_for_out(filter, OS_OUT_PCM);
    }

    int want_mult = (mult == OS_MULT_2X) ? 2 : (mult == OS_MULT_4X) ? 4 : 8;
    int base = (src_rate > 0) ? src_rate : 44100;

    for (int k = want_mult; k >= 2; k >>= 1) {
        int cand = base * k;
        if (cand <= 384000 && rate_supported(dac_rates, num_dac_rates, cand)) {
            out_plan->target_rate = cand;
            out_plan->swr_rate = base;
            out_plan->factor = k;
            out_plan->eff_out = OS_OUT_PCM;
            out_plan->eff_filter = filter;
            return;
        }
    }

    int alt_base = ((base % 44100) == 0) ? 44100 : 48000;
    if (base <= 48000) {
        int fallback_base = (alt_base == 44100) ? 48000 : 44100;
        for (int k = want_mult; k >= 2; k >>= 1) {
            int cand = fallback_base * k;
            if (cand <= 384000 && rate_supported(dac_rates, num_dac_rates, cand)) {
                out_plan->target_rate = cand;
                out_plan->swr_rate = fallback_base;
                out_plan->factor = k;
                out_plan->eff_out = OS_OUT_PCM;
                out_plan->eff_filter = filter;
                return;
            }
        }
    }

    int r = pick_native_fallback(src_rate, dac_rates, num_dac_rates, native_rate, default_rate);
    out_plan->target_rate = r;
    out_plan->swr_rate = r;
    out_plan->factor = 1;
    out_plan->eff_out = OS_OUT_OFF;
    out_plan->eff_filter = filter;
}

/* ---- Two-Stage Oversampling Instance Lifecycle ---- */

struct OsContext {
    OsOutMode     out_mode;
    OsFilter      filter;
    int           factor;          /* 2/4/8 for PCM; 64/128/256 for DSD */
    int           stage1_mult;     /* 1 (DSD Direct), 2, 4, or 8 */
    int           headroom_mode;
    unsigned int  native_dsd_fmt;

    /* Stage 1 (exactly one active, or none for DSD Direct) */
    OsCharFilter *char1;
    OsFdl2x      *fdl1;
    OsSoxr       *soxr;
    OsR8b        *r8b;

    /* Stage 2A (PCM post half-band stages when Stage 1 outputs 2x and target factor > 2) */
    OsFirStage   *stage2;          /* 2x -> 4x 63-tap high-precision HB */
    OsFirStage   *stage3;          /* 4x -> 8x 39-tap high-precision HB */
    OsLimiter    *limiter;         /* Dynamic Look-Ahead True-Peak ISP Limiter */

    /* Stage 2B (1-bit DSD modulator) */
    OsDsdMod     *dsd;

    /* Scratch buffers */
    float        *tmp1;
    int           tmp1_cap;
    float        *tmp2;
    int           tmp2_cap;
};

static int ensure_tmp1(OsContext *ctx, int frames) {
    if (frames <= ctx->tmp1_cap) return 1;
    int ncap = ctx->tmp1_cap ? ctx->tmp1_cap : 8192;
    while (ncap < frames) ncap *= 2;
    float *nb = realloc(ctx->tmp1, (size_t)ncap * 2u * sizeof(float));
    if (!nb) return 0;
    ctx->tmp1 = nb;
    ctx->tmp1_cap = ncap;
    return 1;
}

static int ensure_tmp2(OsContext *ctx, int frames) {
    if (frames <= ctx->tmp2_cap) return 1;
    int ncap = ctx->tmp2_cap ? ctx->tmp2_cap : 8192;
    while (ncap < frames) ncap *= 2;
    float *nb = realloc(ctx->tmp2, (size_t)ncap * 2u * sizeof(float));
    if (!nb) return 0;
    ctx->tmp2 = nb;
    ctx->tmp2_cap = ncap;
    return 1;
}

static int char_kind_from_filter(OsFilter filter) {
    switch (filter) {
    case OS_FLT_NOS_ZOH:      return OS_CHAR_NOS;
    case OS_FLT_WADIA_SPLINE: return OS_CHAR_WADIA;
    case OS_FLT_BESSEL_IIR:   return OS_CHAR_BESSEL;
    case OS_FLT_SHORT_MP:     return OS_CHAR_SHORT_MP;
    case OS_FLT_SOFT_HF:      return OS_CHAR_SOFT_HF;
    default:                  return -1;
    }
}

static int init_stage1(OsContext *ctx, OsFilter filter, int req_factor, double gain) {
    int ckind = char_kind_from_filter(filter);
    if (ckind >= 0) {
        ctx->char1 = os_char_create(ckind, req_factor, gain);
        if (!ctx->char1) return 0;
        ctx->stage1_mult = os_char_factor(ctx->char1);
        return 1;
    }
    if (filter == OS_FLT_SOXR_LIN || filter == OS_FLT_SOXR_INT) {
        int pm = (filter == OS_FLT_SOXR_INT) ? 1 : 0;
        ctx->soxr = os_soxr_create(req_factor, pm, gain);
        if (!ctx->soxr) return 0;
        ctx->stage1_mult = req_factor;
        return 1;
    }
    if (filter == OS_FLT_R8B_LIN || filter == OS_FLT_R8B_MIN) {
        int mp = (filter == OS_FLT_R8B_MIN) ? 1 : 0;
        ctx->r8b = os_r8b_create(req_factor, mp, gain);
        if (!ctx->r8b) return 0;
        ctx->stage1_mult = req_factor;
        return 1;
    }
    if (filter == OS_FLT_GAUSS_XLA || filter == OS_FLT_SINC_131K) {
        int fdl_mode = (filter == OS_FLT_SINC_131K) ? 1 : 0;
        ctx->fdl1 = os_fdl2x_create(fdl_mode, gain);
        if (!ctx->fdl1) return 0;
        ctx->stage1_mult = 2;
        return 1;
    }
    return 0;
}

OsContext *os_create_v2(OsOutMode out_mode, OsFilter filter, int base_rate, int factor,
                        int headroom_mode, unsigned int native_dsd_fmt) {
    if (out_mode == OS_OUT_OFF || factor <= 1) return NULL;
    if (base_rate < 8000) base_rate = 44100;
    filter = os_normalize_filter_for_out(filter, out_mode);

    const OsOutMeta *om = os_out_meta(out_mode);
    const OsFilterMeta *fm = os_filter_meta(filter);

    OsContext *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->out_mode = out_mode;
    ctx->filter = filter;
    ctx->factor = factor;
    ctx->headroom_mode = headroom_mode;
    ctx->native_dsd_fmt = native_dsd_fmt;

    if (om->is_dsd) {
        int s1_mult = 1;
        if (filter != OS_FLT_DSD_DIRECT) {
            if (!init_stage1(ctx, filter, fm->stage1_dsd_mult, 1.0)) {
                os_destroy(ctx);
                return NULL;
            }
            s1_mult = ctx->stage1_mult;
        } else {
            ctx->stage1_mult = 1;
        }
        ctx->dsd = os_dsd_create_v2(om->dsd_osr, om->is_trellis,
                                    native_dsd_fmt & OS_DAC_FMT_NATIVE_DSD_MASK,
                                    s1_mult, fm->dsd_extra_gain);
        if (!ctx->dsd) {
            os_destroy(ctx);
            return NULL;
        }
        return ctx;
    }

    /* PCM mode */
    if (factor != 2 && factor != 4 && factor != 8) {
        free(ctx);
        return NULL;
    }
    double gain = (headroom_mode == OS_HR_STATIC) ? 0.84139514 : 1.0;
    if (!init_stage1(ctx, filter, factor, gain)) {
        os_destroy(ctx);
        return NULL;
    }

    /* If Stage 1 outputs 2x (Short-MP, Soft-HF, Gauss65K, Sinc131K) and factor > 2, add clean HB stages */
    if (ctx->stage1_mult == 2) {
        if (factor >= 4) {
            ctx->stage2 = os_fir_create_hb(63, 17.5, 1.0);
            if (!ctx->stage2) { os_destroy(ctx); return NULL; }
        }
        if (factor >= 8) {
            ctx->stage3 = os_fir_create_hb(39, 15.5, 1.0);
            if (!ctx->stage3) { os_destroy(ctx); return NULL; }
        }
    }

    if (headroom_mode == OS_HR_TRUE_PEAK) {
        ctx->limiter = os_limiter_create(base_rate * factor);
        if (!ctx->limiter) { os_destroy(ctx); return NULL; }
    }
    return ctx;
}

void os_destroy(OsContext *ctx) {
    if (!ctx) return;
    os_char_destroy(ctx->char1);
    os_fdl2x_destroy(ctx->fdl1);
    os_soxr_destroy(ctx->soxr);
    os_r8b_destroy(ctx->r8b);
    os_fir_destroy(ctx->stage2);
    os_fir_destroy(ctx->stage3);
    os_dsd_destroy(ctx->dsd);
    os_limiter_destroy(ctx->limiter);
    free(ctx->tmp1);
    free(ctx->tmp2);
    free(ctx);
}

void os_reset(OsContext *ctx) {
    if (!ctx) return;
    if (ctx->char1)   os_char_reset(ctx->char1);
    if (ctx->fdl1)    os_fdl2x_reset(ctx->fdl1);
    if (ctx->soxr)    os_soxr_reset(ctx->soxr);
    if (ctx->r8b)     os_r8b_reset(ctx->r8b);
    if (ctx->stage2)  os_fir_reset(ctx->stage2);
    if (ctx->stage3)  os_fir_reset(ctx->stage3);
    if (ctx->dsd)     os_dsd_reset(ctx->dsd);
    if (ctx->limiter) os_limiter_reset(ctx->limiter);
}

static int stage1_max_out(const OsContext *ctx, int in_frames) {
    if (ctx->char1) return in_frames * ctx->stage1_mult + 64;
    if (ctx->soxr)  return os_soxr_max_out(ctx->soxr, in_frames);
    if (ctx->r8b)   return os_r8b_max_out(ctx->r8b, in_frames);
    if (ctx->fdl1)  return os_fdl2x_max_out(ctx->fdl1, in_frames);
    return in_frames;
}

int os_max_output_frames(const OsContext *ctx, int in_frames) {
    if (!ctx) return in_frames;
    if (ctx->dsd) {
        if (ctx->stage1_mult <= 1) return os_dsd_max_out(ctx->dsd, in_frames);
        int s1_max = stage1_max_out(ctx, in_frames);
        int eq_1x = (s1_max + ctx->stage1_mult - 1) / ctx->stage1_mult;
        return os_dsd_max_out(ctx->dsd, eq_1x) + 64;
    }
    int lim_pad = ctx->limiter ? (os_limiter_delay(ctx->limiter) + 64) : 0;
    int s1 = stage1_max_out(ctx, in_frames);
    int mul = (ctx->stage1_mult > 0) ? (ctx->factor / ctx->stage1_mult) : 1;
    if (mul < 1) mul = 1;
    return s1 * mul + 256 + lim_pad;
}

static int run_stage1_process(OsContext *ctx, const float *in_stereo, int in_frames,
                              float *dst, int dst_cap) {
    if (ctx->char1) return os_char_process(ctx->char1, in_stereo, in_frames, dst, dst_cap);
    if (ctx->soxr)  return os_soxr_process(ctx->soxr, in_stereo, in_frames, dst, dst_cap);
    if (ctx->r8b)   return os_r8b_process(ctx->r8b, in_stereo, in_frames, dst, dst_cap);
    if (ctx->fdl1)  return os_fdl2x_process(ctx->fdl1, in_stereo, in_frames, dst, dst_cap);
    return 0;
}

static int run_stage1_flush(OsContext *ctx, float *dst, int dst_cap) {
    if (ctx->char1) return os_char_flush(ctx->char1, dst, dst_cap);
    if (ctx->soxr)  return os_soxr_flush(ctx->soxr, dst, dst_cap);
    if (ctx->r8b)   return os_r8b_flush(ctx->r8b, dst, dst_cap);
    if (ctx->fdl1)  return os_fdl2x_flush(ctx->fdl1, dst, dst_cap);
    return 0;
}

static int run_pcm_post_stages(OsContext *ctx, const float *s1_out, int n_s1,
                               float *out_buf, int out_cap_frames) {
    if (n_s1 <= 0) return 0;
    if (ctx->stage1_mult == ctx->factor) {
        int n = (n_s1 > out_cap_frames) ? out_cap_frames : n_s1;
        memcpy(out_buf, s1_out, (size_t)n * 2u * sizeof(float));
        return n;
    }
    if (ctx->factor == 4) {
        if (n_s1 * 2 > out_cap_frames) n_s1 = out_cap_frames / 2;
        if (n_s1 <= 0) return 0;
        return os_fir_process(ctx->stage2, s1_out, n_s1, out_buf);
    }
    /* stage1_mult == 2, factor == 8 */
    if (!ensure_tmp2(ctx, n_s1 * 2)) return 0;
    int n4 = os_fir_process(ctx->stage2, s1_out, n_s1, ctx->tmp2);
    if (n4 * 2 > out_cap_frames) n4 = out_cap_frames / 2;
    if (n4 <= 0) return 0;
    return os_fir_process(ctx->stage3, ctx->tmp2, n4, out_buf);
}

int os_process(OsContext *ctx, const float *in_stereo, int in_frames,
               float *out_buf, int out_cap_frames) {
    if (!ctx || !in_stereo || in_frames <= 0 || !out_buf || out_cap_frames <= 0) return 0;

    if (ctx->dsd) {
        if (ctx->stage1_mult <= 1) {
            return os_dsd_process(ctx->dsd, in_stereo, in_frames, (int32_t *)out_buf, out_cap_frames);
        }
        int s1_need = stage1_max_out(ctx, in_frames);
        if (!ensure_tmp1(ctx, s1_need)) return 0;
        int n_s1 = run_stage1_process(ctx, in_stereo, in_frames, ctx->tmp1, ctx->tmp1_cap);
        if (n_s1 <= 0) return 0;
        return os_dsd_process(ctx->dsd, ctx->tmp1, n_s1, (int32_t *)out_buf, out_cap_frames);
    }

    int out_n = 0;
    if (ctx->stage1_mult == ctx->factor) {
        out_n = run_stage1_process(ctx, in_stereo, in_frames, out_buf, out_cap_frames);
    } else {
        int s1_need = stage1_max_out(ctx, in_frames);
        if (!ensure_tmp1(ctx, s1_need)) return 0;
        int n_s1 = run_stage1_process(ctx, in_stereo, in_frames, ctx->tmp1, ctx->tmp1_cap);
        out_n = run_pcm_post_stages(ctx, ctx->tmp1, n_s1, out_buf, out_cap_frames);
    }

    if (out_n > 0 && ctx->limiter) {
        out_n = os_limiter_process(ctx->limiter, out_buf, out_n);
    }
    return out_n;
}

int os_flush(OsContext *ctx, float *out_buf, int out_cap_frames) {
    if (!ctx || !out_buf || out_cap_frames <= 0) return 0;

    if (ctx->dsd) {
        int32_t *dst32 = (int32_t *)out_buf;
        int total = 0;
        if (ctx->stage1_mult > 1) {
            int cap_s1 = ctx->fdl1 ? 131072 : 4096;
            if (ensure_tmp1(ctx, cap_s1)) {
                int n_s1 = run_stage1_flush(ctx, ctx->tmp1, ctx->tmp1_cap);
                int off = 0;
                while (off < n_s1 && total < out_cap_frames) {
                    int chunk = n_s1 - off;
                    if (chunk > 2048) chunk = 2048;
                    int got = os_dsd_process(ctx->dsd, ctx->tmp1 + (size_t)off * 2u, chunk,
                                             dst32 + (size_t)total * 2u, out_cap_frames - total);
                    total += got;
                    off += chunk;
                }
            }
        }
        if (total < out_cap_frames) {
            total += os_dsd_flush(ctx->dsd, dst32 + (size_t)total * 2u, out_cap_frames - total);
        }
        return total;
    }

    int out_n = 0;
    if (ctx->stage1_mult == ctx->factor) {
        out_n = run_stage1_flush(ctx, out_buf, out_cap_frames);
    } else {
        int cap_s1 = ctx->fdl1 ? 131072 : 4096;
        if (ensure_tmp1(ctx, cap_s1)) {
            int n_s1 = run_stage1_flush(ctx, ctx->tmp1, ctx->tmp1_cap);
            out_n = run_pcm_post_stages(ctx, ctx->tmp1, n_s1, out_buf, out_cap_frames);
        }
    }

    if (ctx->limiter) {
        if (out_n > 0) {
            out_n = os_limiter_process(ctx->limiter, out_buf, out_n);
        }
        int rem_cap = out_cap_frames - out_n;
        if (rem_cap > 0) {
            int fl = os_limiter_flush(ctx->limiter, out_buf + (size_t)out_n * 2u, rem_cap);
            out_n += fl;
        }
    }
    return out_n;
}
