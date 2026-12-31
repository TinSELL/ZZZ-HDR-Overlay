# ZZZ HDR Overlay v3.0.0 (Win10 / Win11 Zero-Injection Real-Time scRGB HDR)

**English** | [简体中文](README.zh-CN.md)

A lightweight, **zero-injection** real-time SDR → HDR10 / scRGB overlay designed for **Windows 10 / Windows 11**, activating automatically when **Zenless Zone Zero** (CN / Global / JP clients) runs in borderless fullscreen.

On **Windows 10**, both NVIDIA RTX HDR and Windows Auto HDR are blocked by WDDM 3.1 OS requirements, while DLL-injection tools (such as Special K, ReShade, or RenoDX) inject into the game process and carry anti-cheat risks. This project relies solely on official Microsoft APIs — **Windows Graphics Capture (WGC) + Direct3D 11 + DirectComposition** — without ever touching the game process, outputting true 16-bit FP16 scRGB linear HDR.

---

## Key Features

- **Zero Process Injection & Anti-Cheat Safe**: No DLL injection, no game file modifications, and no `OpenProcess` calls. It only inspects the foreground window title and bounds, passing the window handle to DWM via WGC.
- **End-to-End 16-Bit FP16 scRGB Pipeline**: 4-buffer single-window WGC FP16 capture → real-time HLSL perceptual inverse tone mapping → 3-buffer DirectComposition FP16 scRGB click-through overlay.
- **100% Native Mouse & Cursor Pass-Through**: Uses `WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP` alongside `IsCursorCaptureEnabled(false)` for OS-level input pass-through, preserving in-game 3D camera cursor hiding, menu cursors, and native input latency.
- **Dedicated Non-Preemptive Render Thread**: Decouples the render loop from Win32 message/hotkey/file-I/O handling, with `ID3D10Multithread` protection, 1-frame Hold-Prev retention to prevent texture read/write races, gentle `SetGPUThreadPriority(1)` (never preempting the game's D3D12 queues on WDDM 2.7), clean Alt-Tab WGC shutdown when idle, and non-blocking `Present(0, 0)`.
- **Low-Overhead 60 Hz Adaptive Multi-Pass GPU Subtitle Analyzer**: Runs a dedicated resolution-independent `320×180` 4-pass GPU pipeline (overlapping tile features → one-sided horizontal text-line support → scoped vertical dark-margin framing & ~250px wide pitch-black cutscene check → confidence-weighted envelope dilation) at an adaptive 60 Hz cadence (~80% fewer RT switches on 240–360 Hz displays) while evaluating pixel-exact glyph strokes at full native FPS in `PSMain`. Locks onto dialogue lines, speaker names, and bold multi-line black-screen cutscenes with **100% uniform brightness and zero edge gradients**, while strictly isolating borders, black backgrounds (`0.000 nits`), and 3D characters (`0%` leak). Includes MiniLED dark-box dimming compensation and a live mask preview (`Ctrl + Alt + M`).
- **Live Split-Screen Comparison & Hotkey Tuning**: Adjust all parameters in real time in-game with automatic persistence to `config.ini`.

---

## Requirements

1. **OS**: Windows 10 2004 (Build 19041) or later, or Windows 11 (64-bit).
2. **Display**: An HDR-capable monitor with **Use HDR** enabled in Windows Display Settings (`Win + Alt + B`).
3. **Game Display Mode**: Must be set to **Borderless Windowed (Borderless Fullscreen)** matching your primary monitor resolution (an overlay cannot sit above exclusive fullscreen).

---

## Quick Start

### Option 1: Prebuilt Binary (Releases)
1. Download `ZZZ_HDR_Overlay.exe` and `run.bat` (optionally copy `config.example.ini` to `config.ini`).
2. Double-click `run.bat` to launch; move the console window to a secondary display or minimize it.
3. Switch back to Zenless Zone Zero in borderless fullscreen — the overlay activates automatically and hides whenever you Alt-Tab to the desktop.

### Option 2: Build from Source
Requires **Visual Studio 2022 (or Build Tools)** with the **Desktop development with C++** workload and **Windows 10/11 SDK**.

Run:
```bat
build.bat
```
This builds a standalone `ZZZ_HDR_Overlay.exe` with no external runtime dependencies in the current directory.

---

## In-Game Hotkeys (Live & Auto-Saved)

| Hotkey | Action |
| :--- | :--- |
| `Ctrl + Alt + S` | **Split-screen comparison** (left: original SDR / right: real-time HDR) |
| `Ctrl + Alt + H` | Toggle HDR overlay on / off |
| `Ctrl + Alt + P` | Cycle through 4 built-in presets |
| `Ctrl + Alt + ↑ / ↓` | Peak brightness `±100 nits` (range `300 ~ 1400`) |
| `Ctrl + Alt + ← / →` | Paper white `±20 nits` (range `100 ~ 380`) |
| `Ctrl + Alt + [ / ]` | Color saturation `±5%` (range `70% ~ 145%`) |
| `Ctrl + Alt + 1 / 2` | Gamma contrast `±0.02` (range `1.90 ~ 2.50`) |
| `Ctrl + Alt + 3 / 4` | Highlight rolloff `rolloff_p` `±0.10` (range `1.20 ~ 3.80`) |
| `Ctrl + Alt + 5 / 6` | Edge-preserving debanding `deband` `±0.10` (range `0.00 ~ 1.00`) |
| `Ctrl + Alt + 7 / 8` | Chromatic highlight boost `color_boost` `±0.05` (range `0.00 ~ 0.80`) |
| `Ctrl + Alt + 9 / 0` | Subtitle & dialogue-box text boost `subtitle_boost` `±0.05` (range `0.00 ~ 1.00`, includes MiniLED dark-box dimming compensation) |
| `Ctrl + Alt + M` | Toggle live subtitle/dialogue text mask preview (cyan highlight) |
| `Ctrl + Alt + V` | Toggle present sync mode (`0`: non-blocking immediate [default] / `1`: VSync) |
| `Ctrl + Alt + F` | Toggle real-time FPS & 4-stage latency breakdown (`wait / draw / pres / close`) |
| `Ctrl + Alt + R` | Reset parameters to the current preset's defaults |
| `Ctrl + Alt + Q` | Exit cleanly and remove the overlay |

---

## Parameters & Default Preset

Built-in Preset 1 (default, matching [config.example.ini](config.example.ini)):

```ini
preset=0
peak_nits=500.0
paper_white=300.0
rolloff_p=3.800
gamma=2.200
saturation=1.200
deband=0.500
color_boost=0.000
subtitle_boost=0.500
sync=0
```

- **`peak_nits`**: Soft-rolloff HDR peak ceiling in nits. Tune to match your monitor's peak capability and personal comfort.
- **`paper_white`**: Baseline luminance for diffuse scene content and UI elements.
- **`rolloff_p`**: Highlight expansion exponent. Higher values suppress large bright surfaces/UI from blowing out and concentrate peak luminance in specular highlights; lower values yield a smoother, brighter mid-to-high transition.
- **`gamma`**: Pure power-law dark decoding curve that eliminates the washed-out sRGB black floor under Windows HDR.
- **`subtitle_boost`**: Morphologically detects text strokes inside dark dialogue boxes, cutscene strips, and outlined subtitles (keeping pure black backgrounds at `0.000 nits` and leaving 3D scenes untouched), lifting dim cutscene subtitles and unlocking panel EDID peak headroom on pitch-black boxes to counteract MiniLED local dimming suppression. Press `Ctrl + Alt + M` to preview the exact detected mask in real time.
- **`deband`**: 4-neighbor edge-preserving micro-debanding. At `0.00`, the shader skips neighbor taps via `[branch]` for maximum sharpness and lowest memory bandwidth.
- **`color_boost`**: Blends the maximum RGB channel into the highlight expansion driver to amplify saturated elemental/combat VFX (Ice, Electric, Fire, Ether).

---

## Changelog

### v3.0.0
- **Rebuilt Subtitle & Cutscene Text Recognition (`SubtitleAnalyzer`)**: Replaced global dark lifting (`shadow_lift`) with a dedicated resolution-independent `320×180` 4-pass GPU region analyzer + 1-tap full-res font-stroke boost (`subtitle_boost`, backward-compatible with `shadow_lift` in existing `config.ini`).
- **100% Uniform Glyphs, Zero Character/Border Leak**: Overlapping `±4.5 px` subgrid sampling catches tile-aligned thin strokes, one-sided horizontal/vertical dark-box support eliminates first-character and speaker-tab edge gradients, ~250 px wide pitch-black margin framing ensures uniform bold multi-line cutscene text, and scoped spatial gates + local dark-backdrop checks keep 3D characters, borders, and pure black backgrounds untouched (`0%` leak).
- **MiniLED Dark-Box Compensation & Live Mask Preview**: Unlocks display EDID peak headroom strictly on detected glyphs inside pitch-black boxes, and adds `Ctrl + Alt + M` for real-time cyan mask preview.
- **60 Hz Adaptive Analysis & Non-Preemptive Frame Pacing**: Runs the 4-pass region analyzer at an adaptive 60 Hz cadence (~80% fewer RT switches on high-refresh displays) with `PS_TextVert` 3D early-reject, lowers GPU thread priority (`7 → 1`) to avoid preempting the game's D3D12 queues on WDDM 2.7, auto-sleeps WGC after 3s idle on desktop, and upgrades `Ctrl + Alt + F` to non-blocking 2s summaries with kernel `sysDt` attribution.
- **Bilingual Documentation**: Default English `README.md` with one-click switcher to `README.zh-CN.md`; updated Preset 1 default to `deband=0.500`, `subtitle_boost=0.500`.

---

## Disclaimer

This tool is an external desktop visual post-processing overlay built exclusively on public Windows graphics and capture APIs. It does not modify any game binaries or memory. Please comply with the terms of service of any game you play and use at your own discretion.

## License

MIT License — see [LICENSE](LICENSE) for details.
