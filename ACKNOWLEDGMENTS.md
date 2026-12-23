# Acknowledgments

Garnet is an independent, MIT-licensed macOS graphics, display, compute, and video driver for AMD RDNA 4 (Navi 44 and Navi 48) GPUs on x86_64. It builds on open-source hardware definitions, compiler stacks, and community research from the projects below.

Full verbatim license texts and redistribution notices are kept in [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt).

## Upstream Open-Source Foundations

### AMD Open-Source Hardware Headers, DML2.1, and FidelityFX
- **Linux `amdgpu` ASIC register headers** (MIT, Advanced Micro Devices, Inc.): Register offsets and bitfield definitions used to generate and cross-check `src/dcn41/dcn41_regs.h` and register tables under `src/garnet/src/amd/`. Linux `amdgpu` driver C sources (GPL-2.0) are consulted only as hardware documentation and are not copied into Garnet.
- **AMD DML2.1 Display Mode Library** (MIT, Advanced Micro Devices, Inc.): DCN 4.01 display mode validation and bounding-box solver vendored in `src/garnet/src/dcn/dml21/` from upstream Linux kernel sources.
- **AMD FidelityFX SDK v2.4.0** (MIT, Advanced Micro Devices, Inc., [GPUOpen-LibrariesAndSDKs/FidelityFX-SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK)): External FSR 3.1.6 upscaling and frame-interpolation shaders packaged for Garnet's MetalFX backend.
- **AMD GPU Firmware** (`LICENSE.amdgpu`, `linux-firmware`): Selected microcode blobs are fetched externally and bundled only in release payloads under AMD's redistribution license; no binary firmware is stored in this repository.

### Mesa, RADV, and ACO
- **[Mesa](https://gitlab.freedesktop.org/mesa/mesa)** (MIT): Upstream Vulkan 1.4 RADV driver, ACO GFX12 shader compiler, Vulkan Video codec support, and `libdrm` / DRM UAPI MIT headers that underpin Garnet's Darwin RADV fork (`libvulkan_radeon.dylib`).

### `lemonade-sdk/mac-amdgpu`
- **[mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu)** (MIT, Copyright (c) 2026 Geramy Loveless): Direct upstream reference and x86_64 IOKit port foundation for RDNA 4 IP-block bring-up sequences under `src/garnet/src/amd/` (`gfx`, `gmc`, `psp`, `smu`, `sdma`, `mes`, `ih`, `cp`, `rlc`, `imu`).

### `steelbrain/metal2vulkan`
- **[metal2vulkan](https://github.com/steelbrain/metal2vulkan)** (LGPL-3.0-or-later): Upstream Metal AIR to SPIR-V translator powering `libgarnetxlate.dylib`, which `GarnetMetal.bundle` loads dynamically at runtime. No LGPL source code is stored in this repository; verbatim copies of LGPL-3.0, GPL-3.0, and corresponding-source instructions ship in `third-party/` and every release DMG.

### LLVM, Khronos Vulkan-Loader, and SPIRV-Tools
- **[LLVM Project](https://github.com/llvm/llvm-project)** (Apache-2.0 WITH LLVM-exception): Minimal single- and double-precision IEEE-754 soft-float builtins from `compiler-rt/lib/builtins`, vendored in `src/garnet/src/dcn/softfloat/` so kernel-mode DML2.1 code runs without hardware FPU/SIMD instructions, along with LLVM/Clang cross-compilation and AMDGCN assembly tooling.
- **[Khronos Vulkan-Loader](https://github.com/KhronosGroup/Vulkan-Loader)** (Apache-2.0): External thin x86_64 Vulkan ICD loader (`/Library/Vulkan/lib/libvulkan.1.dylib`) built via `tools/rdna4/build-vulkan-loader.sh` for native Vulkan applications.
- **[clspv](https://github.com/google/clspv)** (Apache-2.0): OpenCL C to Vulkan SPIR-V compiler, shipped with one Garnet patch (`third-party/clspv/`) and run by `libgarnetopencl.dylib`. It contains LLVM, Clang, and libclc.
- **[Khronos SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools)** (Apache-2.0): SPIR-V validation and disassembly tooling (`spirv-val`, `spirv-dis`) used across shader translation and offline verification suites.

### Apple WebKit VideoToolbox SPI Headers
- **[WebKit](https://github.com/WebKit/WebKit)** (BSD 2-Clause, Apple Inc.): CoreMedia and VideoToolbox decoder SPI declarations (`CMBaseObjectSPI.h`, `VTVideoDecoderSPI.h`) in `src/garnet-vt/spi/`.

### macOS Boot and Trust-Anchor Ecosystem
- **[AMFIAnchor](https://github.com/b00t0x/AMFIAnchor)** (BSD 3-Clause, Copyright (c) 2026 b00t0x): Optional OpenCore trust-anchor kernel extension interface paired with Garnet's codeless `GarnetAnchorInjector.kext` so macOS AMFI can remain active without `amfi=0x80`.
- **Acidanthera / OpenCore & Lilu** (BSD 3-Clause): Bootloader and kernel-extension ecosystem supporting x86_64 macOS hardware bring-up.

## Community RDNA 4 Research & Architectural Inspiration

Garnet's standalone implementation benefited from the broader community researching AMD RDNA 4 hardware on macOS, including early exploration by:
- **[Cobalt64](https://github.com/Almosst-DEV/Cobalt64)** — early Navi 48 macOS bring-up, IOKit user-client concepts, and Metal-over-RADV research.
- **[RDNA4FB](https://github.com/somestupidgirl/RDNA4FB)** (Sunneva N. Mariu) — early Navi 48 BAR5 mapping, indirect VRAM access, and on-die IP discovery research.
- **H-Sami** — early Navi 44 SKU identification and bring-up documentation.

## Disclaimer

Garnet is an independent open-source project. AMD, Apple, Khronos, Mesa, and the projects listed above do not sponsor, endorse, or affiliate with Garnet.
