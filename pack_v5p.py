#!/usr/bin/env python3
"""
pack_v5p.py - High-performance V1 & V2 video encoder for VEX V5 (.v5p / .v5y).

Supports:
  - V2 ("V5P2", default): Multi-threaded encoder with 0-byte REPEAT frames,
    vertical scanline spatial prediction (INTRA_UP), closed-loop temporal P-frames
    (DELTA_RAW / DELTA_UP), uncompressed fallback, and planar YUV420p / RGB565 / RGB24.
  - V1 ("V5YZ" / "V5YU" / "V5RZ" / "V5RU", via --codec-version 1): Full legacy
    intra-only format support.
"""

import argparse
import collections
import concurrent.futures
import os
import struct
import subprocess
import sys
import tempfile
import time

try:
    import numpy as np
except ImportError:
    np = None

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
            "Please run: pip install lz4  (or install liblz4-dev)"
        )

    _liblz4.LZ4_compressBound.argtypes = [ctypes.c_int]
    _liblz4.LZ4_compressBound.restype = ctypes.c_int
    _liblz4.LZ4_compress_default.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
    _liblz4.LZ4_compress_default.restype = ctypes.c_int
    _liblz4.LZ4_compress_HC.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int, ctypes.c_int]
    _liblz4.LZ4_compress_HC.restype = ctypes.c_int

    class _LZ4Block:
        @staticmethod
        def compress(data, mode="default", compression=0, store_size=False):
            src_len = len(data)
            bound = _liblz4.LZ4_compressBound(src_len)
            buf = ctypes.create_string_buffer(bound)
            if mode == "high_compression":
                comp_len = _liblz4.LZ4_compress_HC(data, buf, src_len, bound, compression if compression > 0 else 9)
            else:
                comp_len = _liblz4.LZ4_compress_default(data, buf, src_len, bound)
            if comp_len <= 0:
                raise RuntimeError("LZ4 compression failed")
            return buf.raw[:comp_len]

    class _LZ4Module:
        block = _LZ4Block()

    lz4 = _LZ4Module()


# V2 frame chunk types (stored in top 3 bits of 32-bit chunk tag)
V5P2_REPEAT     = 0
V5P2_INTRA_RAW  = 1
V5P2_INTRA_UP   = 2
V5P2_DELTA_RAW  = 3
V5P2_DELTA_UP   = 4
V5P2_RAW_UNCOMP = 5

V5P2_FMT_IDS = {
    "yuv": 0,
    "rgb565": 1,
    "rgb": 2,
}


