<p align="center">
  <img src="assets/sh3_definitive_logo.png" alt="Silent Hill 3: Definitive Edition" width="560" />
</p>

<p align="center">
  <img src="[https://img.shields.io/badge/Platform-Windows%2010%2F11%20(x64)-1a1a1a?style=for-the-badge&logo=windows&logoColor=white](https://img.shields.io/badge/Platform-Windows%2010%2F11%20(x64)-1a1a1a?style=for-the-badge&logo=windows&logoColor=white)" alt="Windows x64" />
  <img src="[https://img.shields.io/badge/Graphics-DirectX%2012-9e1f14?style=for-the-badge](https://img.shields.io/badge/Graphics-DirectX%2012-9e1f14?style=for-the-badge)" alt="DirectX 12" />
  <a href="[https://discord.gg/M8J6cWfM6p](https://discord.gg/M8J6cWfM6p)">
    <img src="[https://img.shields.io/badge/Discord-Join%20Community-5865F2?style=for-the-badge&logo=discord&logoColor=white](https://img.shields.io/badge/Discord-Join%20Community-5865F2?style=for-the-badge&logo=discord&logoColor=white)" alt="Join Discord" />
  </a>
</p>

<p align="center">
  <strong>Native Windows x64 + DirectX 12 static recompilation and remaster patch for the 2003 PC version of Silent Hill 3.</strong><br />
  Made by <strong>heather.masonn</strong> (<code>detachedstar</code> / <code>nyeowie</code>)
</p>

---

Been working on this for a while now, and it's finally ready! **Silent Hill 3: Definitive Edition** brings the original 2003 PC version of Silent Hill 3 over to native Windows x64 and DirectX 12 with high/uncapped FPS, modern upscaling, optional ray tracing, an over-the-shoulder camera toggle and reworked HD UI.

> **Heads up!!!** There are **zero** copyrighted Konami files or game assets in this download. The installer checks your own 2003 PC copy of Silent Hill 3 and patches it locally. Your `data\` and `savedata\` folders are never touched or deleted.

<p align="center">
  <img src="assets/announcement_page1.png" alt="Silent Hill 3: Definitive Edition Overview" width="820" />
</p>

## Download

Grab **`SH3DE_Setup.exe`** from the **Releases** tab on the right side of this page.

| File | Size | SHA-256 |
| :--- | :--- | :--- |
| `SH3DE_Setup.exe` | 106.27 MB (111,429,120 bytes) | `C45372DDACEA153028711359A8CFE23B9D0CC5CF6B5D22EC6449964777DDC7B9` |

Everything is packed into that one installer.

## What You Need

1. **64-bit Windows 10 or Windows 11**
2. **A DirectX 12 Supporting GPU**
   * DXR-capable GPU if you want to turn on Ray Tracing (optional)
   * NVIDIA RTX GPU if you want DLSS, DLAA, Reflex, or DLSS Frame Gen (optional)
   * AMD FSR and FSR Frame Gen are bundled in too
3. **Microsoft Visual C++ 2015–2022 Redistributable (x64)** (required, otherwise Windows will complain about missing `VCRUNTIME140.dll` / `MSVCP140.dll`)
   * Direct link from Microsoft: [vc_redist.x64.exe](https://aka.ms/vs/17/release/vc_redist.x64.exe)
4. **Your own 2003 PC copy of Silent Hill 3** with `sh3.exe` and the `data\` folder (works with Retail and compatible No-CD builds)

## How to Install

1. Download **`SH3DE_Setup.exe`** from **Releases** (you can check the SHA-256 hash above if you want to be 100% sure).
2. Double-click **`SH3DE_Setup.exe`** to open the setup.
   * Because this is an unsigned community project, Windows might pop up *"Windows protected your PC."* That's completely normal for unsigned indie `.exe` files. Check the SHA-256 if you want, then click **More info → Run anyway**.
3. Pick your main **Silent Hill 3 (2003 PC)** folder. The installer auto-checks common paths and makes sure `sh3.exe` and `data\` are actually there.
4. Check the two options before installing:
   * **Create Desktop Shortcut** (on by default)
   * **Keep original `sh3.exe` untouched** (off by default)
     * **Unchecked:** Backs up your original `sh3.exe` as `sh3_orig.exe` and installs Definitive Edition as `sh3.exe`. Best option if you use Medal.tv so it detects the game properly.
     * **Checked:** Leaves your original `sh3.exe` alone and installs Definitive Edition right next to it as `SH3_Definitive.exe`.
5. Hit **INSTALL**, wait a couple seconds for it to patch and extract everything, and click **LAUNCH GAME** (or use the Desktop shortcut).

## What's Inside & Controls

<p align="center">
  <img src="assets/announcement_page2.png" alt="Silent Hill 3: Definitive Edition Features" width="820" />
</p>

* **Native x64 + DirectX 12 Engine:** High/uncapped FPS, widescreen support, and HD UI & splash screens.
* **Upscaling & Ray Tracing:** NVIDIA DLSS, DLAA, Reflex, and DLSS Frame Generation, AMD FSR and FSR Frame Generation, plus optional DXR Ray Tracing (Shadows, Ambient Occlusion, and Reflections).
* **Camera Modes:** The game starts in **Classic Camera** by default. Switch it in Options all you want to flip between **Classic Camera** and **Over-the-Shoulder (OTS) Camera**.
* **UI Modes:** You can switch between the **Modern Definitive UI** and the **Classic Original UI** in Options. Classic Options also has its own **Definitive Options** page so you never lose access to the new settings.
* **Config File:** All your settings save automatically to `sh3_definitive.ini` inside your game folder.

## Quick Troubleshooting & Notes

### Missing `VCRUNTIME140.dll` or `MSVCP140.dll`
Just install the [Microsoft Visual C++ 2015–2022 Redistributable (x64)](https://aka.ms/vs/17/release/vc_redist.x64.exe) and launch the game again.

### Medal.tv Not Picking Up the Game
Make sure **"Keep original `sh3.exe` untouched"** stays unchecked during setup so it runs as `sh3.exe` with the original Silent Hill 3 metadata. If Medal still doesn't hook DX12 on the first launch, turn on **Advanced Window Capture** in Medal or run Medal as Administrator.

### Discord Showing "Silent Hunter III"
Discord's built-in game list maps `sh3.exe` to *Silent Hunter III* and doesn't have *Silent Hill 3* in it (and this release intentionally doesn't include Discord Rich Presence). If that bugs you:
* Check **"Keep original `sh3.exe` untouched"** during setup so it runs as `SH3_Definitive.exe`, then add it manually under **Discord → Settings → Registered Games**, or
* Turn off game activity in Discord settings.

### Antivirus Warnings
Since it's an unsigned self-extracting patcher, some antivirus scanners can throw a false positive. You can verify your file matches the exact SHA-256 above in PowerShell:

```powershell
Get-FileHash .\SH3DE_Setup.exe -Algorithm SHA256
```

## Uninstalling

Just run **`Uninstall_SH3DE`** in your Silent Hill 3 folder. It removes all Definitive Edition files and puts your `sh3_orig.exe` right back to `sh3.exe` without touching `data\` or `savedata\`.
