# Adreno740-D3D11-DXVK (UKE fork — Xiaomi Pad 7 / Adreno 732)

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

Pure-DXVK WDDM Direct3D 11 User-Mode Display Driver bridge (`adreno740_d3d11umd.dll`, **ARM64X hybrid**,
plus `adreno740_d3d11umd_x86.dll` for WOW64) and Qualcomm Iris VPU D3D11VA hardware decode bridge for
**Adreno 732 (SM7675 / Cliffs) on Windows 11 ARM64 — Xiaomi Pad 7 (`uke`)**.

This repository is the device-specific fork of
[`SharkyWoA/Adreno740-D3D11-DXVK`](https://github.com/SharkyWoA/Adreno740-D3D11-DXVK) used on the Pad 7
together with the uke GPU KMD [`MuxYang/uke-woa-adreno732`](https://github.com/MuxYang/uke-woa-adreno732)
(`Adreno732.sys`) and the uke VPU driver
[`wangmxy-design/QcomIris`](https://github.com/wangmxy-design/QcomIris) (branch `uke/sm7675-iris-2.6.1`).

## Target hardware

| Item | Value |
|---|---|
| Device | Xiaomi Pad 7 (`uke`), Windows 11 ARM64 |
| SoC / GPU | Qualcomm SM7675 (Cliffs) / Adreno 732 (`0x43030B00`) |
| KMD | `Adreno732.sys` (WDDM 2.7, AGPL port) |
| Turnip / Mesa | ARM64X `vulkan_freedreno.dll` (Mesa 27.x Turnip, DXVK source) |
| VPU | `QcomIris.sys` `2.6.1.0-uke` + `WinQcomIrisMft.dll` |
| Artifacts | `adreno740_d3d11umd.dll` (ARM64X), `adreno740_d3d11umd_x86.dll` (x86 WOW64) |

## What is different in this uke fork

- **ARM64X is mandatory.** The UMD must be built with `EXTRA_FLAGS=-marm64x` (ARM64X + ARM64EC hybrid).
  A plain ARM64-only DLL loads for native ARM64 apps, but **x64-emulated processes (3DMark, x64 games)
  cannot load it** — DXGI enumerates the adapter yet `D3D11CreateDevice()` fails with
  `DXGI_ERROR_UNSUPPORTED (0x887A0004)` and the app reports “no DirectX 11 compatible GPU”.
  The x64 build must be an ARM64X hybrid container, not a pure ARM64 PE.
- **HEVC hardware-decoder configuration fix** (`a740_d11_video.cpp`): FFmpeg's
  `dxva_get_decoder_configuration()` only accepts `ConfigBitstreamRaw = 1` for HEVC. Upstream returned `2`
  for both H.264 and HEVC, so `mpv`/VLC rejected HEVC hardware decode with
  “No valid decoder configuration available”. This fork returns `1` for HEVC (`2` remains for H.264).
- Paired with the uke **Iris VPU** driver for D3D11VA hardware video decode; the VPU bridge is verified with
  HEVC 10-bit (`P010`) hardware decode on this device.
- The Windows **x86 WOW64** UMD (`adreno740_d3d11umd_x86.dll`) is provided as well; the display adapter
  registry must carry the WOW64 UMD values (`UserModeDriverNameWow` / `InstalledDisplayDriversWow` /
  `UserModeDriverNameD3D12Wow`) for 32-bit D3D11 apps to see the GPU.

## Architecture & implementation

Bridges Windows D3D10/D3D11 WDDM DDI calls (`OpenAdapter10_2`) to **DXVK** running on Mesa Turnip
Vulkan 1.4, on top of the Adreno 732 WDDM KMD:

- **`a740_adapter.c`, `a740_device.c`, `a740_resource.c`, `a740_dxgi.c`**: WDDM DDI implementation, zero-copy
  WDDM shared-resource / DWM / DXGI SwapChain interop, paced present fencing, GPU blit/rotation.
- **`a740_dxvk.cpp`, `a740_vk_bootstrap.c`, `apply_dxvk_adreno740.py`**: DXVK UMD bootstrap, Turnip Vulkan
  ICD integration, Adreno DXVK patches (`SV_Coverage` TIR emulation for D2D/WPF/WinUI, `TU_DEBUG=nocb`).
- **`a740_d11_video.cpp`, `iris_bitstream_norm.h`, `win_iris_ioctl.h`**: D3D11VA video decode/encode bridge
  forwarding to the Iris VPU driver.
- **`Makefile`**: builds the ARM64X hybrid (`adreno740_d3d11umd.dll`) and x86 WOW64
  (`adreno740_d3d11umd_x86.dll`) UMDs.

## Pinned upstream dependencies

| Dependency | Repository / ref | Used for |
|---|---|---|
| DXVK WDDM UMD | [`anonymix007/dxvk`](https://github.com/anonymix007/dxvk) branch `umd`, commit `086cea5b0008506d2c0779722f088998b0f00982` (2026-11-14) | D3D11→Vulkan translation layer compiled into the UMD |
| Mesa Turnip | [`SharkyWoA/Adreno740-UMD-Mesa`](https://github.com/SharkyWoA/Adreno740-UMD-Mesa) v1.5.3 (ARM64X `vulkan_freedreno.dll`) | Vulkan driver the UMD targets at runtime |
| WDK / SDK | Windows SDK/WDK `10.0.26100` Include tree (public) | DDI headers |
| llvm-mingw | `20261117` or newer (UCRT, x86_64 host, `aarch64` + `i686` targets) | cross compiler + bundled busybox make/sh |

The pin above is the DXVK revision this UMD was built and validated against on the Pad 7.
`apply_dxvk_adreno740.py` applies the Adreno-specific patches (YCbCr P010/P016 video processor,
external KMD image import, Turnip tiler-mode default, dxbc-spv `eMinF10` fix) to that tree.

## Building on Windows x64

One-shot build (applies the DXVK patches, then builds the ARM64X and x86 UMDs):

```powershell
powershell -ExecutionPolicy Bypass -File tools/build_umd.ps1 `
    -DxvkPath C:\src\dxvk-umd `
    -WdkInc 'C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0' `
    -LlvmMingwBin C:\llvm-mingw\bin `
    -Glslang C:\llvm-mingw\bin\glslangValidator.exe
```

Outputs (see `-OutDir`, default `out/`):

| Artifact | Notes |
|---|---|
| `out/dist/adreno740_d3d11umd.dll` | ARM64X hybrid (`0xA64E`); **required** for x64-emulated apps |
| `out/dist/adreno740_d3d11umd_x86.dll` | x86 WOW64 UMD |

Use `-DryRun` to print the exact make command lines, `-SkipPatch` if the DXVK tree is already patched.

Manual equivalent (same flags the script uses):

```bash
python apply_dxvk_adreno740.py /path/to/dxvk-umd
make BUILD_DIR=out/build-arm64x DXVK_PATH=/path/to/dxvk-umd WDK_INC=/path/to/sdk/Include/10.0.26100.0 \
     GLSLANG=glslangValidator PYTHON=python3 EXTRA_FLAGS=-marm64x -j8
make BUILD_DIR=out/build-x86 PREFIX=i686-w64-mingw32 UMD_NAME=adreno740_d3d11umd_x86 \
     DEF_FILE=adreno740_d3d11umd_x86.def DXVK_PATH=/path/to/dxvk-umd WDK_INC=... GLSLANG=... PYTHON=python3 \
     EXTRA_LDFLAGS=-Wl,--kill-at -j8
```

The UMD is paired with the KMD by name: `Adreno732.inf` lists `adreno740_d3d11umd.dll` (and the
`_x86` file for WOW64). The display-adapter INF must also register `UserModeDriverName` /
`UserModeDriverNameWow` entries; see the uke KMD repository for the INF template.

## Verified on Xiaomi Pad 7 (Dec 2026)

- ARM64X UMD `12,137,984 B`, `IMAGE_FILE_MACHINE_ARM64X (0xA64E)` + ARM64EC header.
- ARM64 D3D11 probe: `D3D11CreateDevice(HW) = S_OK`, feature level `11_1`; **x64 probe: `S_OK`, FL `11_1`**
  (this is what the ARM64X build fixes).
- `mpv` HEVC 10-bit hardware decode: `vd` `d3d11[p010]`, `hw=1`, no decode errors.
- 3DMark UI opens; Steel Nomad Light **DX12** enters the workload (workload then stops ~20 s in — a separate
  DX12/WDDM stability issue, not a UMD configuration failure).

## Known issues on this device

- Task Manager reports **0% GPU utilization** (submissions bypass dxgkrnl accounting via the KMS escape
  channel) and **under-counts shared GPU memory**; the KMD-side TELM telemetry fixes utilization when a
  telemetry-capable UMD is paired.
- Zero-copy (ZC) video path with the Iris VPU currently fails `E_INVALIDARG` on the first frame; legacy
  hardware decode (`ADRENO_D3D11_VIDEO_ZC=0`) is the validated path.
- 3DMark DX12 stops ~20 s after the workload starts (separate WDDM/DX12 stability item).

## DXVK & upstream credits

- **DXVK** ([`doitsujin/dxvk`](https://github.com/doitsujin/dxvk) and the WDDM UMD branch
  [`anonymix007/dxvk` (`umd`)](https://github.com/anonymix007/dxvk/tree/umd)) — Vulkan-based D3D11
  translation layer (zlib License)
- **Droid-VM / virtio-d3d11** — WDDM D3D11 UMD architecture adapted for Adreno under AGPL-3.0-or-later
- **Triton** (`thirdparty/triton/*`, Turing Software LLC) — D3D10/D3D11 WDDM DDI translation layer (MIT)
- **VMware `winddk_compat.h`** — WDK header compatibility definitions (MIT)
- **SharkyWoA** — Adreno740/Adreno732 UMD/KMD/VPU stack, `Adreno740-UMD-Mesa`, `QcomIris` (AGPL-3.0-or-later)

See [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md) for details.

## License

This project is free software: you can redistribute it and/or modify it under the terms of the
**GNU Affero General Public License** as published by the Free Software Foundation, either **version 3** of
the License, or (at your option) any later version (`AGPL-3.0-or-later`).

This program is distributed in the hope that it will be useful, but **WITHOUT ANY WARRANTY**; without even
the implied warranty of **MERCHANTABILITY** or **FITNESS FOR A PARTICULAR PURPOSE**. See [LICENSE](LICENSE)
for the full text.
