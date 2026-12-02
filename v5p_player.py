#!/usr/bin/env python3
"""
v5p_player.py - Reference player, decoder & benchmark tool for V1 and V2 V5P files.

Supports all V1 magics ("V5YZ", "V5YU", "V5RZ", "V5RU") and V2 ("V5P2" with
YUV420p, planar RGB565, and planar RGB24, including REPEAT / INTRA_RAW /
INTRA_UP / DELTA_RAW / DELTA_UP / RAW_UNCOMP frame types).
Implements the exact integer BT.709 limited-range math and RGB565 bit-expansion
used in v5p.hpp for pixel-exact desktop verification.
"""

import argparse
import os
import struct
import sys
import time
import numpy as np

try:
    import lz4.block
except ImportError:
    import ctypes
    import ctypes.util

    def _load_liblz4():
        candidates = []
        found = ctypes.util.find_library("lz4")
        if found:
            candidates.append(found)
        candidates.extend(["liblz4.so.1", "liblz4.so", "liblz4.dylib", "lz4.dll"])
        for cand in candidates:
            try:
                return ctypes.CDLL(cand)
            except OSError:
                continue
        return None

    _liblz4 = _load_liblz4()
    if _liblz4 is None:
        raise ImportError(
            "Neither python 'lz4' package nor system 'liblz4' shared library could be found.\n"
            "Please run: pip install lz4"
        )

    _liblz4.LZ4_decompress_safe.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
    _liblz4.LZ4_decompress_safe.restype = ctypes.c_int

    class _LZ4Block:
        @staticmethod
        def decompress(source, uncompressed_size):
            buf = ctypes.create_string_buffer(uncompressed_size)
            decomp_len = _liblz4.LZ4_decompress_safe(source, buf, len(source), uncompressed_size)
            if decomp_len < 0:
                raise RuntimeError("LZ4 decompression failed")
            return buf.raw[:decomp_len]

    class _LZ4Module:
        block = _LZ4Block()

    lz4 = _LZ4Module()

try:
    import cv2
except ImportError:
    cv2 = None

V1_MAGICS = {
    b"V5YZ": {"version": 1, "format": "yuv", "compressed": True, "desc": "V1 YUV420 + LZ4"},
    b"V5YU": {"version": 1, "format": "yuv", "compressed": False, "desc": "V1 YUV420 Raw"},
    b"V5RZ": {"version": 1, "format": "rgb_interleaved", "compressed": True, "desc": "V1 RGB24 + LZ4"},
    b"V5RU": {"version": 1, "format": "rgb_interleaved", "compressed": False, "desc": "V5P V1 RGB24 Raw"},
}

V2_FORMATS = {
    0: ("yuv", "V2 YUV420p (Spatial+Temporal+LZ4)"),
    1: ("rgb565_planar", "V2 RGB565 Planar (Spatial+Temporal+LZ4)"),
    2: ("rgb_planar", "V2 RGB24 Planar (Spatial+Temporal+LZ4)"),
}

V5P2_REPEAT     = 0
V5P2_INTRA_RAW  = 1
V5P2_INTRA_UP   = 2
V5P2_DELTA_RAW  = 3
V5P2_DELTA_UP   = 4
V5P2_RAW_UNCOMP = 5

HEADER_STRUCT = "<4sHHHHI"
HEADER_SIZE = struct.calcsize(HEADER_STRUCT)


