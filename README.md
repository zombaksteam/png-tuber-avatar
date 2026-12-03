# obs-pngtuber

A lightweight native PNGTuber avatar source plugin for OBS Studio (Windows 10/11 x64, single DLL), inspired by PNGTuber-Plus.

![Add PNGTuber Avatar Source](screenshot_1.png)

![PNGTuber Avatar Properties](screenshot_2.png)

![PNGTuber Avatar in OBS Preview](screenshot_3.png)

## Installation (Prebuilt Release)

1. Download the release archive matching your OBS Studio version (`obs-pngtuber-*-obs32.zip` for OBS 32.x, or `obs-pngtuber-*-obs33.zip` for OBS 33.x) from **Releases**.
2. Close OBS Studio completely.
3. Extract the contents of the archive directly into your OBS Studio installation directory (e.g. `C:\Program Files\obs-studio\` or your portable OBS folder), merging the `obs-plugins` and `data` folders:
   - `obs-plugins\64bit\obs-pngtuber.dll`
   - `data\obs-plugins\obs-pngtuber\locale\*.ini`
4. Launch OBS Studio.
5. In any scene, click **+** under **Sources** → select **PNGTuber Avatar**.

> Tested on OBS Studio 32.2.2 and built against OBS Studio 32.2.2 & 33.0.3 SDKs (64-bit Windows).

## Features & Usage

Open **Properties** on your **PNGTuber Avatar** source:

### Import / Export
- **Export avatar (.pngtube)...** — saves all avatar settings and sprite images into a single portable `.pngtube` package (local microphone source and machine-specific paths are omitted).
- **Import avatar (.pngtube)...** — restores all settings and extracts sprites into OBS plugin config storage (`plugin_config\obs-pngtuber\avatars\...`), keeping your current microphone selection intact.

### Voice Activation & Debug View
Uses the two-stage activation algorithm from PNGTuber-Plus:
- **Audio source (microphone)** — any OBS audio source (e.g. `Mic/Aux`). Automatically rebinds if recreated.
- **Volume threshold (green bar)** (`0.000` – `0.200`, default `0.015`) — RMS microphone level required to trigger voice activation.
- **Sensitivity threshold (blue bar)** (`0.00` – `1.00`, default `0.75`) — decay threshold controlling how fast talking stops during pauses (higher = faster mouth close between words).
- **Debug view (level meter & pivot points)** — draws the blue Sensitivity bar (top), green Volume bar (bottom), and red crosshairs with layer numbers at each visible layer's pivot point. Turn off before going live.

### Blinking, Bounce & Canvas
- **Blink chance (1 in N)** (`1` – `300`, default `200`) & **Blink speed** (`0` – `20`, default `1`) — fixed 60 Hz blink clock matching PNGTuber-Plus.
- **Bounce force** (`0` – `500`, default `250`) & **Bounce gravity** (`0` – `3000`, default `1000`) — vertical jump on speech start.
- **Canvas width / height** — clips all avatar rendering cleanly inside the source bounding box.

### Layers (up to 15)
Each layer can be toggled via its checkbox and configured independently:
- **Sprite file** — PNG, JPG, GIF, BMP, TGA, or WEBP. Layer titles and `Parent layer` dropdowns dynamically display the selected filename.
- **Parent layer** — child layers inherit movement, rotation, and squash from their parent, while visibility remains independent.
- **Position X / Y** & **Pivot X / Y** — position (relative to parent if linked) and rotation/squash origin; includes a **Center pivot on sprite** button.
- **Z-Index** — draw order (higher draws on top).
- **Voice visibility** (`Always`, `Only while talking`, `Only while not talking`, `Hidden`) & **Blink visibility** (`Always`, `Only when eyes open`, `Only when eyes closed`) — combine freely.
- **Motion & Physics** — **Drag** (`0` – `30`), **Ignore bounce velocity**, **X/Y frequency & amplitude** (sine wobble in Hz / px), **Rotational drag** (`-100` – `100`), **Squash** (`-30` – `30`), and **Rotation limit min / max** (`-180°` – `180°`).
- **Copy settings to / Copy settings to selected layer** — duplicates all parameters from the current layer to another layer (preserving the target's sprite file if one is already set).

## Building from Source

Requirements: Visual Studio Build Tools 2022 (C++ Desktop workload + Windows SDK), `git`, and an installed/portable OBS Studio (`bin\64bit\obs.dll`).

1. Clone OBS Studio headers (`libobs` only) into the repository root (`obs-studio` for 32.2.2, and optionally `obs-studio-33` for 33.0.3):
   ```powershell
   git clone --depth 1 --branch 32.2.2 --filter=blob:none --sparse https://github.com/obsproject/obs-studio.git obs-studio
   git -C obs-studio sparse-checkout set libobs

   # Optional: OBS 33 headers (plus place 33.x bin\64bit\obs.dll into .\obs-33\bin\64bit\obs.dll)
   git clone --depth 1 --branch 33.0.3 --filter=blob:none --sparse https://github.com/obsproject/obs-studio.git obs-studio-33
   git -C obs-studio-33 sparse-checkout set libobs
   ```
2. Build (automatically populates `dist\obs-32\` and `dist\obs-33\` when both SDKs are present):
   ```powershell
   powershell -ExecutionPolicy Bypass -File .\obs-pngtuber\build.ps1
   ```
3. Build and install directly into OBS (close OBS first):
   ```powershell
   powershell -ExecutionPolicy Bypass -File .\obs-pngtuber\build.ps1 -Install
   ```
   Or specify a custom OBS directory:
   ```powershell
   powershell -ExecutionPolicy Bypass -File .\obs-pngtuber\build.ps1 -ObsDir "C:\Program Files\obs-studio" -Install
   ```

> `build.ps1` generates `obs.lib` directly from `bin\64bit\obs.dll`, so building full OBS Studio is not required. Rebuild the plugin after major OBS Studio upgrades (and update `obs-studio` to the matching tag).
