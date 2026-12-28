<div align="center">

# 🟣✨ OpenScaler Beta v0.4.1 ✨🟣

### Free, open-source, real-time upscaling & frame generation for games and video — like Lossless Scaling, but free and open source.

![Status](https://img.shields.io/badge/status-BETA%20v0.4.1-8A2BE2?style=for-the-badge)
![Open Source](https://img.shields.io/badge/100%25-open%20source-9400D3?style=for-the-badge)
![Platform](https://img.shields.io/badge/Windows-10%2F11-8A2BE2?style=for-the-badge)
![PRs Welcome](https://img.shields.io/badge/PRs-welcome-8A2BE2?style=for-the-badge)

[⭐ Star this repo](https://github.com/raaidpkpkpk-hue/OpenScaler) · [🐛 Report a bug](https://github.com/raaidpkpkpk-hue/OpenScaler/issues/new) · [🌐 jakobegames.cc.cd](https://jakobegames.cc.cd) · [🟣 openupscaler.cc.cd](https://openupscaler.cc.cd)

</div>

---

> ⚠️ **This is a BETA version (v0.4.1). It might have bugs.**
>
> 🐛 **If you ever feel a bug, report me — I will fix it.**
> Open an issue here: **https://github.com/raaidpkpkpk-hue/OpenScaler/issues/new**
> Please include your Windows version, GPU, game, settings used, and `openscaler.log` if you have it.

---

## 🚀 What is OpenScaler?

OpenScaler lets a **low-end device play at higher settings**: render a game or
video at a lower resolution, then upscale it in real time on your **GPU** and
generate extra frames — for a smoother, sharper picture without buying new
hardware.

Clean-room original code and UI. Not affiliated with Lossless Scaling/THS,
AMD (FSR) or NVIDIA (NIS); "-style" modes are original approximations.

## ✨ Features (Beta v0.4.1)

| | Feature |
|---|---|
| 🖥️ **Real GPU rendering** | Direct3D 11 pixel/compute shaders do the scaling and frame generation |
| 🎞️ **Frame generation (OSFG)** | Original block-matching motion-warp frame generation on GPU, multiplier up to x20 (x2–x4 best) |
| 🔍 **Scaling modes** | OS1 (Lanczos + sharpen), FSR-style, NIS-style, Integer, xBR-style, Anime-style, Nearest / Bilinear / Bicubic / Lanczos |
| 📸 **Capture** | DXGI desktop duplication (GPU texture) with automatic fallback DXGI → Screen (GDI) → PrintWindow, skipping black frames |
| 🎮 **Game Profiles** | Per-game profiles, saved in `%APPDATA%\OpenScaler\profiles` |
| 🟣 **Simple modern UI** | Game Profiles sidebar, two-column cards, Settings page, violet-to-pink theme |
| 🖱️ **Cursor** | Draw / hide / clip / scale cursor |
| 📊 **Draw FPS** | In-frame overlay showing base > generated FPS, measured |
| 🌈 **HDR boost** | HDR tone-boost (not true HDR output) |
| ⌨️ **Hotkey** | Ctrl+Alt+S to scale, Esc exits fullscreen |
| 🛟 **CPU fallback** | If D3D11/DXGI is unavailable, it logs why in `openscaler.log` and keeps running on CPU instead of crashing |

Full checklist: [FEATURES.md](FEATURES.md) · Changelog: [CHANGELOG-0.4.1.md](CHANGELOG-0.4.1.md)

## ⬇️ Download & run

1. Download the latest zip (`OpenScaler-v0.4.1.zip`) if a release/download is attached, or build from source below.
2. Right-click zip → Properties → **Unblock** (if shown), then **Extract All**. Do not run inside the zip.
3. Double-click **OpenScaler.exe** (64-bit).
4. Set your game to **Windowed / Borderless** (not exclusive fullscreen), bring it to the front.
5. Pick the game window (or **Demo** to test), press **Scale**, then **Fullscreen**. Esc exits.
6. Check the status bar — it shows your GPU name when GPU rendering is on.

**Black screen?** Use Windowed/Borderless, game in front, then Scale. A violet
screen means output works but capture is black. Run `run-debug.bat` and send
`openscaler.log` + a screenshot in a bug report.

## 🔨 Build from source

Single-file C source: [`openscaler.c`](openscaler.c)

```bat
build.bat
```

Requires mingw-w64 (`x86_64-w64-mingw32-gcc`). D3D11/DXGI are loaded
dynamically at runtime, so no GPU SDK is needed to build.

## ⚠️ Honest limits (beta!)

- OSFG is original block-matching frame generation, **not AI optical flow**;
  fast motion can artifact. x2–x4 works best; cap game FPS = refresh ÷ multiplier.
- Scaling modes are original approximations, not vendor FSR/NIS/LS1, and
  quality is not identical to Lossless Scaling yet.
- Exclusive-fullscreen / DRM / some anti-cheat games may capture black —
  use borderless windowed.
- HDR is a tone boost, not true HDR output.
- Interpolation adds about 1 base-frame of latency.
- **Beta: expect bugs.** Tested so far mainly on Windows 10, Intel Iris Xe.

## 🐛 Bug reports

> **If you ever feel a bug, report me — I will fix it.** — Raaid

Open an issue: **https://github.com/raaidpkpkpk-hue/OpenScaler/issues/new**

Include: Windows version, GPU, game + window mode, scaling/frame-gen
settings, what happened, and `openscaler.log` (run `run-debug.bat` to get it).

## 🤝 Contributing

OpenScaler is fully open source. Ideas, testing and pull requests are welcome.

## ⭐ Support

- ⭐ **[Star this repository](https://github.com/raaidpkpkpk-hue/OpenScaler)** — it really helps
- 🎮 [Jakobe Games — 2,000 free games](https://jakobegames.cc.cd)
- 🟣 [Open Upscaler](https://openupscaler.cc.cd)

## 📄 License

See [LICENSE](LICENSE).