def read_header(f):
    raw = f.read(HEADER_SIZE)
    if len(raw) != HEADER_SIZE:
        raise ValueError("File too short to contain a valid 16-byte V5P header")
    magic, width, height, fps, flags, frame_count = struct.unpack(HEADER_STRUCT, raw)

    if magic == b"V5P2":
        fmt_id = flags & 0x07
        if fmt_id not in V2_FORMATS:
            raise ValueError(f"Unsupported V5P2 pixel format id: {fmt_id}")
        fmt_name, desc = V2_FORMATS[fmt_id]
        return {
            "version": 2,
            "magic": "V5P2",
            "format": fmt_name,
            "compressed": True,
            "desc": desc,
            "width": width,
            "height": height,
            "fps": fps if fps > 0 else 30,
            "reserved": flags,
            "flags": flags,
            "frame_count": frame_count,
        }

    if magic in V1_MAGICS:
        info = V1_MAGICS[magic]
        return {
            "version": 1,
            "magic": magic.decode("ascii", errors="replace"),
            "format": info["format"],
            "compressed": info["compressed"],
            "desc": info["desc"],
            "width": width,
            "height": height,
            "fps": fps if fps > 0 else 30,
            "reserved": flags,
            "flags": flags,
            "frame_count": frame_count,
        }

    valid = ", ".join([m.decode() for m in V1_MAGICS] + ["V5P2"])
    raise ValueError(f"Bad magic {magic!r}, expected one of [{valid}]")


