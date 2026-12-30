# Memory Placement and Unified-Memory Code

What Metal code written for unified memory costs on a discrete GPU, and where buffers live.

---

## 1. Baseline on RX 9060 XT (`0.4.0-alpha`)

- **Status**: Measured, no decision taken yet
- **Date**: 2026-12-30
- **Repos**: `Garnet` (`src/garnet-metal/tests/test-uma-sampling.m`, `run-uma-sampling.sh`)

One run of `run-uma-sampling.sh baseline` on macOS 26 with the default settings. All data checks passed and the GPU reported no fault. `0.3.2` gives the same CPU and readback numbers for the two default probes that were repeated on it.

### Bandwidth by storage mode

| Mode | CPU write, 1 thread | CPU read, 1 thread | CPU streaming read, 1 thread | One CPU load | GPU read | GPU store |
|---|---|---|---|---|---|---|
| Shared (in VRAM) | 19 GB/s | **18 MB/s** | 1.1 GB/s | 693 ns | 305 GB/s | 193 GB/s |
| Shared with `GARNET_SHARED_VRAM=0` (in system memory) | 28 GB/s | 28 GB/s | 29 GB/s | 13 ns | 17 GB/s | 24 GB/s |
| Managed | 29 GB/s | 29 GB/s | 25 GB/s | 14 ns | 305 GB/s | 175 GB/s |
| `newBufferWithBytesNoCopy` | 29 GB/s | 29 GB/s | 30 GB/s | 12 ns | 17 GB/s | 24 GB/s |
| Private | - | - | - | - | 305 GB/s | 174 GB/s |

### Common operations

| Operation | Default | `GARNET_SHARED_VRAM=0` |
|---|---|---|
| Copy 32 MiB from Private to Shared and read it on the CPU | **1878 ms** | 4.3 ms |
| The same into a NoCopy buffer | 4.4 ms | 4.4 ms |
| Commit, wait, read 4 bytes (4 KiB buffer) | 24 us | 25 us |
| `synchronizeResource:` on 64 MiB after a 4 KiB GPU write | 2645 us | not measured |
| Blit of only the 4 KiB that changed | 27 us | not measured |
| Create a NoCopy buffer of 32 MiB / 256 MiB | 0.6 ms / 5.3 ms | not measured |
| Read-only mapped file of 256 MiB, GPU read | 303 GB/s | not measured |

### Open problems
- A Shared buffer in VRAM is slow to read for the CPU, because every load goes over PCIe uncached. A program that reads GPU results from a large Shared buffer is over 400 times slower than from system memory. Putting all Shared buffers in system memory is no answer: the GPU then reads them at 17 instead of 305 GB/s.
- `synchronizeResource:` copies the whole buffer, also when the GPU wrote only a small part of it.

## Change Log
- `2026-12-30`: Added the first baseline.
