# Building Silent Hill 3: Definitive Edition from Source

This guide explains how to regenerate the lifted C translation units from your own legally owned copy of *Silent Hill 3* (2003 PC) and compile both the native DirectX 12 executable (`sh3de.exe`) and the optional standalone installer (`SH3DE_Setup.exe` / `SH3DE_Uninstall.exe`).

> **Legal Requirement:** This repository contains **zero** Konami game files and **zero** generated recompilation outputs (`src/recomp/gen/`). You must supply your own legal 2003 PC `sh3.exe` binary locally to complete the build.

---

## 1. Prerequisites

- **OS:** Windows 10 (version 2004+) or Windows 11, 64-bit (`x64`).
- **Compiler & SDK:** Visual Studio 2022 (or Visual Studio 2022 Build Tools) with:
  - **Desktop development with C++** (MSVC x64 toolset `cl.exe`, `link.exe`, `rc.exe`)
  - **Windows 10/11 SDK** providing DirectX 12 headers/libs and the DirectX Shader Compiler (`dxc.exe`, Shader Model 6.5+ for compute ray-tracing shaders)
- **Build Tools:**
  - [CMake](https://cmake.org/) **3.24 or newer**
  - [Ninja](https://ninja-build.org/)
  - [Git](https://git-scm.com/)
- **Python (for static recompilation pipeline):**
  - Python 3.10+ with a virtual environment (`.venv`) containing the Python packages required by `xboxrecomp` (such as `capstone` and `pefile`)
- **Your Legal Game Copy:**
  - Original 2003 PC *Silent Hill 3* installation (`sh3.exe`, Retail / DucK PC build, `3,338,240` bytes) placed in `game/` (which is `.gitignore`d).

---

## 2. Directory Layout & Third-Party Dependencies

`CMakeLists.txt` and `installer/CMakeLists.txt` expect third-party dependencies to be placed under `tools/deps/` (gitignored):

```text
<repo-root>/
├── game/                              # Your legal 2003 PC Silent Hill 3 files (incl. sh3.exe)
├── src/
│   └── recomp/
│       └── gen/                       # Generated locally in Step 3 (gitignored)
└── tools/
    ├── sh3-nx/                        # Offline recomp toolkit (provides third_party/xboxrecomp)
    └── deps/
        ├── SDL/                       # libsdl-org/SDL (SDL3 3.5.0)
        ├── imgui/                     # ocornut/imgui (v1.93.x with SDL3/DX12/Win32/DX11 backends)
        ├── D3D12MA/                   # GPUOpen-LibrariesAndSDKs/D3D12MemoryAllocator (v3.3.0)
        ├── miniz/                     # miniz.h (v1.15, required for SH3DE_Setup)
        ├── xdelta3/                   # jmacd/xdelta (required for delta patch packaging)
        ├── streamline/                # NVIDIA Streamline SDK (v2.14.16: include/ and bin/x64/)
        └── FidelityFX-SDK/            # AMD FidelityFX SDK (v2.4.0: Kits/FidelityFX/ and Kits/OpenSource/stb/)
```

### Fetching the Open-Source Dependencies

From the repository root (PowerShell):

```powershell
New-Item -ItemType Directory -Force -Path tools\deps | Out-Null

git clone https://github.com/libsdl-org/SDL.git tools\deps\SDL
git clone https://github.com/ocornut/imgui.git tools\deps\imgui
git clone --branch v3.3.0 https://github.com/GPUOpen-LibrariesAndSDKs/D3D12MemoryAllocator.git tools\deps\D3D12MA
git clone --branch v2.4.0 https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK.git tools\deps\FidelityFX-SDK
git clone https://github.com/jmacd/xdelta.git tools\deps\xdelta3
git clone https://github.com/cutarev/sh3-nx.git tools\sh3-nx
```

Additional SDK downloads:
- **NVIDIA Streamline SDK:** Download the **Streamline v2.14.16** release archive from <https://github.com/NVIDIA-RTX/Streamline/releases> and extract it to `tools\deps\streamline\` so that `include/` and `bin/x64/` are present.
- **miniz (for building the installer):** Place single-header `miniz.h` (v1.15) into `tools\deps\miniz\miniz.h`.

---

## 3. Generate Recompiled C Sources (`src/recomp/gen/`)

The static recompilation pipeline wraps your local `game/sh3.exe` into an XBE container, runs two-pass Capstone disassembly, injects discovered callback seeds (`scripts/recomp/observed_seeds.txt`), repairs function boundaries (`scripts/recomp/fix_functions.py`), performs function/ABI analysis, lifts x86 functions to C translation units in `src/recomp/gen/`, and applies runtime hooks (`scripts/recomp/apply_hooks.py`).

1. Copy your legal 2003 PC `sh3.exe` into `<repo-root>\game\sh3.exe`.
2. Create a local Python virtual environment and install the recompilation tool requirements:
   ```powershell
   python -m venv .venv
   .\.venv\Scripts\python.exe -m pip install capstone pefile
   ```
3. Run the static recompilation pipeline:
   - The helper script [`scripts/recomp/run_recomp.ps1`](scripts/recomp/run_recomp.ps1) automates all 7 stages (note: by default it expects the repository root mapped to `S:\` via `subst S: "<repo-root>"`; adjust `$Root` if running directly from another path).
   ```powershell
   subst S: (Get-Location).Path
   .\scripts\recomp\run_recomp.ps1
   ```
4. *(Optional)* Verify that all lifted C chunks compile cleanly with MSVC x64:
   ```powershell
   .\scripts\recomp\verify_msvc_compile.ps1
   ```

> **Note:** Never edit `src/recomp/gen/recomp_funcs.h` manually; place custom function overrides in `src/recomp/manual_overrides.c` and re-run `scripts/recomp/run_recomp.ps1 -RecompOnly`.

---

## 4. Build `sh3de.exe` (Native DirectX 12 Runtime)

Open an **x64 Native Tools Command Prompt / Developer PowerShell for VS 2022** (so `cl.exe`, `link.exe`, `rc.exe`, and `dxc.exe` are on `PATH`), navigate to the repository root, and run:

```powershell
cmake -S . -B build\release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build\release --target SH3Recomp
```

What CMake builds automatically:
- Compiles the HLSL Shader Model 6.5 compute shaders (`src/d3d12/shaders/rt_*.hlsl`) with `dxc.exe` into DXIL headers under `build/release/generated/`.
- Builds static libraries `sh3_recomp` (from `src/recomp/gen/*.c` + `src/recomp/manual_overrides.c`), `SDL3::SDL3-static`, `d3d12ma`, and `imgui_dx12`.
- Links the Windows x64 executable `build\release\sh3de.exe` (`WIN32` subsystem, 16 MB stack).
- Post-build copies available NVIDIA Streamline and AMD FidelityFX runtime DLLs into `build\release\`.

### Running Your Local Build

Copy `build\release\sh3de.exe`, the `assets/` folder, and any optional upscaler DLLs into your *Silent Hill 3* game directory (containing the `data/` folder and game archives), then launch `sh3de.exe`.

---

## 5. Build the Standalone Installer (`SH3DE_Setup.exe` & `SH3DE_Uninstall.exe`)

The installer lives in [`installer/`](installer/) and is a standalone Win32 + DirectX 11 + Dear ImGui application statically linked against the MSVC CRT (`/MT`). It validates the user's legal `sh3.exe`, applies an Xdelta3 patch (`sh3de.xdelta`) against it, and installs `SH3DE_Uninstall.exe` for clean one-click removal.

### Manual Installer Build

```powershell
# 1. Build standalone uninstaller
cmake -S installer -B build\installer -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build\installer --target SH3DE_Uninstall

# 2. Build setup executable (optionally embedding a packed payload.zip as RCDATA)
cmake -S installer -B build\installer -G Ninja -DCMAKE_BUILD_TYPE=Release `
    -DSH3DE_PAYLOAD_ZIP="<path-to-payload.zip>"
cmake --build build\installer --target SH3DE_Setup
```

### Automated End-to-End Release Packaging

[`scripts/build_release.ps1`](scripts/build_release.ps1) automates all 7 release steps:
1. Builds static-CRT `xdelta3.exe`
2. Builds `Release` `SH3Recomp` (`sh3de.exe`)
3. Generates canonical `sh3de.xdelta` from `game/sh3.exe` and verifies a bit-exact SHA-256 round-trip
4. Builds `SH3DE_Uninstall.exe`
5. Writes default `sh3_definitive.ini`
6. Packs `payload.zip` (zero Konami files)
7. Embeds `payload.zip` into single-EXE `release\SH3DE_Setup.exe`

*(Note: `scripts/build_release.ps1` uses the `S:\` drive mapping convention; update its top-level path variables if your workspace is not mapped to `S:\`.)*

---

## 6. Troubleshooting

- **`DXC_EXECUTABLE` not found:** Ensure the Windows 10/11 SDK is installed and you are running inside an **x64 Native Tools** VS 2022 shell so `dxc.exe` is on `PATH`.
- **Missing `src/recomp/gen/*.c` linker errors:** Run Step 3 first to generate the lifted C chunks from your local `game/sh3.exe`.
- **Windows MAX_PATH issues with AMD FidelityFX SDK:** Place the repository near a drive root or map it to a short drive letter with `subst S: "<repo-root>"`.
- **Anti-virus / SmartScreen warnings on locally compiled executables:** Unsigned locally compiled binaries may trigger heuristic warnings; building directly from this repository allows you to verify every line of code before running it.
