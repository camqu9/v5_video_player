# V5 Video Player (V1 & V2 Streaming Video Codec for VEX V5)

High-performance streaming video player and codec for the VEX V5 Robot Brain screen (`480x240` @ up to `60 FPS`), combining spatial + temporal prediction, LZ4-HC block compression, ARM Cortex-A9 NEON SIMD color conversion, dirty-strip screen blitting, and full backward compatibility with V1 `.v5p` / `.v5y` files.

## Proof of Concept

![Proof of Concept](demo.webp)

## Codec Highlights

### V2 Codec (`V5P2`, Default)
- **Zero-Byte `REPEAT` Frames**: Duplicate frames (e.g. 24/30 FPS video packed at 60 FPS, pauses, static shots) take only the 4-byte chunk tag (`0` bytes of SD payload, `0` LZ4 work, `0` color math, `0` display blits).
- **Spatial Scanline Prediction (`INTRA_UP`)**: Keyframes evaluate vertical row-delta prediction per plane before LZ4-HC compression, shrinking lossless keyframes significantly while reconstructing in `< 0.02 ms` via single-cycle NEON `vaddq_u8`.
- **Closed-Loop Temporal P-Frames (`DELTA_RAW` / `DELTA_UP`)**: Encodes inter-frame residuals (`cur - prev` mod 256, with optional vertical prediction and drift-free temporal deadzone) and automatically picks the smallest representation per frame (`REPEAT`, `INTRA_RAW`, `INTRA_UP`, `DELTA_RAW`, `DELTA_UP`, or `RAW_UNCOMP`).
- **Dirty-Strip Conversion & Sub-Band Blitting**: Fused NEON delta-addition + non-zero detection skips unchanged scanline pairs during YUV/RGB conversion and blits only the active vertical bounding band via `vexDisplayCopyRect`.
- **Planar Pixel Formats**:
  - `yuv` (`YUV420p`, default, 12 bpp): Dual-row `2x8` NEON BT.709 converter sharing chroma across scanline pairs.
  - `rgb565` (`RGB565` `[LO, HI]` planes, 16 bpp): Zero-matrix bit-shift NEON unpack for minimal CPU usage.
  - `rgb` (`RGB24` `[R, G, B]` planes, 24 bpp): Full 24-bit planar RGB.

### V1 Codec (`V5YZ` / `V5YU` / `V5RZ` / `V5RU`)
- **100% Supported**: Existing V1 files play automatically in `v5p.hpp` and `v5p_player.py` (and also benefit from the faster dual-row `2x8` NEON BT.709 converter and 128 KB SD read-ahead buffer).
- Can still be generated anytime via `pack_v5p.py --codec-version 1`.

## Quick Usage

```bash
# Encode V2 lossless (default, ~2.3x smaller than V1 lossless)
python3 pack_v5p.py input.mp4 output.v5p

# Encode V2 lossy (~30x+ compression ratio, ~0.3 MB/s SD card bandwidth @ 60 FPS)
python3 pack_v5p.py --lossy input.mp4 output.v5p

# Encode V2 planar RGB565 (zero color-matrix math on V5 Brain)
python3 pack_v5p.py --format rgb565 --lossy input.mp4 output.v5p

# Encode legacy V1 format if needed
python3 pack_v5p.py --codec-version 1 input.mp4 output_v1.v5p

# Desktop playback / benchmark (supports both V1 and V2)
python3 v5p_player.py output.v5p --play
python3 v5p_player.py output.v5p --benchmark
```

## Structure
- `pack_v5p.py`: Multi-threaded Python encoder supporting local files and online streams (`yt-dlp`) in both V2 and V1 formats.
- `v5p_player.py`: Desktop reference player, frame exporter, and decoder benchmark for V1 & V2 files.
- `lz4 to rgb disp + main logic/`: PROS C++ project with `include/v5p.hpp` and robot control / SD root playlist cycling in `src/main.cpp`.
