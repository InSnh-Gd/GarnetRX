# `src/garnet-vt` structure

`libgarnetvt.dylib` implements macOS VideoToolbox hardware decode and encode for H.264, HEVC, AV1, VP9, and JPEG 5.0. All hardware video decode and encode across VideoToolbox SPI (`garnet_vt_decoder.c`, `garnet_vt_encoder.c`), `GarnetVADriver.bundle` / AppleGVA (`garnet_vt_engine.c`), and `GarnetVideoDecoder.appex` routes through **RADV Vulkan Video** over the kernel VCN0/VCN1 scheduler (per `docs/adr/0001-defer-vcn5-native-decode.md`). It is compiled with `-fvisibility=hidden`, staged inside `GarnetMetal.bundle/Contents/MacOS/libgarnetvt.dylib`, and attached through `garnet_video_device.m`.

## File groups by responsibility

### VideoToolbox SPI, policy gate, and device bridge

| Files | Responsibilities |
| --- | --- |
| `garnet_vt_decoder.c` | VideoToolbox decoder SPI registration (`garnet_vt_register_decoders_v1`), session lifecycle, DPB management, and frame decode dispatch |
| `garnet_vt_encoder.c` | VideoToolbox encoder SPI registration (`garnet_vt_register_encoders_v1`), encode session setup, and bitstream output framing |
| `garnet_vt_device.{h,c}` | RADV Vulkan Video device bridge acquisition (`garnet_metal_video_device_v2`), `GARNET_VT` / `GARNET_NO_VT` checks, and automatic SPI attach |
| `garnet_vt_gate.h`, `garnet_vt_debug.h` | Process allow/deny gate policy, VRAM budget selection, and `GARNET_VT_DEBUG` logging helper |
| `spi/CMBaseObjectSPI.h`, `spi/VTVideoDecoderSPI.h` | Minimal CoreMedia base object and VideoToolbox decoder/encoder SPI declarations |

### Vulkan Video engine, pipeline, and IOSurface plumbing

| Files | Responsibilities |
| --- | --- |
| `garnet_vt_engine.{h,c}`, `garnet_vt_session.{h,c}` | Vulkan Video queue submission, fence timeout/wedge handling, `VkVideoSessionKHR` creation, adaptive Full-BAR/Small-BAR bitstream & session memory ranking, and pre-submit DPB invalidation |
| `garnet_vt_pipeline.{h,c}` | In-flight decode/encode slot ring, non-destructive bitstream & optimal-image growth, and encode feedback query pools |
| `garnet_vt_images.{h,c}`, `garnet_vt_import.{h,c}` | Optimal image and DPB array allocation, Vulkan image barriers, and cross-API IOSurface/memory import cache (process-wide 768 MiB budget, cross-session LRU eviction, OOM self-reclaim, and GTT-to-VRAM staging spill) |
| `garnet_vt_iosurface.{h,c}`, `garnet_vt_surface_layout.h` | `CVPixelBuffer` / `IOSurface` plane mapping, NV12/P010 pitch alignment, and tile/linear copy layout math |
| `garnet_vt_sample.{h,c}`, `garnet_vt_rate.{h,c}`, `garnet_vt_reorder.{h,c}` | `CMSampleBuffer` / `CMVideoFormatDescription` builders, exact NAL-packed bitstream sizing & DPB-mutation classification, bitrate/RC property mapping, and B-frame POC/OrderHint reorder queue |

### Bitstream parsers and codec backends

| Files | Responsibilities |
| --- | --- |
| `garnet_vt_nal.{h,c}`, `garnet_vt_rbsp.h`, `garnet_vt_rbsp_writer.h` | Annex-B / length-prefixed NAL framing, DPB-mutation classification for pre-submit failures, Exp-Golomb RBSP bit reader, and RBSP bitstream writer |
| `garnet_vt_h264.{h,c}`, `garnet_vt_h264_encode.{h,c}` | H.264 SPS/PPS/slice parsing, default scaling lists, DPB reference tracking, and H.264 Vulkan Video encode parameters |
| `garnet_vt_h265.{h,c}`, `garnet_vt_h265_encode.{h,c}` | HEVC VPS/SPS/PPS/slice parsing, reference picture sets, and HEVC Vulkan Video encode parameters |
| `garnet_vt_av1.{h,c}`, `garnet_vt_av1_bits.h`, `garnet_vt_av1_decode.{h,c}`, `garnet_vt_av1_encode.{h,c}` | AV1 OBU bit reader, sequence/frame header parser, reference slot tracker & failure DPB reset, and AV1 encode descriptor builder |
| `garnet_vt_vp9.{h,c}` | VP9 uncompressed header parser, reference frame refresh tracking & failure DPB reset, and Vulkan Video picture assembly |
| `garnet_vt_jpeg.{h,c}`, `garnet_vt_jpeg_pure.h` | Baseline JPEG marker/Huffman/quantization parsing and VCN JPEG 5.0 descriptor packing |

## Pure-logic headers and host ASan+UBSan tests

All offline tests compile on Linux and macOS with `-fsanitize=address,undefined` without macOS VideoToolbox frameworks:

| Logic unit / pure header | Host test binary (`tests/`) |
| --- | --- |
| `garnet_vt_jpeg_pure.h`, `garnet_vt_jpeg.c` | `tests/test-vt-codecs.c` (and kernel ring pair `src/garnet/tests/jpeg5_ring_test.cpp`); on a Garnet GPU, `tests/test-jpeg-live.c` (`make jpeg-live`) |
| `garnet_vt_level_pure.h` | `tests/test-vt-codecs.c` |
| `garnet_vt_h264*`, `garnet_vt_h265*`, `garnet_vt_av1*`, `garnet_vt_vp9*`, `garnet_vt_reorder.c`, `garnet_vt_images.c`, `garnet_vt_surface_layout.h` | `tests/test-vt-codecs.c` |
| `garnet_vt_gate.h`, `garnet_vt_device.c`, `garnet_vt_engine.c`, `garnet_vt_session.c`, `garnet_vt_pipeline.c`, `garnet_vt_import.c` | `tests/test-vt-hardening.c` |

## Building and testing

```sh
make -C src/garnet-vt/tests test
make -C src/garnet-vt VK_INCLUDE=/path/to/mesa/include
```
