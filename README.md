<p align="center">
  <img src="assets/sh3_definitive_logo.png" alt="Silent Hill 3: Definitive Edition" width="560" />
</p>

<p align="center">
  <img src="https://img.shields.io/badge/Platform-Windows_10_&_11_(x64)-1a1a1a?style=for-the-badge" alt="Windows x64" />
  <img src="https://img.shields.io/badge/Graphics-DirectX_12-9e1f14?style=for-the-badge" alt="DirectX 12" />
  <a href="https://discord.gg/M8J6cWfM6p">
    <img src="https://img.shields.io/badge/Discord-Join_Community-5865F2?style=for-the-badge&logo=discord&logoColor=white" alt="Join Discord" />
  </a>
</p>

<p align="center">
  <strong>Native Windows x64 + DirectX 12 static recompilation and remaster patch for the 2003 PC version of Silent Hill 3.</strong><br />
  Made by <strong>heather.masonn</strong> (<code>detachedstar</code> / <code>nyeowie</code>)
</p>

<h2 align="center">NO AI WAS USED WITH THE DEVELOPMENT OF SH3:DE</h2>

---

Been working on this for a while now, and it's finally ready! **Silent Hill 3: Definitive Edition** brings the original 2003 PC version of Silent Hill 3 over to native Windows x64 and DirectX 12 with high/uncapped FPS, native ultrawide support, modern upscaling, optional ray tracing, an over-the-shoulder camera toggle, HD audio & voices, and a reworked HD UI.

> **Heads up!!!** There are **zero** copyrighted Konami files or game assets in this download. The launcher checks your own 2003 PC copy of Silent Hill 3 and patches it locally. Your `data\` and `savedata\` folders are never touched or deleted.

<p align="center">
  <img src="assets/announcement_page1.png" alt="Silent Hill 3: Definitive Edition Overview" width="820" />
</p>

## Download

Grab **`SH3DE_Launcher.exe`** from the **Releases** tab on the right side of this page.

That single launcher handles everything: first-time install, HD audio & voice packs, repair, uninstall, and automatic updates for both the game and the launcher itself.

## What You Need

1. **64-bit Windows 10 or Windows 11**
2. **A DirectX 12 Supporting GPU**
   * DXR-capable GPU if you want to turn on Ray Tracing (optional)
   * NVIDIA RTX GPU if you want DLSS, DLAA, Reflex, or DLSS Frame Gen (optional)
   * AMD FSR and FSR Frame Gen are bundled in too
3. **Microsoft Visual C++ 2015-2022 Redistributable (x64)** (required by the game, otherwise Windows will complain about missing `VCRUNTIME140.dll` / `MSVCP140.dll`)
   * Direct link from Microsoft: [vc_redist.x64.exe](https://aka.ms/vs/17/release/vc_redist.x64.exe)
4. **Your own 2003 PC copy of Silent Hill 3** with `sh3.exe` and the `data\` folder (works with Retail and compatible No-CD builds)
5. **Internet connection** for the first install and checking updates (offline play works fine once installed)

## How to Install

1. Download **`SH3DE_Launcher.exe`** from **Releases**.
2. Double-click **`SH3DE_Launcher.exe`** to open the launcher.
   * Because this is an unsigned community project, Windows might pop up *"Windows protected your PC."* That's completely normal for unsigned indie `.exe` files. Click **More info -> Run anyway**.
3. Click **INSTALL** (or **Install / Repair**) and pick your main **Silent Hill 3 (2003 PC)** folder. The launcher auto-checks common paths and makes sure `sh3.exe` and `data\` are actually there.
4. Click **Install / Patch** and wait for it to finish.
   * On a fresh install, the launcher downloads and verifies the core files plus the **HD Audio Enhancement Pack v4.0.1** and **HD Voice Collection Pack v6.7.2**.
   * Your original `sh3.exe` is backed up as `sh3_orig.exe`, the game is patched locally, and a Desktop shortcut is created for you.
   * Future game updates only grab the small core update (no re-downloading the HD audio packs), and the launcher updates itself automatically when a new launcher build drops.
5. Hit **PLAY** (or launch from your Desktop shortcut).

## What's Inside & Controls

<p align="center">
  <img src="assets/announcement_page2.png" alt="Silent Hill 3: Definitive Edition Features" width="820" />
</p>

* **Dedicated Launcher & Auto-Updater:** Live patch notes from GitHub, quick Settings tab for `sh3_definitive.ini`, one-click Install / Repair / Uninstall, automatic game + launcher updates, and an in-game Main Menu update prompt.
* **Native x64 + DirectX 12 Engine:** High/uncapped FPS, native ultrawide (21:9) Hor+ scaling, HDR output, and HD UI & splash screens.
* **Upscaling & Ray Tracing:** NVIDIA DLSS, DLAA, Reflex, and DLSS Frame Generation, AMD FSR and FSR Frame Generation, plus optional DXR Ray Tracing (Shadows, Ambient Occlusion, and Reflections).
* **HD Audio & Voices:** Clean 44.1 kHz audio with the **Enhanced Audio Pack v4.0.1** and **HD Voice Collection Pack v6.7.2** automatically unpacked on install.
* **Camera Modes:** The game starts in **Classic Camera** by default. Switch it anytime in the launcher or in-game Options to flip between **Classic Camera** and **Over-the-Shoulder (OTS) Camera**.
* **UI Modes:** Switch between the **Modern Definitive UI** and the **Classic Original UI** in the launcher or in-game Options. Classic Options also has its own **Definitive Options** page so you never lose access to the new settings.
* **Modern Controls:** PlayStation and Xbox controller presets, customizable Keyboard and Controller keybinds, D-Pad Quick Slots, and sidestepping without aiming.
* **Config File:** All your settings save automatically to `sh3_definitive.ini` inside your game folder.

## Quick Troubleshooting & Notes

### Missing `VCRUNTIME140.dll` or `MSVCP140.dll`
Just install the [Microsoft Visual C++ 2015-2022 Redistributable (x64)](https://aka.ms/vs/17/release/vc_redist.x64.exe) and launch the game again.

### Medal.tv Not Picking Up the Game
The launcher patches `sh3.exe` directly with the original Silent Hill 3 metadata so Medal detects it out of the box. If Medal still doesn't hook DX12 on the first launch, turn on **Advanced Window Capture** in Medal or run Medal as Administrator.

### Discord Showing "Silent Hunter III"
Discord's built-in game list maps `sh3.exe` to *Silent Hunter III* and doesn't have *Silent Hill 3* in it (and this release intentionally doesn't include Discord Rich Presence). If that bugs you, you can turn off Game Activity in Discord settings.

### Antivirus Warnings
Since it's an unsigned community launcher and patcher, some antivirus scanners can throw a false positive. This project is NOT a virus, we're actively working on the false positives by contacting the companies.
```

## Uninstalling

Open **`SH3DE_Launcher.exe`** and click **Uninstall** (or run **`SH3DE_Uninstall.exe`** directly in your Silent Hill 3 folder). It removes all Definitive Edition files and puts your `sh3_orig.exe` right back to `sh3.exe` without touching `data\` or `savedata\`.