def fsize(fmt, w, h):
    if fmt == "rgb":
        return w * h * 3
    if fmt == "rgb565":
        return w * h * 2
    return w * h + 2 * ((w // 2) * (h // 2))


def v1_magic(fmt, z):
    return (b"V5RZ" if z else b"V5RU") if fmt == "rgb" else (b"V5YZ" if z else b"V5YU")


def pack_v2_tag(ftype, payload_len):
    if payload_len >= (1 << 29):
        raise ValueError(f"Payload too large for V5P2 tag: {payload_len}")
    return struct.pack("<I", ((ftype & 0x7) << 29) | payload_len)


def is_remote(inp):
    if os.path.exists(inp):
        return False
    return inp.startswith(("http://", "https://", "rtmp://", "rtsp://", "www.", "ytdl:", "ytsearch:"))


def plane_shapes(fmt, w, h):
    if fmt == "yuv":
        return [(h, w), (h // 2, w // 2), (h // 2, w // 2)]
    if fmt == "rgb565":
        return [(h, w), (h, w)]
    return [(h, w), (h, w), (h, w)]


def raw_to_v2_planar(raw_bytes, fmt, w, h):
    """Convert ffmpeg raw frame into V2's planar byte layout."""
    if fmt == "yuv":
        return np.frombuffer(raw_bytes, dtype=np.uint8).copy()
    if fmt == "rgb565":
        # ffmpeg rgb565le emits [LO, HI, LO, HI, ...]; split into [LO plane, HI plane]
        arr = np.frombuffer(raw_bytes, dtype=np.uint8).reshape(-1, 2)
        return np.concatenate((arr[:, 0], arr[:, 1]))
    # fmt == "rgb": ffmpeg rgb24 emits [R, G, B, ...]; split into [R plane, G plane, B plane]
    arr = np.frombuffer(raw_bytes, dtype=np.uint8).reshape(-1, 3)
    return np.concatenate((arr[:, 0], arr[:, 1], arr[:, 2]))


def apply_up_filter(arr_1d, shapes):
    """Apply per-plane vertical row delta prediction (row[r] - row[r-1] mod 256)."""
    out = np.empty_like(arr_1d)
    off = 0
    for rows, cols in shapes:
        n = rows * cols
        pl = arr_1d[off : off + n].reshape(rows, cols)
        dst = out[off : off + n].reshape(rows, cols)
        dst[0] = pl[0]
        if rows > 1:
            np.subtract(pl[1:], pl[:-1], out=dst[1:], casting="unsafe")
        off += n
    return out


def _lz4_compress(data_bytes, comp_mode, comp_lvl):
    return lz4.block.compress(data_bytes, mode=comp_mode, compression=comp_lvl, store_size=False)


def _v1_compress_worker(raw_bytes, comp_mode, comp_lvl):
    return _lz4_compress(raw_bytes, comp_mode, comp_lvl)


def _v2_compress_worker(task):
    """
    Worker executed in ThreadPoolExecutor.
    task = (kind, target_bytes, shapes, delta_bytes_or_None, z, comp_mode, comp_lvl)
    Returns (ftype, payload_bytes).
    """
    kind, target_bytes, shapes, delta_bytes, z, comp_mode, comp_lvl = task
    if kind == "repeat":
        return V5P2_REPEAT, b""
    if not z:
        return V5P2_RAW_UNCOMP, target_bytes

    fs = len(target_bytes)
    target_arr = np.frombuffer(target_bytes, dtype=np.uint8)
    up_bytes = apply_up_filter(target_arr, shapes).tobytes()

    best_type = V5P2_RAW_UNCOMP
    best_payload = target_bytes

    c_intra_up = _lz4_compress(up_bytes, comp_mode, comp_lvl)
    if len(c_intra_up) < len(best_payload):
        best_type = V5P2_INTRA_UP
        best_payload = c_intra_up

    c_intra_raw = _lz4_compress(target_bytes, comp_mode, comp_lvl)
    if len(c_intra_raw) < len(best_payload):
        best_type = V5P2_INTRA_RAW
        best_payload = c_intra_raw

    if delta_bytes is not None:
        c_delta_raw = _lz4_compress(delta_bytes, comp_mode, comp_lvl)
        if len(c_delta_raw) < len(best_payload):
            best_type = V5P2_DELTA_RAW
            best_payload = c_delta_raw

        delta_arr = np.frombuffer(delta_bytes, dtype=np.uint8)
        delta_up_bytes = apply_up_filter(delta_arr, shapes).tobytes()
        c_delta_up = _lz4_compress(delta_up_bytes, comp_mode, comp_lvl)
        if len(c_delta_up) < len(best_payload):
            best_type = V5P2_DELTA_UP
            best_payload = c_delta_up

    if len(best_payload) >= fs:
        return V5P2_RAW_UNCOMP, target_bytes
    return best_type, best_payload


def pack(
    inp,
    out,
    fmt="yuv",
    w=480,
    h=240,
    fps=60,
    z=True,
    lossy=False,
    lossy_mask=248,
    lz4_level=12,
    ytdl_format="bestvideo/best",
    codec_version=2,
    keyint=120,
    temporal_deadzone=None,
    fit="letterbox",
    ss=None,
    to=None,
    duration=None,
    threads=None,
):
    if codec_version == 1 and fmt == "rgb565":
        sys.exit("[!] Error: --format rgb565 requires --codec-version 2 (V5P2).")
    if fmt == "yuv" and (w % 2 or h % 2):
        sys.exit(f"[!] Error: YUV420 requires even dimensions, got {w}x{h}")
    if codec_version == 2 and np is None:
        sys.exit("[!] Error: numpy is required for V2 encoding (pip install numpy), or pass --codec-version 1.")
    if not is_remote(inp) and not os.path.exists(inp):
        sys.exit(f"[!] Error: Input file '{inp}' does not exist.")

    if threads is None or threads <= 0:
        threads = min(32, os.cpu_count() or 4)

    if temporal_deadzone is None:
        temporal_deadzone = max(0, 256 - lossy_mask) if (codec_version == 2 and lossy) else 0

    hdr_magic = b"V5P2" if codec_version == 2 else v1_magic(fmt, z)
    hdr_flags = V5P2_FMT_IDS[fmt] if codec_version == 2 else 0

    mode_desc = f"V{codec_version} ({hdr_magic.decode()}) {fmt.upper()}, {'LZ4-HC(' + str(lz4_level) + ')' if (z and lz4_level > 0) else ('LZ4' if z else 'raw')}"
    if codec_version == 2 and z:
        mode_desc += f", keyint={keyint}, dz={temporal_deadzone}"
    print(f"[*] Encoding {inp} -> {out}")
    print(f"    Codec: {mode_desc} | {w}x{h} @ {fps}fps | Fit: {fit} | Threads: {threads}")

    yt_p = None
    yt_err_file = None
    if is_remote(inp):
        print(f"[*] Streaming remote input via yt-dlp ({ytdl_format})...")
        yt_err_file = tempfile.TemporaryFile()
        yt_cmd = ["yt-dlp", "-o", "-", "-f", ytdl_format, "--no-warnings", inp]
        yt_p = subprocess.Popen(yt_cmd, stdout=subprocess.PIPE, stderr=yt_err_file)
        ffmpeg_input = "pipe:0"
        ffmpeg_stdin = yt_p.stdout
    else:
        ffmpeg_input = inp
        ffmpeg_stdin = subprocess.DEVNULL

    # Build FFmpeg filter chain.
    # Place denoising/quantization BEFORE fps conversion so duplicated frames stay 100% identical!
    vf_parts = []
    if fit == "crop":
        vf_parts.append(f"scale={w}:{h}:force_original_aspect_ratio=increase,crop={w}:{h}")
    elif fit == "stretch":
        vf_parts.append(f"scale={w}:{h}")
    else:
        vf_parts.append(f"scale={w}:{h}:force_original_aspect_ratio=decrease,pad={w}:{h}:(ow-iw)/2:(oh-ih)/2:black")

    if lossy:
        if fmt == "rgb565":
            vf_parts.append("hqdn3d=4:3:6:4.5")
        else:
            vf_parts.append(
                f"hqdn3d=4:3:6:4.5,lut=c0='bitand(val,{lossy_mask})':c1='bitand(val,{lossy_mask})':c2='bitand(val,{lossy_mask})'"
            )

    vf_parts.append(f"fps={fps}")
    vf_str = ",".join(vf_parts)

    if fmt == "rgb":
        pix_fmt_str = "rgb24"
    elif fmt == "rgb565":
        pix_fmt_str = "rgb565le"
    else:
        pix_fmt_str = "yuv420p"

    cmd = ["ffmpeg", "-nostdin", "-y"]
    if ss and not is_remote(inp):
        cmd.extend(["-ss", str(ss)])
    cmd.extend(["-i", ffmpeg_input])
    if ss and is_remote(inp):
        cmd.extend(["-ss", str(ss)])
    if to:
        cmd.extend(["-to", str(to)])
    if duration:
        cmd.extend(["-t", str(duration)])
    cmd.extend(["-vf", vf_str, "-pix_fmt", pix_fmt_str, "-f", "rawvideo", "pipe:1"])

    fs = fsize(fmt, w, h)
    shapes = plane_shapes(fmt, w, h)
    comp_mode = "high_compression" if lz4_level > 0 else "default"
    comp_lvl = lz4_level if lz4_level > 0 else 0

    t0 = time.time()
    n = 0
    rt = 0
    ct = 16
    stats = collections.Counter()

    ffmpeg_err_file = tempfile.TemporaryFile()
    p = subprocess.Popen(cmd, stdin=ffmpeg_stdin, stdout=subprocess.PIPE, stderr=ffmpeg_err_file)
    if yt_p and yt_p.stdout:
        yt_p.stdout.close()

    success = False
    try:
        with open(out, "wb") as f:
            f.write(hdr_magic)
            f.write(struct.pack("<HHHHI", w, h, fps, hdr_flags, 0))

            if codec_version == 1:
                max_in_flight = max(8, threads * 4)
                futures = collections.deque()

                def flush_v1(c_bytes):
                    nonlocal n, rt, ct
                    if z:
                        c_len = len(c_bytes)
                        f.write(struct.pack("<I", c_len))
                        f.write(c_bytes)
                        ct += 4 + c_len
                        c_info = f" | {c_len/1024:.1f}KB ({fs/max(1,c_len):.2f}x) | avg {(rt+fs)/ct:.2f}x"
                    else:
                        f.write(c_bytes)
                        ct += fs
                        c_info = ""
                    rt += fs
                    n += 1
                    el = time.time() - t0
                    sys.stdout.write(f"\r[*] Frame {n:5d} | {el:.1f}s | {n/max(1e-6,el):.1f} fps | {ct/1e6:.2f}MB{c_info}   ")
                    sys.stdout.flush()

                if z and threads > 1:
                    with concurrent.futures.ThreadPoolExecutor(max_workers=threads) as ex:
                        while True:
                            raw = p.stdout.read(fs)
                            if len(raw) < fs:
                                break
                            futures.append(ex.submit(_v1_compress_worker, raw, comp_mode, comp_lvl))
                            if len(futures) >= max_in_flight:
                                flush_v1(futures.popleft().result())
                        while futures:
                            flush_v1(futures.popleft().result())
                else:
                    while True:
                        raw = p.stdout.read(fs)
                        if len(raw) < fs:
                            break
                        flush_v1(_v1_compress_worker(raw, comp_mode, comp_lvl) if z else raw)
            else:
                # V2 ("V5P2") closed-loop encoder with parallel LZ4 worker pool
                prev = None
                frame_idx = 0
                max_in_flight = max(8, threads * 3)
                futures = collections.deque()

                def flush_v2(ftype, payload):
                    nonlocal n, rt, ct
                    f.write(pack_v2_tag(ftype, len(payload)))
                    if payload:
                        f.write(payload)
                    chunk_sz = 4 + len(payload)
                    ct += chunk_sz
                    rt += fs
                    n += 1
                    stats[ftype] += 1
                    el = time.time() - t0
                    c_info = f" | {len(payload)/1024:.1f}KB | avg {rt/ct:.2f}x"
                    sys.stdout.write(f"\r[*] Frame {n:5d} | {el:.1f}s | {n/max(1e-6,el):.1f} fps | {ct/1e6:.2f}MB{c_info}   ")
                    sys.stdout.flush()

                with concurrent.futures.ThreadPoolExecutor(max_workers=threads) as ex:
                    while True:
                        raw = p.stdout.read(fs)
                        if len(raw) < fs:
                            break

                        cur = raw_to_v2_planar(raw, fmt, w, h)

                        if not z:
                            task = ("intra", cur.tobytes(), shapes, None, False, comp_mode, comp_lvl)
                            prev = cur
                        elif prev is not None and np.array_equal(cur, prev):
                            task = ("repeat", b"", shapes, None, True, comp_mode, comp_lvl)
                        else:
                            is_kf = (prev is None) or (keyint > 0 and (frame_idx % keyint == 0))
                            if not is_kf:
                                diff = np.abs(cur.astype(np.int16) - prev.astype(np.int16))
                                changed_ratio = float(np.count_nonzero(diff > temporal_deadzone)) / float(diff.size)
                                if changed_ratio > 0.65:
                                    is_kf = True

                            if is_kf:
                                target = cur
                                task = ("intra", target.tobytes(), shapes, None, True, comp_mode, comp_lvl)
                                prev = target
                            else:
                                if temporal_deadzone > 0:
                                    target = np.where(diff <= temporal_deadzone, prev, cur).astype(np.uint8)
                                else:
                                    target = cur

                                if np.array_equal(target, prev):
                                    task = ("repeat", b"", shapes, None, True, comp_mode, comp_lvl)
                                else:
                                    delta = np.subtract(target, prev, dtype=np.uint8)
                                    task = ("delta", target.tobytes(), shapes, delta.tobytes(), True, comp_mode, comp_lvl)
                                    prev = target

                        frame_idx += 1
                        futures.append(ex.submit(_v2_compress_worker, task))
                        if len(futures) >= max_in_flight:
                            ft, pl = futures.popleft().result()
                            flush_v2(ft, pl)

                    while futures:
                        ft, pl = futures.popleft().result()
                        flush_v2(ft, pl)

            if n == 0:
                ffmpeg_err_file.seek(0)
                err_msg = ffmpeg_err_file.read().decode("utf-8", errors="replace").strip()
                if not err_msg and yt_err_file:
                    yt_err_file.seek(0)
                    err_msg = f"yt-dlp error: {yt_err_file.read().decode('utf-8', errors='replace').strip()}"
                raise RuntimeError(f"0 frames produced by encoder.\n{err_msg or 'No error output'}")

            # Write final frame count into header offset 12
            f.seek(12)
            f.write(struct.pack("<I", n))

            sys.stdout.write(f"\r[*] Rendered {n} frames in {time.time()-t0:.1f}s. Flushing & syncing {ct/1e6:.2f}MB to disk...   ")
            sys.stdout.flush()
            f.flush()
            os.fsync(f.fileno())
            success = True
    finally:
        if not success and os.path.exists(out):
            try:
                os.remove(out)
            except OSError:
                pass
        if p.stdout:
            p.stdout.close()
        try:
            p.wait(timeout=3)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
        if yt_p:
            try:
                yt_p.wait(timeout=2)
            except subprocess.TimeoutExpired:
                yt_p.kill()
                yt_p.wait()
        ffmpeg_err_file.close()
        if yt_err_file:
            yt_err_file.close()

    print()
    final_sz = os.path.getsize(out)
    ratio_str = f", {rt/final_sz:.2f}x ratio ({final_sz*(fps or 30)/max(1,n)/1e6:.2f} MB/s SD read)" if final_sz else ""
    print(f"[+] Packed {n} frames in {time.time()-t0:.1f}s -> {final_sz/1e6:.2f}MB{ratio_str}")
    if codec_version == 2 and stats:
        names = {
            V5P2_REPEAT: "repeat",
            V5P2_INTRA_RAW: "intra_raw",
            V5P2_INTRA_UP: "intra_up",
            V5P2_DELTA_RAW: "delta_raw",
            V5P2_DELTA_UP: "delta_up",
            V5P2_RAW_UNCOMP: "uncomp",
        }
        summary = ", ".join(f"{names[k]}={stats[k]}" for k in sorted(stats))
        print(f"    V2 frame breakdown: {summary}")


def main():
    a = argparse.ArgumentParser(
        description="Pack video file or online stream (via yt-dlp) into V5P (V1 or V2) format.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    a.add_argument("input", help="Input video file path or URL (e.g. YouTube, Twitch, etc.)")
    a.add_argument("output", help="Output .v5p file path")
    a.add_argument("--codec-version", type=int, choices=[1, 2], default=2, help="Codec version (2 = V5P2 inter+spatial codec, 1 = legacy V1 intra codec)")
    a.add_argument("--format", choices=["yuv", "rgb565", "rgb"], default="yuv", help="Pixel format (rgb565 requires V2)")
    a.add_argument("--no-compress", action="store_true", help="Disable LZ4 compression")
    a.add_argument("--lossy", action="store_true", help="Enable denoising + quantization + temporal deadzone for ultra-small files")
    a.add_argument("--lossy-mask", type=int, default=248, help="Bitmask for lossy quantization (240=4 bits dropped, 248=3 bits dropped, 252=2 bits dropped)")
    a.add_argument("--lz4-level", type=int, default=12, help="LZ4 compression level (0 for fast default, 1-12 for HC mode)")
    a.add_argument("--keyint", type=int, default=120, help="V2 keyframe interval in frames (0 = scene-cut only)")
    a.add_argument("--temporal-deadzone", type=int, default=None, help="V2 per-channel temporal deadzone threshold (default: 0 lossless, auto when --lossy)")
    a.add_argument("--width", type=int, default=480, help="Output width")
    a.add_argument("--height", type=int, default=240, help="Output height")
    a.add_argument("--fps", type=int, default=60, help="Output framerate")
    a.add_argument("--fit", choices=["letterbox", "crop", "stretch"], default="letterbox", help="Aspect ratio handling")
    a.add_argument("--ss", help="Start time trim offset (e.g. 00:01:30 or 90)")
    a.add_argument("--to", help="End time trim offset (e.g. 00:02:00 or 120)")
    a.add_argument("-t", "--duration", help="Duration limit (e.g. 10 or 00:00:10)")
    a.add_argument("--threads", type=int, default=os.cpu_count(), help="Compression worker threads")
    a.add_argument("--ytdl-format", default="bestvideo/best", help="yt-dlp format selector")

    r = a.parse_args()
    pack(
        inp=r.input,
        out=r.output,
        fmt=r.format,
        w=r.width,
        h=r.height,
        fps=r.fps,
        z=not r.no_compress,
        lossy=r.lossy,
        lossy_mask=r.lossy_mask,
        lz4_level=r.lz4_level,
        ytdl_format=r.ytdl_format,
        codec_version=r.codec_version,
        keyint=r.keyint,
        temporal_deadzone=r.temporal_deadzone,
        fit=r.fit,
        ss=r.ss,
        to=r.to,
        duration=r.duration,
        threads=r.threads,
    )


if __name__ == "__main__":
    main()