def _plane_shapes(fmt, width, height):
    if fmt == "yuv":
        return [(height, width), (height // 2, width // 2), (height // 2, width // 2)]
    if fmt == "rgb565_planar":
        return [(height, width), (height, width)]
    return [(height, width), (height, width), (height, width)]


def _undo_up_filter_inplace(arr_1d, shapes):
    off = 0
    for rows, cols in shapes:
        n = rows * cols
        pl = arr_1d[off : off + n].reshape(rows, cols)
        if rows > 1:
            pl[:] = (np.cumsum(pl.astype(np.uint32), axis=0) & 0xFF).astype(np.uint8)
        off += n


def _frame_byte_size(fmt, width, height):
    if fmt == "yuv":
        return width * height + 2 * ((width // 2) * (height // 2))
    if fmt == "rgb565_planar":
        return width * height * 2
    return width * height * 3


def read_frames(f, width, height, compressed=True, fmt="yuv", version=1, frame_count=0):
    """
    Yields reconstructed frame byte buffers.
    Maintains backward compatibility with V1 signature while supporting V2 when version=2.
    """
    if fmt == "rgb":
        fmt = "rgb_interleaved" if version == 1 else "rgb_planar"
    frame_size = _frame_byte_size(fmt, width, height)

    if version == 1:
        while True:
            if compressed:
                size_raw = f.read(4)
                if len(size_raw) < 4:
                    return
                (compressed_size,) = struct.unpack("<I", size_raw)
                if compressed_size == 0 or compressed_size > (1 << 28):
                    raise ValueError(f"Implausible V1 compressed frame size: {compressed_size}")
                comp = f.read(compressed_size)
                if len(comp) != compressed_size:
                    raise ValueError("Unexpected EOF reading V1 compressed frame data")
                raw = lz4.block.decompress(comp, uncompressed_size=frame_size)
                if len(raw) != frame_size:
                    raise ValueError(f"Decompressed size mismatch: got {len(raw)}, expected {frame_size}")
                yield raw
            else:
                raw = f.read(frame_size)
                if len(raw) < frame_size:
                    return
                yield raw
    else:
        shapes = _plane_shapes(fmt, width, height)
        state = np.zeros(frame_size, dtype=np.uint8)
        cached_bytes = None
        decoded = 0
        while True:
            if frame_count > 0 and decoded >= frame_count:
                return
            tag_raw = f.read(4)
            if len(tag_raw) < 4:
                return
            (tag,) = struct.unpack("<I", tag_raw)
            ftype = (tag >> 29) & 0x7
            ps = tag & 0x1FFFFFFF

            if ftype == V5P2_REPEAT:
                if ps != 0:
                    raise ValueError(f"Non-zero payload size on V5P2_REPEAT: {ps}")
                if cached_bytes is None:
                    cached_bytes = state.tobytes()
            elif ftype == V5P2_RAW_UNCOMP:
                raw = f.read(ps)
                if ps != frame_size or len(raw) != frame_size:
                    raise ValueError("Bad V5P2_RAW_UNCOMP payload")
                state = np.frombuffer(raw, dtype=np.uint8).copy()
                cached_bytes = raw
            elif ftype in (V5P2_INTRA_RAW, V5P2_INTRA_UP):
                comp = f.read(ps)
                if len(comp) != ps:
                    raise ValueError("Unexpected EOF reading V5P2 intra frame")
                raw = lz4.block.decompress(comp, uncompressed_size=frame_size)
                state = np.frombuffer(raw, dtype=np.uint8).copy()
                if ftype == V5P2_INTRA_UP:
                    _undo_up_filter_inplace(state, shapes)
                    cached_bytes = state.tobytes()
                else:
                    cached_bytes = raw
            elif ftype in (V5P2_DELTA_RAW, V5P2_DELTA_UP):
                comp = f.read(ps)
                if len(comp) != ps:
                    raise ValueError("Unexpected EOF reading V5P2 delta frame")
                raw = lz4.block.decompress(comp, uncompressed_size=frame_size)
                delta = np.frombuffer(raw, dtype=np.uint8).copy()
                if ftype == V5P2_DELTA_UP:
                    _undo_up_filter_inplace(delta, shapes)
                np.add(state, delta, out=state, casting="unsafe")
                cached_bytes = state.tobytes()
            else:
                raise ValueError(f"Unknown V5P2 frame type: {ftype}")

            decoded += 1
            yield cached_bytes


def i420_to_rgb_bt709(raw, width, height):
    """Exact match to v5p.hpp's integer BT.709 limited-range YUV420p -> RGB888."""
    y_size = width * height
    c_size = y_size // 4
    cw, ch = width // 2, height // 2

    y_plane = np.frombuffer(raw, dtype=np.uint8, count=y_size).reshape(height, width).astype(np.int32)
    cb_plane = np.frombuffer(raw, dtype=np.uint8, count=c_size, offset=y_size).reshape(ch, cw).astype(np.int32)
    cr_plane = np.frombuffer(raw, dtype=np.uint8, count=c_size, offset=y_size + c_size).reshape(ch, cw).astype(np.int32)

    cb_up = np.repeat(np.repeat(cb_plane, 2, axis=0), 2, axis=1)[:height, :width]
    cr_up = np.repeat(np.repeat(cr_plane, 2, axis=0), 2, axis=1)[:height, :width]

    Y = (y_plane - 16) * 298
    Cb = cb_up - 128
    Cr = cr_up - 128

    r = (Y + 459 * Cr + 128) >> 8
    g = (Y - 55 * Cb - 136 * Cr + 128) >> 8
    b = (Y + 541 * Cb + 128) >> 8

    rgb = np.stack([r, g, b], axis=-1)
    return np.clip(rgb, 0, 255).astype(np.uint8)


def frame_to_rgb(raw, fmt, width, height):
    pc = width * height
    if fmt == "yuv":
        return i420_to_rgb_bt709(raw, width, height)
    if fmt == "rgb565_planar":
        lo = np.frombuffer(raw, dtype=np.uint8, count=pc, offset=0).reshape(height, width)
        hi = np.frombuffer(raw, dtype=np.uint8, count=pc, offset=pc).reshape(height, width)
        r8 = (hi & 0xF8) | (hi >> 5)
        g6 = ((hi & 0x07) << 3) | (lo >> 5)
        g8 = (g6 << 2) | (g6 >> 4)
        b5 = lo & 0x1F
        b8 = (b5 << 3) | (b5 >> 2)
        return np.stack([r8, g8, b8], axis=-1)
    if fmt == "rgb_planar":
        r = np.frombuffer(raw, dtype=np.uint8, count=pc, offset=0).reshape(height, width)
        g = np.frombuffer(raw, dtype=np.uint8, count=pc, offset=pc).reshape(height, width)
        b = np.frombuffer(raw, dtype=np.uint8, count=pc, offset=pc * 2).reshape(height, width)
        return np.stack([r, g, b], axis=-1)
    return np.frombuffer(raw, dtype=np.uint8, count=pc * 3).reshape((height, width, 3))


def run_benchmark(filepath):
    file_sz = os.path.getsize(filepath)
    with open(filepath, "rb") as f:
        hdr = read_header(f)
        w, h = hdr["width"], hdr["height"]
        fmt = hdr["format"]
        print(f"[*] Benchmarking {filepath} ({file_sz/1e6:.2f} MB)...")
        print(f"    Format: {hdr['desc']} | Resolution: {w}x{h} | Header FPS: {hdr['fps']}")

        t0 = time.time()
        count = 0
        total_bytes = 0
        for raw in read_frames(
            f, w, h, compressed=hdr["compressed"], fmt=fmt, version=hdr["version"], frame_count=hdr["frame_count"]
        ):
            total_bytes += len(raw)
            _ = frame_to_rgb(raw, fmt, w, h)
            count += 1

        elapsed = time.time() - t0
        fps = count / elapsed if elapsed > 0 else 0
        mb_per_sec = (total_bytes / 1e6) / elapsed if elapsed > 0 else 0
        ratio = total_bytes / file_sz if file_sz > 0 else 0
        print(f"[+] Benchmark Complete:")
        print(f"    Decoded {count} frames in {elapsed:.2f}s ({ratio:.2f}x compression ratio)")
        print(f"    Python Reference Throughput: {fps:.1f} FPS ({mb_per_sec:.2f} MB/s uncompressed)")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input", help="Input .v5p / .v5y file (V1 or V2)")
    ap.add_argument("--play", action="store_true", help="Play back in a desktop window (Space=Pause, R=Rewind, H=HUD, Q=Quit)")
    ap.add_argument("--loop", action="store_true", help="Loop playback continuously when --play is used")
    ap.add_argument("--out", help="Write decoded video to an image (with --frame) or video file (e.g. check.mp4)")
    ap.add_argument("--frame", type=int, help="Decode single frame index (0-based) for preview or export")
    ap.add_argument("--start-frame", type=int, default=0, help="First frame index for range export (default: 0)")
    ap.add_argument("--end-frame", type=int, help="Last frame index for range export (inclusive)")
    ap.add_argument("--benchmark", action="store_true", help="Measure decoding & color conversion FPS without GUI overhead")
    args = ap.parse_args()

    if not os.path.exists(args.input):
        sys.exit(f"[!] Error: File '{args.input}' not found")

    if args.benchmark:
        run_benchmark(args.input)
        return

    if (args.play or args.out or args.frame is not None) and cv2 is None:
        sys.exit("[!] Error: opencv-python is required for playback, display, and export. Run: pip install opencv-python")

    with open(args.input, "rb") as f:
        hdr = read_header(f)
        print(
            f"[*] {args.input}: [{hdr['magic']} - {hdr['desc']}] {hdr['width']}x{hdr['height']} @ {hdr['fps']}fps, "
            f"{hdr['frame_count']} frames"
        )

        w, h = hdr["width"], hdr["height"]
        fmt = hdr["format"]
        fps = hdr["fps"]
        frame_duration = 1.0 / fps

        start_idx = args.frame if args.frame is not None else args.start_frame
        end_idx = args.frame if args.frame is not None else args.end_frame

        writer = None
        if args.out and args.frame is None:
            fourcc = cv2.VideoWriter_fourcc(*"mp4v")
            writer = cv2.VideoWriter(args.out, fourcc, fps, (w, h))

        paused = False
        show_hud = True
        live_fps = float(fps)

        def render_display(bgr_img, frame_num):
            if not show_hud:
                cv2.imshow("V5P Player", bgr_img)
                return
            disp = bgr_img.copy()
            state_str = "PAUSED" if paused else f"{live_fps:4.1f} FPS"
            cur_sec = frame_num / fps
            tot_sec = hdr["frame_count"] / fps if hdr["frame_count"] else 0.0
            hud_text = (
                f"[{hdr['magic']}] {int(cur_sec)//60:02d}:{int(cur_sec)%60:02d}/"
                f"{int(tot_sec)//60:02d}:{int(tot_sec)%60:02d} | {state_str}"
            )
            cv2.putText(disp, hud_text, (10, 20), cv2.FONT_HERSHEY_SIMPLEX, 0.45, (0, 0, 0), 2)
            cv2.putText(disp, hud_text, (10, 20), cv2.FONT_HERSHEY_SIMPLEX, 0.45, (0, 255, 255), 1)
            cv2.imshow("V5P Player", disp)

        keep_playing = True
        total_decoded = 0

        while keep_playing:
            f.seek(HEADER_SIZE)
            play_epoch = time.perf_counter()
            fps_win_t0 = play_epoch
            fps_win_frames = 0
            rewind = False
            prev_raw = None
            prev_bgr = None

            for i, raw in enumerate(
                read_frames(
                    f, w, h, compressed=hdr["compressed"], fmt=fmt, version=hdr["version"], frame_count=hdr["frame_count"]
                )
            ):
                if i < start_idx:
                    continue
                if end_idx is not None and i > end_idx:
                    break

                target_time = play_epoch + (i - start_idx + 1) * frame_duration

                # Drop display work if GUI/Wayland fell behind by >1 frame (unless exporting or paused)
                if args.play and writer is None and not paused and args.frame is None:
                    if time.perf_counter() > target_time + frame_duration:
                        total_decoded += 1
                        continue

                if raw is prev_raw and prev_bgr is not None:
                    bgr = prev_bgr
                else:
                    rgb = frame_to_rgb(raw, fmt, w, h)
                    bgr = cv2.cvtColor(rgb, cv2.COLOR_RGB2BGR)
                    prev_raw = raw
                    prev_bgr = bgr

                if args.frame is not None:
                    if args.out:
                        cv2.imwrite(args.out, bgr)
                        print(f"[+] Wrote frame {i} to {args.out}")
                    else:
                        print("[*] Displaying single frame. Press any key to exit.")
                        cv2.imshow(f"V5P Frame {i}", bgr)
                        cv2.waitKey(0)
                        cv2.destroyAllWindows()
                    keep_playing = False
                    break

                if args.play:
                    fps_win_frames += 1
                    now_check = time.perf_counter()
                    if now_check - fps_win_t0 >= 0.5:
                        live_fps = fps_win_frames / (now_check - fps_win_t0)
                        fps_win_t0 = now_check
                        fps_win_frames = 0

                    render_display(bgr, i)
                    while True:
                        # Pump GUI events with 1ms wait (avoids Qt/Wayland VSync + QTimer double-sleep)
                        key = cv2.waitKey(25 if paused else 1) & 0xFF

                        if key == ord("q") or key == 27:
                            keep_playing = False
                            break
                        elif key == ord(" "):
                            paused = not paused
                            render_display(bgr, i)
                            if not paused:
                                play_epoch = time.perf_counter() - (i - start_idx + 1) * frame_duration
                                target_time = play_epoch + (i - start_idx + 1) * frame_duration
                                fps_win_t0 = time.perf_counter()
                                fps_win_frames = 0
                        elif key == ord("h"):
                            show_hud = not show_hud
                            render_display(bgr, i)
                        elif key == ord("r"):
                            print("[*] Rewinding to beginning...")
                            rewind = True
                            break

                        if not paused:
                            rem = target_time - time.perf_counter()
                            if rem > 0.0005:
                                time.sleep(rem)
                            break

                    if not keep_playing or rewind:
                        break

                if writer is not None:
                    writer.write(bgr)

                total_decoded += 1

            if not args.play or not keep_playing:
                break
            if not args.loop and not rewind:
                break

        if writer is not None:
            writer.release()
            print(f"[+] Wrote {total_decoded} frames to {args.out}")
        if args.play:
            cv2.destroyAllWindows()
            print(f"[+] Finished playing {total_decoded} frames")


if __name__ == "__main__":
    main()
