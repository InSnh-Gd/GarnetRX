# Garnet GPU examples

This directory contains three standalone graphics and neural-rendering demos for RDNA 4 hardware plus a reference MetalFX frame-generation plugin template. Nothing under `examples/` links into `Garnet.kext`, `GarnetMetal.bundle`, or release DMGs, and no large binary assets are checked into Git.

The three GPU demos (`dgf-mesh/`, `ntbc-decode/`, `gi-nrc-shootout/`) generate deterministic procedural scenes and materials at runtime, accept optional external `.obj` meshes or `.ppm` textures, and run in both headless benchmark mode (`--headless`) and interactive native macOS Cocoa window mode (`--window`, built with stock Xcode Command Line Tools without Homebrew or GLFW).

## Demos

### 1. `dgf-mesh/`: 128-byte Dense Geometry Format (Vulkan 1.4 and Metal 3/4 mesh shaders)

`dgf_block_pure.h` encodes indexed triangle meshes into 128-byte cache-line blocks. Each block packs a 20-byte header (`magic = 0x6`), 1 to 64 vertices and triangles, variable 1 to 16 bits/axis local offsets, a shared 8-bit IEEE exponent, a signed 24-bit integer grid anchor for crack-free boundaries, forward vertex offsets, and backward 2-bit generalized triangle strips (`RESTART`/`EDGE1`/`EDGE2`/`BACKTRACK`) with `is_first` flags and variable-width reuse indices.

- Vulkan 1.4 (`VK_EXT_mesh_shader`): `shaders/dgf_task.glsl`, `shaders/dgf_mesh.glsl`, and `shaders/dgf_frag.glsl` perform frustum culling with `subgroupBallot`, coalesced 128-byte LDS fetches, and parallel subgroup prefix-sum strip decoding.
- Metal 3/4 (`dgf_metal.m`, `shaders/dgf_mesh.metal`): `[[object]]`, `[[mesh]]`, and `[[fragment]]` shaders decode the same 128-byte DGF buffer using `simd_prefix_exclusive_sum`.

Rasterization mesh-shader decoding runs at full hardware speed on RDNA 4 (~2.8 B/tri, >6× compression over raw FP32 vertices plus `uint32` indices). Fixed-function DGF BVH leaf traversal for ray tracing remains a future silicon feature.

### 2. `ntbc-decode/`: Neural Texture Block Compression (decode to BCn via WMMA)

`ntbc_codec_pure.h` compresses 9-channel PBR material stacks (Albedo RGB + Normal XYZ + ORM) into a 4-level OCP FP8 E4M3 quantized latent pyramid (~6.57 bpp at 4K compared to 24 bpp for standard BC7 + BC5 + BC7) plus a compact 3×64 SELU/Sigmoid MLP (`48 -> 64 -> 64 -> 64 -> 16`, ~12.5 KiB FP8 weights). Analytical PCA projectors pack decoded texels directly into standard BC1, BC4, BC5, and BC7 Mode 6 GPU blocks so rendering fragment shaders need no changes.

- Vulkan 1.4 (`ntbc_vulkan.h`, `shaders/ntbc_decode_fp8.comp`, `shaders/ntbc_decode_fp16.comp`): single-pass fused Wave32 `16×16×16` `VK_KHR_cooperative_matrix` decoder using `VK_EXT_shader_float8` (`floate4m3_t`) with automatic FP16 fallback.
- Metal 4 (`ntbc_metal.m`, `shaders/ntbc_decode.metal`): runs `mpp::tensor_ops::matmul2d` over `256×256` cache-resident streaming virtual-texture pages.

### 3. `gi-nrc-shootout/`: spatial hash radiance cache (GI-1.2) vs. batched WMMA online NRC

`gi_nrc_common_pure.h` builds a procedural multi-bounce indoor scene (colored walls, matte pillar, glossy sphere, and a dynamic moving area light) paired with a multi-bounce CPU reference path tracer for ground-truth PSNR and MSE scoring.

- Mode A (GI-1.2 hash grid): world-space quantized spatial hash table with open-addressing linear probing, temporal exponential moving average (EMA), and age-based eviction (`shaders/gi_hash_update.comp`, `shaders/gi_hash_query.comp` using `uint64` CAS and FP32 atomics).
- Mode B (batched WMMA online NRC): 4-level spatial hash-grid encoding plus a 2-hidden-layer 64-wide bias-free MLP (`32 -> 64 -> 64 -> 16`) trained online each frame from suffix rays with Adam and EMA shadow weights (`shaders/nrc_infer_wmma.comp`, `shaders/nrc_train_online.comp`).

The shootout reports `ms/frame`, cache VRAM footprint, pre-jump and post-jump PSNR and MSE against the reference path tracer, and recovery frames after an abrupt lighting change.

### 4. `fx-plugin-template/`: reference MetalFX frame-generation plugin

A minimal C plugin bundle implementing the public Garnet plugin ABI v1 (`sdk/include/garnet_plugin_v1.h`, `sdk/include/garnet_framegen_v1.h`). It demonstrates symbol export, bundle layout (`*.garnetfx`), zero-allocation frame-generation hooks, and installation through `garnetctl plugin` or the `Garnet.app` MetalFX & Plugins tab. See [fx-plugin-template/README.md](fx-plugin-template/README.md) for build and packaging instructions.

## Building and running

### Linux offline build and verification

Run all ASan+UBSan unit tests, compile and validate all 9 Vulkan 1.4 SPIR-V shaders with `spirv-val`, and run headless smoke benchmarks:

```bash
make -C examples BUILD=/tmp/garnet-examples-build test
```

### macOS native build (Xcode Command Line Tools only)

```bash
make -C examples BUILD=/tmp/garnet-examples-build macos
```

If Vulkan headers live under a custom SDK path, pass `VULKAN_SDK=/path/to/vulkan-sdk` (or `ENABLE_VULKAN=1 VULKAN_INC=-I/path/to/include`). Both Metal and Vulkan paths build and load without external package managers.

### Example CLI runs

```bash
# DGF-SDK: procedural 1M-triangle torus (headless Vulkan vs Metal benchmark)
/tmp/garnet-examples-build/dgf-mesh --headless --tris 1000000 --api both --shader-dir /tmp/garnet-examples-build/shaders

# DGF-SDK: interactive Cocoa/Metal viewer with custom Wavefront .obj mesh
/tmp/garnet-examples-build/dgf-mesh --window --mesh model.obj --shader-dir examples/dgf-mesh/shaders

# NTBC: decode procedural PBR material and write a side-by-side reference/decoded PPM
/tmp/garnet-examples-build/ntbc-decode --headless --res 256 --dump-ppm /tmp/ntbc_split.ppm --shader-dir /tmp/garnet-examples-build/shaders

# NTBC: interactive A/B split-screen viewer on a custom PPM texture (keys: 1/2/3 map, Space split, W error heatmap)
/tmp/garnet-examples-build/ntbc-decode --window --texture albedo.ppm

# GI-1.2 vs Online NRC: headless A/B shootout with dynamic light jump at frame 12
/tmp/garnet-examples-build/gi-nrc-shootout --headless --width 128 --height 128 --frames 24 --light-jump 12 --dump-ppm /tmp/gi_nrc_ab.ppm --shader-dir /tmp/garnet-examples-build/shaders

# GI-1.2 vs Online NRC: interactive live A/B window (keys: 1=GI-1.2, 2=NRC, 3/Space=Split, L=Light jump)
/tmp/garnet-examples-build/gi-nrc-shootout --window
```
