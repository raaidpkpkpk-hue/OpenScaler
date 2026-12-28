# OpenScaler feature checklist (clean-room)

Built from publicly described feature *categories* of window scaling utilities.
All code, names (OS1/OSFG), UI text and art are original. No code, assets or
text copied from Lossless Scaling or any vendor. Not affiliated with THS,
AMD (FSR) or NVIDIA (NIS). "-style" = original approximation, not the vendor
algorithm.

| Feature | OpenScaler implementation | Status |
|---|---|---|
| Profiles per game, save/load/delete | INI profiles in %APPDATA%\OpenScaler\profiles | ✅ real |
| Scaling Type Off | passthrough centred | ✅ |
| LS1-like | **OS1**: Lanczos-3 + adaptive unsharp | ✅ approx |
| FSR-like | **FSR-style**: bicubic (EASU-like) + RCAS-like sharpen | ✅ approx, not AMD FSR |
| NIS-like | **NIS-style**: bilinear + contrast/colour lift + sharpen | ✅ approx, not NVIDIA NIS |
| Integer scaling | whole-number factor, centred | ✅ |
| xBR-like | **xBR-style**: Lanczos + diagonal edge smoothing | ✅ approx |
| Anime4K-like | **Anime-style**: Lanczos + saturation + sharpen | ✅ approx, not Anime4K |
| Nearest/Bilinear/Bicubic/Lanczos | separable kernels, AA downscale | ✅ |
| Scaling Mode Auto/Custom, Fit Aspect/Fullscreen | wired | ✅ |
| Scale Factor, Resize before scaling | factor slider; MoveWindow on source | ✅ |
| Sharpness slider | 0–10 mapped to unsharp gain | ✅ |
| Scaling Performance/Optimized | renders 75% then blits | ✅ |
| Frame Generation type | **OSFG** block-matching motion-compensated interpolation | ✅ original, not LSFG/AI flow |
| FG Mode Fixed / Fractional / Adaptive | rounded / exact / target-FPS multiplier | ✅ |
| Multiplier x2/x3/x4 … up to x20 | slider 1.5–20, >x4 warning | ✅ (quality/CPU honest) |
| Flow Scale | motion search radius/resolution % | ✅ |
| FG Performance mode | bigger blocks, coarser search | ✅ |
| Capture API DXGI/WGC-like choice | DXGI desktop duplication (GPU) / PrintWindow / Screen GDI fallback | ✅ |
| Crop input L/T/R/B | wired | ✅ |
| Cursor draw/hide/clip/scale | wired (clip via ClipCursor) | ✅ |
| Sync Mode Off/Default/VSync/Half/Third | output pacing to refresh fractions | ✅ pacing equivalent |
| Max Frame Latency / queue target | queue depth cap | ✅ |
| Double buffering | egui texture swap (always double-buffered present) | ✅ |
| G-Sync support | variable pacing to measured input×multiplier | ⚠ pacing equivalent |
| HDR support | HDR-boost tone map | ⚠ not true HDR output |
| Draw FPS | in-frame overlay "in > out FPS", measured | ✅ |
| Multi-display / output display | display selector (fullscreen on chosen in windowed/fullscreen output) | ✅ basic |
| Preferred GPU | GPU picker in GPU & Display; D3D11 renderer, CPU fallback | ✅ |
| Windowed mode output | preview/window instead of fullscreen | ✅ |
| Auto Scale + delay | wired | ✅ |
| Hotkey Ctrl+Alt+S (custom key) | global poll on Windows, in-app elsewhere | ✅ |
| Minimize to tray | close hides window, hotkey reopens (no tray icon yet) | ⚠ partial |
| Start at startup | HKCU Run registry (Windows) | ✅ |
| Start as admin | relaunch via ShellExecute runas | ✅ |
| Theme dark/light | wired | ✅ |
| Demo/test source | animated scene to verify scaler+FG anywhere | ✅ extra |

## Honest limits
- GPU rendering via D3D11 shaders (Beta v0.4.1); CPU fallback if D3D11/DXGI unavailable.
- OSFG is block-matching interpolation, not AI optical flow: expect
  artifacts on fast/occluded motion, worse above x4. Cap the game at
  refresh ÷ multiplier (e.g. 30 fps game → x2 → 60) for best pacing.
- Capture: DXGI duplication with GDI/PrintWindow fallback and black-frame
  detection. Exclusive-fullscreen, DRM and some anti-cheat windows return
  black frames. Use borderless/windowed mode; run as admin if the game is
  elevated. No injection into the game process.
- Added latency: interpolation needs the next frame, so ~1 base-frame delay.
