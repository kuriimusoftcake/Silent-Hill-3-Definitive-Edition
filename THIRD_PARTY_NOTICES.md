# Third-Party Notices and Legal Disclaimer

## Project License & Copyright

All original source code, scripts, shaders, installer code, documentation, and custom UI artwork authored for **Silent Hill 3: Definitive Edition** in this repository (`src/`, `installer/`, `scripts/`, `CMakeLists.txt`, and `assets/`) are **Copyright (c) 2026 heather.masonn (kuriimusoftcake / detachedstar / nyeowie) — All Rights Reserved**.

- This is a **source-available** repository, **NOT** open-source software.
- You may **NOT** copy, modify, redistribute, re-upload, mirror or reuse any part of this codebase or its compiled binaries in any way without prior written permission from the copyright holder.
- Unauthorized copying, modification or redistribution constitutes copyright infringement and is subject to copyright enforcement, including takedown notices under the **Digital Millennium Copyright Act (DMCA, 17 U.S.C. § 512)** and applicable international copyright laws.

See [LICENSE](LICENSE) for the full terms.

---

## Intellectual Property & Konami Disclaimer

*Silent Hill* and *Silent Hill 3* are registered trademarks and copyrighted works of **Konami Digital Entertainment Co., Ltd.** (formerly Konami Computer Entertainment Tokyo, Inc.).

- This repository is an **independent, non-commercial, fan-made** static recompilation runtime, DirectX 12 renderer, input/audio compatibility layer, and installer framework.
- This project is **not affiliated with, endorsed by, sponsored by, or connected to Konami**.
- **No copyrighted Konami game files, textures, audio, cutscenes, scripts, retail executables (`sh3.exe`), or generated static recompilation C outputs (`src/recomp/gen/`) are distributed in this repository.**
- Running Silent Hill 3: Definitive Edition requires your own legally obtained copy of *Silent Hill 3* (2003 PC).

---

## Third-Party Libraries, SDKs, and Tools

Silent Hill 3: Definitive Edition compiles against or integrates with the following third-party libraries and vendor SDKs. None of these third-party source trees or vendor binaries are committed to this repository; they remain subject to their own respective licenses below.

### 1. Simple DirectMedia Layer (SDL3)
- **Version:** 3.5.0 (git `31a04a7`)
- **Upstream:** <https://github.com/libsdl-org/SDL>
- **License:** zlib License
- **Copyright:** Copyright (C) 1997-2026 Sam Lantinga `<slouken@libsdl.org>`
- **Usage:** Windowing, gamepad/input handling, and audio output (`SDL3::SDL3-static`).

### 2. Dear ImGui
- **Version:** 1.93.1 WIP (git `77fe458`)
- **Upstream:** <https://github.com/ocornut/imgui>
- **License:** MIT License
- **Copyright:** Copyright (c) 2014-2026 Omar Cornut
- **Usage:** In-game Definitive Edition settings/menu overlay (SDL3 + DirectX 12 backend) and installer/uninstaller GUI (Win32 + DirectX 11 backend).

### 3. D3D12 Memory Allocator (D3D12MA)
- **Version:** v3.3.0
- **Upstream:** <https://github.com/GPUOpen-LibrariesAndSDKs/D3D12MemoryAllocator>
- **License:** MIT License
- **Copyright:** Copyright (c) 2019-2026 Advanced Micro Devices, Inc.
- **Usage:** DirectX 12 GPU resource memory management.

### 4. miniz
- **Version:** v1.15
- **Upstream:** <https://github.com/richgel999/miniz>
- **License:** Public Domain / The Unlicense
- **Author:** Rich Geldreich
- **Usage:** Embedded payload ZIP extraction inside `SH3DE_Setup.exe`.

### 5. stb (`stb_image.h`)
- **Version:** v2.25
- **Upstream:** <https://github.com/nothings/stb>
- **License:** Dual-licensed under MIT License or Public Domain (The Unlicense)
- **Copyright:** Copyright (c) 2017 Sean Barrett
- **Usage:** PNG/JPEG image decoding for installer and UI textures.

### 6. Xdelta3
- **Version:** 3.2.x (git `b01ee2a`)
- **Upstream:** <https://github.com/jmacd/xdelta>
- **License:** Apache License 2.0
- **Author:** Joshua MacDonald
- **Usage:** Standalone VCDIFF (RFC 3284) binary delta encoder/decoder (`xdelta3.exe`) used by the release packager and installer so binary releases distribute only delta patches requiring the user's own `sh3.exe`.

### 7. NVIDIA Streamline SDK (Optional Runtime Upscaling / Frame Generation / Reflex)
- **Version:** 2.14.16
- **Upstream:** <https://github.com/NVIDIA-RTX/Streamline>
- **License:**
  - Streamline SDK headers and open-source framework components: **MIT License**, Copyright (c) 2023 NVIDIA CORPORATION.
  - Prebuilt signed NVIDIA runtime plugin binaries (`sl.interposer.dll`, `sl.common.dll`, `sl.dlss.dll`, `sl.dlss_g.dll`, `sl.reflex.dll`, `sl.pcl.dll`, `nvngx_dlss.dll`, `nvngx_dlssg.dll`): redistributed separately under NVIDIA's Streamline / DLSS SDK redistribution terms and loaded dynamically at runtime when present.
- **Usage:** Optional NVIDIA DLSS Super Resolution, DLSS Frame Generation, and NVIDIA Reflex low-latency support.

### 8. AMD FidelityFX™ SDK / AMD FSR™ SDK (Optional Runtime Upscaling / Frame Generation)
- **Version:** 2.4.0 ("Redstone")
- **Upstream:** <https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK>
- **License:**
  - Open-source SDK headers and samples: **MIT License**, Copyright (C) Advanced Micro Devices, Inc.
  - Prebuilt signed runtime DLLs (`amd_fidelityfx_loader_dx12.dll`, `amd_fidelityfx_upscaler_dx12.dll`, `amd_fidelityfx_framegeneration_dx12.dll`): subject to **AMD's Binary Redistribution License** (Copyright (C) Advanced Micro Devices, Inc. — redistribution permitted in binary form only; no reverse engineering, decompilation, or disassembly permitted; see `docs/license.md` in the AMD FidelityFX SDK). Loaded dynamically at runtime when present.
- **Usage:** Optional AMD FSR Super Resolution and FSR Frame Generation support

---

## Optional Vendor Runtime DLLs

Silent Hill 3: Definitive Edition dynamically discovers and loads optional vendor upscaling and frame-generation DLLs (NVIDIA Streamline / DLSS and AMD FidelityFX / FSR) at runtime. Those vendor binaries are independent third-party modules distributed under their respective vendor licenses and are not required to run the core game when upscaling backends are absent or disabled.
