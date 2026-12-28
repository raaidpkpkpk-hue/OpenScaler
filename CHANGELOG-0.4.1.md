# OpenScaler v0.4.1 changelog — black-screen fix

Reported: scaling Minecraft (Iris Xe, i5-11th, Win10) gave a black screen.

Likely causes fixed:
- DXGI duplication could silently deliver black frames (exclusive
  fullscreen, output-feedback, protected content) and v0.4.0 presented
  them forever with no fallback.
- Desktop texture format mismatch: copying an RGBA8/RGBA10(HDR) desktop
  into a BGRA8 texture is invalid and yields black. The source texture
  now matches the desktop format exactly.
- Crop used the window rect (title bar/borders, possibly off-desktop);
  now uses the client area in screen coordinates.
- PrintWindow (Minecraft/OpenGL) and exclusive-fullscreen BitBlt both
  return solid black while reporting success; every capture method is
  now black-checked on a sampled grid.

New behaviour:
- Auto capture cycle: DXGI -> Screen (GDI) -> PrintWindow, skipping
  black frames; retries DXGI if GDI is black too (e.g. after switching
  the game to borderless / bringing it to front).
- Violet clear-colour test present while capture is black: violet
  screen = output/present works, capture is black; still black =
  present/swapchain problem. Status line says what to do.
- Swapchain: FLIP_DISCARD falls back to DISCARD (flip model is rejected
  for some child windows/drivers); Present failures are logged and the
  swapchain is recreated instead of staying black.
- Shader compile failure falls back to passthrough shaders (logged),
  instead of dropping to CPU or black.
- Preview window also excluded from DXGI capture (no black feedback).
- Every stage logged to openscaler.log: capture method + frame sample
  average/max, src texture size/format, swapchain effect, Present hr,
  shader compile errors, clear-colour test result.

For Minecraft: use Windowed or Borderless (not exclusive fullscreen),
bring the game to the front, then Scale. If it is still wrong, run
run-debug.bat and send openscaler.log + a screenshot.
