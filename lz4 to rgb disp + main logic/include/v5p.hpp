#pragma once
#include "pros/screen.hpp"
#include "pros/rtos.hpp"

#if __has_include("lz4.h")
#include "lz4.h"
#elif __has_include("liblvgl/libs/lz4/lz4.h")
#include "liblvgl/libs/lz4/lz4.h"
#else
extern "C" {
    int LZ4_compressBound(int isize);
    int LZ4_decompress_safe(const char* src, char* dst, int compressedSize, int dstCapacity);
}
#endif

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstddef>
#include <vector>
#include <algorithm>
#include <atomic>

extern "C" {
    void vexDisplayCopyRect(int32_t x1, int32_t y1, int32_t x2, int32_t y2, uint32_t *pSrc, int32_t srcStride);
    void vexDisplayRender(bool bVsyncWait, bool bRunScheduler);
}

/**
 * @brief High-performance streaming video player for VEX V5 (supports V1 & V2 codecs).
 *
 * V1 formats (fully supported):
 *   - "V5RU": Interleaved RGB24 raw
 *   - "V5RZ": Interleaved RGB24 + LZ4 intra
 *   - "V5YU": Planar YUV420p raw
 *   - "V5YZ": Planar YUV420p + LZ4 intra
 *
 * V2 format ("V5P2"):
 *   - Pixel formats (flags & 0x07):
 *       0 = YUV420p (BT.709 limited range)
 *       1 = RGB565 byte-planed ([LO plane, HI plane])
 *       2 = RGB24 byte-planed ([R plane, G plane, B plane])
 *   - Frame types (top 3 bits of 32-bit chunk header; bottom 29 bits = payload byte size):
 *       0 = REPEAT      (0-byte zero-copy repeat of previous frame)
 *       1 = INTRA_RAW   (LZ4 keyframe)
 *       2 = INTRA_UP    (LZ4 keyframe with vertical scanline delta prediction)
 *       3 = DELTA_RAW   (LZ4 temporal P-frame with dirty-strip skipping)
 *       4 = DELTA_UP    (LZ4 spatial+temporal P-frame with dirty-strip skipping)
 *       5 = RAW_UNCOMP  (Uncompressed keyframe)
 */
class V5P {
public:
    V5P() : st_(false), playing_(false) {}
    ~V5P() { stop(); }

    void stop() {
        st_.store(true, std::memory_order_relaxed);
    }

    bool is_playing() const {
        return playing_.load(std::memory_order_relaxed);
    }

    bool video(const char* fp, bool loop = true) {
        if (!fp || fp[0] == '\0') {
            std::printf("V5P: Invalid file path\n");
            return false;
        }

        bool expected = false;
        if (!playing_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            std::printf("V5P: Already playing, ignoring duplicate request for '%s'\n", fp);
            return false;
        }

        struct PlayGuard {
            std::atomic<bool>& flag;
            ~PlayGuard() { flag.store(false, std::memory_order_release); }
        } guard{playing_};

        st_.store(false, std::memory_order_relaxed);

        // 1. Wait for SD card if playing from /usd/
        if (std::strncmp(fp, "/usd/", 5) == 0 || std::strncmp(fp, "usd/", 4) == 0) {
            uint32_t wait_start = pros::millis();
            while (!pros::usd::is_installed()) {
                if (st_.load(std::memory_order_relaxed)) return false;
                pros::screen::set_pen(pros::Color::yellow);
                pros::screen::print(pros::E_TEXT_MEDIUM, 1, "V5P: Waiting for SD card...");
                pros::delay(100);
                if (pros::millis() - wait_start > 10000) {
                    pros::screen::set_pen(pros::Color::red);
                    pros::screen::print(pros::E_TEXT_MEDIUM, 1, "V5P: SD card not detected!");
                    std::printf("V5P: SD card not detected after timeout\n");
                    return false;
                }
            }
        }

        // 2. Open file with retries
        FILE* f = nullptr;
        for (int retries = 0; retries < 25; ++retries) {
            if (st_.load(std::memory_order_relaxed)) return false;
            f = std::fopen(fp, "rb");
            if (f) break;
            pros::delay(80);
        }
        if (!f) {
            pros::screen::set_pen(pros::Color::red);
            pros::screen::print(pros::E_TEXT_MEDIUM, 1, "V5P: Cannot open %s", fp);
            std::printf("V5P: Could not open '%s'\n", fp);
            return false;
        }

        // 3. Configure 32KB I/O buffer (matches FAT32 cluster size without VEXos IPC stalls)
        std::vector<char> io_buffer(32 * 1024);
        std::setvbuf(f, io_buffer.data(), _IOFBF, io_buffer.size());

        // 4. Read 16-byte header
        uint8_t H[16];
        if (std::fread(H, 1, 16, f) != 16) {
            pros::screen::set_pen(pros::Color::red);
            pros::screen::print(pros::E_TEXT_MEDIUM, 1, "V5P: '%s' too short", fp);
            std::printf("V5P: '%s' header read failed\n", fp);
            std::fclose(f);
            return false;
        }

        bool is_v2 = false;
        bool v1_compressed = false;
        // Internal pixel format enum:
        //   0 = YUV420p, 1 = RGB565 planar (V2), 2 = RGB24 planar (V2), 3 = RGB24 interleaved (V1)
        int pix_fmt = 0;

        uint16_t w_raw = 0, h_raw = 0, fps_raw = 0, flags_raw = 0;
        uint32_t total_frames = 0;
        std::memcpy(&w_raw, H + 4, 2);
        std::memcpy(&h_raw, H + 6, 2);
        std::memcpy(&fps_raw, H + 8, 2);
        std::memcpy(&flags_raw, H + 10, 2);
        std::memcpy(&total_frames, H + 12, 4);

        if (!std::memcmp(H, "V5P2", 4)) {
            is_v2 = true;
            const int v2_fmt = (int)(flags_raw & 0x07u);
            if (v2_fmt > 2) {
                pros::screen::set_pen(pros::Color::red);
                pros::screen::print(pros::E_TEXT_MEDIUM, 1, "V5P2: Unsupported fmt %d", v2_fmt);
                std::printf("V5P2: Unsupported pixel format %d in '%s'\n", v2_fmt, fp);
                std::fclose(f);
                return false;
            }
            pix_fmt = v2_fmt;
        } else if (!std::memcmp(H, "V5RU", 4)) {
            v1_compressed = false; pix_fmt = 3;
        } else if (!std::memcmp(H, "V5RZ", 4)) {
            v1_compressed = true;  pix_fmt = 3;
        } else if (!std::memcmp(H, "V5YU", 4)) {
            v1_compressed = false; pix_fmt = 0;
        } else if (!std::memcmp(H, "V5YZ", 4)) {
            v1_compressed = true;  pix_fmt = 0;
        } else {
            pros::screen::set_pen(pros::Color::red);
            pros::screen::print(pros::E_TEXT_MEDIUM, 1, "V5P: Bad magic in '%s'", fp);
            std::printf("V5P: Bad magic in '%s'\n", fp);
            std::fclose(f);
            return false;
        }

        const int w = w_raw;
        const int h = h_raw;
        const uint32_t fr = fps_raw ? fps_raw : 30u;

        if (w <= 0 || h <= 0 || w > 1024 || h > 1024) {
            pros::screen::set_pen(pros::Color::red);
            pros::screen::print(pros::E_TEXT_MEDIUM, 1, "V5P: Bad size %dx%d", w, h);
            std::printf("V5P: Invalid resolution %dx%d\n", w, h);
            std::fclose(f);
            return false;
        }

        if (pix_fmt == 0 && ((w & 1) || (h & 1))) {
            pros::screen::set_pen(pros::Color::red);
            pros::screen::print(pros::E_TEXT_MEDIUM, 1, "V5P: YUV420 needs even dims");
            std::printf("V5P: YUV420 requires even dimensions, got %dx%d\n", w, h);
            std::fclose(f);
            return false;
        }

        const std::size_t pc = (std::size_t)w * h;
        const std::size_t cw = (std::size_t)w / 2;
        const std::size_t ch = (std::size_t)h / 2;
        std::size_t fs = 0;
        if (pix_fmt == 0)      fs = pc + cw * ch * 2;
        else if (pix_fmt == 1) fs = pc * 2;
        else                   fs = pc * 3;

        const std::size_t mc = (std::size_t)LZ4_compressBound((int)fs);

        std::vector<uint8_t> buf(fs, 0);
        std::vector<uint8_t> cz;
        std::vector<uint8_t> delta;
        std::vector<uint8_t> dirty_mask;
        std::vector<uint32_t> px(pc, 0);

        if (is_v2 || v1_compressed) {
            cz.resize(mc);
        }
        if (is_v2) {
            delta.resize(fs);
            dirty_mask.resize(pix_fmt == 0 ? ch : (std::size_t)h, 1);
        }

        constexpr int SW = 480, SH = 240;
        const int dw = std::min(w, SW);
        const int dh = std::min(h, SH);
        const int dx = (SW - dw) / 2;
        const int dy = (SH - dh) / 2;
        const int sx = (w - dw) / 2;
        const int sy = (h - dh) / 2;

        if (dw < SW || dh < SH) {
            pros::screen::erase();
        }

        uint32_t nf = pros::millis();
        uint32_t pa = 0;
        uint32_t frames_decoded = 0;
        bool ok = true;
        bool stopped = false;

        while (true) {
            if (st_.load(std::memory_order_relaxed)) {
                stopped = true;
                break;
            }

            // Optional frame_count bound for V2 so trailing metadata/indexes never trip EOF logic
            if (is_v2 && total_frames > 0 && frames_decoded >= total_frames) {
                if (loop && frames_decoded > 0) {
                    std::clearerr(f);
                    if (std::fseek(f, 16, SEEK_SET) == 0) {
                        frames_decoded = 0;
                        continue;
                    }
                }
                break;
            }

            int dirty_y0 = 0;
            int dirty_y1 = h;
            const uint8_t* active_dirty_mask = nullptr;

            if (is_v2) {
                uint32_t tag = 0;
                if (std::fread(&tag, 4, 1, f) != 1) {
                    if (loop && frames_decoded > 0 && !std::ferror(f)) {
                        std::clearerr(f);
                        if (std::fseek(f, 16, SEEK_SET) == 0) {
                            frames_decoded = 0;
                            if (std::fread(&tag, 4, 1, f) == 1) {
                                goto process_v2_chunk;
                            }
                        }
                    }
                    break;
                }

            process_v2_chunk:
                const uint8_t ftype = (uint8_t)(tag >> 29);
                const uint32_t ps = tag & 0x1FFFFFFFu;

                if (ftype == V5P2_REPEAT) {
                    if (ps != 0) {
                        std::printf("V5P2: Non-zero payload on REPEAT frame (%lu)\n", (unsigned long)ps);
                        ok = false;
                        break;
                    }
                    dirty_y0 = h;
                    dirty_y1 = 0; // Nothing to convert or blit!
                } else if (ftype == V5P2_RAW_UNCOMP) {
                    if (ps != fs || std::fread(buf.data(), 1, fs, f) != fs) {
                        std::printf("V5P2: Bad uncompressed frame read\n");
                        ok = false;
                        break;
                    }
                } else if (ftype == V5P2_INTRA_RAW || ftype == V5P2_INTRA_UP) {
                    if (ps == 0 || ps > mc || std::fread(cz.data(), 1, ps, f) != ps) {
                        std::printf("V5P2: Bad intra chunk (%lu)\n", (unsigned long)ps);
                        ok = false;
                        break;
                    }
                    int dc = LZ4_decompress_safe((const char*)cz.data(), (char*)buf.data(), (int)ps, (int)fs);
                    if (dc < 0 || (std::size_t)dc != fs) {
                        std::printf("V5P2: Intra LZ4 failure (%d)\n", dc);
                        ok = false;
                        break;
                    }
                    if (ftype == V5P2_INTRA_UP) {
                        undo_up_planes(buf.data(), pix_fmt, w, h);
                    }
                } else if (ftype == V5P2_DELTA_RAW || ftype == V5P2_DELTA_UP) {
                    if (ps == 0 || ps > mc || std::fread(cz.data(), 1, ps, f) != ps) {
                        std::printf("V5P2: Bad delta chunk (%lu)\n", (unsigned long)ps);
                        ok = false;
                        break;
                    }
                    int dc = LZ4_decompress_safe((const char*)cz.data(), (char*)delta.data(), (int)ps, (int)fs);
                    if (dc < 0 || (std::size_t)dc != fs) {
                        std::printf("V5P2: Delta LZ4 failure (%d)\n", dc);
                        ok = false;
                        break;
                    }
                    if (ftype == V5P2_DELTA_UP) {
                        undo_up_planes(delta.data(), pix_fmt, w, h);
                    }
                    apply_delta_and_mark_dirty(buf.data(), delta.data(), pix_fmt, w, h,
                                               dirty_mask.data(), dirty_y0, dirty_y1);
                    active_dirty_mask = dirty_mask.data();
                } else {
                    std::printf("V5P2: Unknown frame type %u\n", (unsigned)ftype);
                    ok = false;
                    break;
                }
            } else if (v1_compressed) {
                uint32_t ps = 0;
                if (std::fread(&ps, 4, 1, f) != 1) {
                    if (loop && frames_decoded > 0 && !std::ferror(f)) {
                        std::clearerr(f);
                        if (std::fseek(f, 16, SEEK_SET) == 0) {
                            if (std::fread(&ps, 4, 1, f) == 1) {
                                goto process_v1_compressed;
                            }
                        }
                    }
                    break;
                }

            process_v1_compressed:
                if (ps == 0 || ps > mc) {
                    std::printf("V5P: Bad compressed size %lu\n", (unsigned long)ps);
                    ok = false;
                    break;
                }
                if (std::fread(cz.data(), 1, ps, f) != ps) {
                    std::printf("V5P: Unexpected EOF reading compressed chunk\n");
                    ok = false;
                    break;
                }
                int dc = LZ4_decompress_safe((const char*)cz.data(), (char*)buf.data(), (int)ps, (int)fs);
                if (dc < 0 || (std::size_t)dc != fs) {
                    std::printf("V5P: LZ4 decompression failure (%d)\n", dc);
                    ok = false;
                    break;
                }
            } else {
                if (std::fread(buf.data(), 1, fs, f) != fs) {
                    if (loop && frames_decoded > 0 && !std::ferror(f)) {
                        std::clearerr(f);
                        if (std::fseek(f, 16, SEEK_SET) == 0) {
                            if (std::fread(buf.data(), 1, fs, f) == fs) {
                                goto process_v1_raw;
                            }
                        }
                    }
                    break;
                }
            process_v1_raw:;
            }

            // Convert & blit only when at least one row changed
            if (dirty_y0 < dirty_y1) {
                if (pix_fmt == 0) {
                    const uint8_t* yp = buf.data();
                    const uint8_t* up = yp + pc;
                    const uint8_t* vp = up + cw * ch;
                    convert_yuv420_to_screen(yp, up, vp, w, h, px.data(),
                                             dirty_y0, dirty_y1, active_dirty_mask);
                } else if (pix_fmt == 1) {
                    convert_rgb565_planar_to_screen(buf.data(), buf.data() + pc, w,
                                                    px.data(), dirty_y0, dirty_y1, active_dirty_mask);
                } else if (pix_fmt == 2) {
                    convert_rgb24_planar_to_screen(buf.data(), buf.data() + pc, buf.data() + pc * 2, w,
                                                   px.data(), dirty_y0, dirty_y1, active_dirty_mask);
                } else {
                    convert_rgb24_to_screen(buf.data(), pc, px.data());
                }

                const int vis_y0 = std::max(dirty_y0, sy);
                const int vis_y1 = std::min(dirty_y1, sy + dh);
                if (vis_y0 < vis_y1) {
                    const int band_h = vis_y1 - vis_y0;
                    const int screen_y0 = dy + (vis_y0 - sy);
                    uint32_t* const band_src = px.data() + (std::size_t)vis_y0 * w + sx;
                    vexDisplayCopyRect(dx, screen_y0, dx + dw - 1, screen_y0 + band_h - 1, band_src, w);
                    vexDisplayRender(false, false);
                }
            }

            ++frames_decoded;

            // Framerate pacing with sub-millisecond accumulator
            pa += 1000;
            const uint32_t pd = pa / fr;
            pa %= fr;
            nf += pd;

            const int32_t now = (int32_t)pros::millis();
            int32_t wt = (int32_t)(nf - now);
            if (wt > 0) {
                while (wt > 0 && !st_.load(std::memory_order_relaxed)) {
                    const uint32_t step = (wt > 10) ? 10u : (uint32_t)wt;
                    pros::delay(step);
                    wt -= (int32_t)step;
                }
            } else {
                if (wt < -(int32_t)(pd * 2)) {
                    nf = pros::millis();
                }
                pros::delay(1);
            }
        }

        std::fclose(f);
        if (stopped) {
            pros::screen::erase();
        }
        return ok;
    }

private:
    static constexpr uint8_t V5P2_REPEAT     = 0;
    static constexpr uint8_t V5P2_INTRA_RAW  = 1;
    static constexpr uint8_t V5P2_INTRA_UP   = 2;
    static constexpr uint8_t V5P2_DELTA_RAW  = 3;
    static constexpr uint8_t V5P2_DELTA_UP   = 4;
    static constexpr uint8_t V5P2_RAW_UNCOMP = 5;

    std::atomic<bool> st_{false};
    std::atomic<bool> playing_{false};

    static inline uint8_t clamp_u8(int v) {
        return (uint8_t)std::clamp(v, 0, 255);
    }

    /**
     * @brief Reconstruct vertical scanline delta prediction in-place for a single 2D plane.
     */
    static void undo_up_plane(uint8_t* p, int rows, int cols) {
        for (int r = 1; r < rows; ++r) {
            uint8_t* cur = p + (std::size_t)r * cols;
            const uint8_t* prev = cur - cols;
            int c = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            for (; c + 16 <= cols; c += 16) {
                uint8x16_t vc = vld1q_u8(cur + c);
                uint8x16_t vp = vld1q_u8(prev + c);
                vst1q_u8(cur + c, vaddq_u8(vc, vp));
            }
#endif
            for (; c < cols; ++c) {
                cur[c] = (uint8_t)(cur[c] + prev[c]);
            }
        }
    }

    static void undo_up_planes(uint8_t* buf, int pix_fmt, int w, int h) {
        const std::size_t pc = (std::size_t)w * h;
        if (pix_fmt == 0) {
            const int cw = w / 2;
            const int ch = h / 2;
            const std::size_t csz = (std::size_t)cw * ch;
            undo_up_plane(buf, h, w);
            undo_up_plane(buf + pc, ch, cw);
            undo_up_plane(buf + pc + csz, ch, cw);
        } else if (pix_fmt == 1) {
            undo_up_plane(buf, h, w);
            undo_up_plane(buf + pc, h, w);
        } else if (pix_fmt == 2) {
            undo_up_plane(buf, h, w);
            undo_up_plane(buf + pc, h, w);
            undo_up_plane(buf + pc * 2, h, w);
        }
    }

    /**
     * @brief Fused dst[i] += delta[i] (mod 256) and non-zero detection in a single cache pass.
     */
    static inline bool add_span_detect_dirty(uint8_t* dst, const uint8_t* d, std::size_t len) {
        std::size_t i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        uint8x16_t acc = vdupq_n_u8(0);
        for (; i + 16 <= len; i += 16) {
            uint8x16_t vd = vld1q_u8(d + i);
            uint8x16_t vb = vld1q_u8(dst + i);
            acc = vorrq_u8(acc, vd);
            vst1q_u8(dst + i, vaddq_u8(vb, vd));
        }
        uint8x8_t fold = vorr_u8(vget_low_u8(acc), vget_high_u8(acc));
        uint64_t nz = vget_lane_u64(vreinterpret_u64_u8(fold), 0);
        uint8_t tail_or = 0;
        for (; i < len; ++i) {
            uint8_t dv = d[i];
            tail_or |= dv;
            dst[i] = (uint8_t)(dst[i] + dv);
        }
        return (nz | tail_or) != 0;
#else
        uint8_t any = 0;
        for (; i < len; ++i) {
            uint8_t dv = d[i];
            any |= dv;
            dst[i] = (uint8_t)(dst[i] + dv);
        }
        return any != 0;
#endif
    }

    /**
     * @brief Apply temporal delta to frame planes and compute dirty strips + [dirty_y0, dirty_y1) bounds.
     */
    static void apply_delta_and_mark_dirty(uint8_t* buf, const uint8_t* delta, int pix_fmt,
                                           int w, int h, uint8_t* dirty_mask,
                                           int& dirty_y0, int& dirty_y1) {
        const std::size_t pc = (std::size_t)w * h;
        dirty_y0 = h;
        dirty_y1 = 0;

        if (pix_fmt == 0) {
            const int cw = w / 2;
            const int ch = h / 2;
            const std::size_t csz = (std::size_t)cw * ch;
            uint8_t* y_dst = buf;
            uint8_t* u_dst = buf + pc;
            uint8_t* v_dst = u_dst + csz;
            const uint8_t* y_d = delta;
            const uint8_t* u_d = delta + pc;
            const uint8_t* v_d = u_d + csz;
            const std::size_t y_strip_len = (std::size_t)w * 2;

            for (int cy = 0; cy < ch; ++cy) {
                bool dy = add_span_detect_dirty(y_dst + (std::size_t)cy * y_strip_len,
                                                y_d + (std::size_t)cy * y_strip_len, y_strip_len);
                bool du = add_span_detect_dirty(u_dst + (std::size_t)cy * cw,
                                                u_d + (std::size_t)cy * cw, (std::size_t)cw);
                bool dv = add_span_detect_dirty(v_dst + (std::size_t)cy * cw,
                                                v_d + (std::size_t)cy * cw, (std::size_t)cw);
                const bool changed = dy || du || dv;
                dirty_mask[cy] = changed ? 1 : 0;
                if (changed) {
                    const int r0 = cy * 2;
                    if (r0 < dirty_y0) dirty_y0 = r0;
                    dirty_y1 = r0 + 2;
                }
            }
        } else if (pix_fmt == 1) {
            uint8_t* lo_dst = buf;
            uint8_t* hi_dst = buf + pc;
            const uint8_t* lo_d = delta;
            const uint8_t* hi_d = delta + pc;
            for (int r = 0; r < h; ++r) {
                const std::size_t off = (std::size_t)r * w;
                bool d0 = add_span_detect_dirty(lo_dst + off, lo_d + off, (std::size_t)w);
                bool d1 = add_span_detect_dirty(hi_dst + off, hi_d + off, (std::size_t)w);
                const bool changed = d0 || d1;
                dirty_mask[r] = changed ? 1 : 0;
                if (changed) {
                    if (r < dirty_y0) dirty_y0 = r;
                    dirty_y1 = r + 1;
                }
            }
        } else {
            uint8_t* r_dst = buf;
            uint8_t* g_dst = buf + pc;
            uint8_t* b_dst = buf + pc * 2;
            const uint8_t* r_d = delta;
            const uint8_t* g_d = delta + pc;
            const uint8_t* b_d = delta + pc * 2;
            for (int r = 0; r < h; ++r) {
                const std::size_t off = (std::size_t)r * w;
                bool dr = add_span_detect_dirty(r_dst + off, r_d + off, (std::size_t)w);
                bool dg = add_span_detect_dirty(g_dst + off, g_d + off, (std::size_t)w);
                bool db = add_span_detect_dirty(b_dst + off, b_d + off, (std::size_t)w);
                const bool changed = dr || dg || db;
                dirty_mask[r] = changed ? 1 : 0;
                if (changed) {
                    if (r < dirty_y0) dirty_y0 = r;
                    dirty_y1 = r + 1;
                }
            }
        }
    }

    /**
     * @brief V1 interleaved RGB24 (3 bytes/pixel) -> 0x00RRGGBB.
     */
    static void convert_rgb24_to_screen(const uint8_t* p, std::size_t n, uint32_t* o) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        std::size_t i = 0;
        const uint8x8_t zero = vdup_n_u8(0);
        for (; i + 8 <= n; i += 8) {
            uint8x8x3_t rgb = vld3_u8(p + i * 3);
            uint8x8x4_t bgra;
            bgra.val[0] = rgb.val[2];
            bgra.val[1] = rgb.val[1];
            bgra.val[2] = rgb.val[0];
            bgra.val[3] = zero;
            vst4_u8((uint8_t*)(o + i), bgra);
        }
        for (; i < n; ++i) {
            const uint8_t* src = p + i * 3;
            o[i] = ((uint32_t)src[0] << 16) | ((uint32_t)src[1] << 8) | src[2];
        }
#else
        for (std::size_t i = 0; i < n; ++i, p += 3) {
            o[i] = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
        }
#endif
    }

    /**
     * @brief V2 planar RGB24 ([R, G, B] planes) -> 0x00RRGGBB with dirty-row skipping.
     */
    static void convert_rgb24_planar_to_screen(const uint8_t* R, const uint8_t* G, const uint8_t* B,
                                               int w, uint32_t* o,
                                               int y0, int y1, const uint8_t* dirty_rows) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        const uint8x8_t zero = vdup_n_u8(0);
#endif
        for (int r = y0; r < y1; ++r) {
            if (dirty_rows && !dirty_rows[r]) continue;
            const std::size_t off = (std::size_t)r * w;
            const uint8_t* rp = R + off;
            const uint8_t* gp = G + off;
            const uint8_t* bp = B + off;
            uint32_t* op = o + off;
            int i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            for (; i + 8 <= w; i += 8) {
                uint8x8x4_t bgra;
                bgra.val[0] = vld1_u8(bp + i);
                bgra.val[1] = vld1_u8(gp + i);
                bgra.val[2] = vld1_u8(rp + i);
                bgra.val[3] = zero;
                vst4_u8((uint8_t*)(op + i), bgra);
            }
#endif
            for (; i < w; ++i) {
                op[i] = ((uint32_t)rp[i] << 16) | ((uint32_t)gp[i] << 8) | bp[i];
            }
        }
    }

    /**
     * @brief V2 planar RGB565 ([LO, HI] planes) -> 0x00RRGGBB with dirty-row skipping.
     */
    static void convert_rgb565_planar_to_screen(const uint8_t* LO, const uint8_t* HI,
                                                int w, uint32_t* o,
                                                int y0, int y1, const uint8_t* dirty_rows) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        const uint8x8_t zero = vdup_n_u8(0);
        const uint8x8_t cF8 = vdup_n_u8(0xF8);
        const uint8x8_t c07 = vdup_n_u8(0x07);
        const uint8x8_t c1F = vdup_n_u8(0x1F);
#endif
        for (int r = y0; r < y1; ++r) {
            if (dirty_rows && !dirty_rows[r]) continue;
            const std::size_t off = (std::size_t)r * w;
            const uint8_t* lop = LO + off;
            const uint8_t* hip = HI + off;
            uint32_t* op = o + off;
            int i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            for (; i + 8 <= w; i += 8) {
                uint8x8_t lo = vld1_u8(lop + i);
                uint8x8_t hi = vld1_u8(hip + i);
                uint8x8_t r8 = vorr_u8(vand_u8(hi, cF8), vshr_n_u8(hi, 5));
                uint8x8_t g6 = vorr_u8(vshl_n_u8(vand_u8(hi, c07), 3), vshr_n_u8(lo, 5));
                uint8x8_t g8 = vorr_u8(vshl_n_u8(g6, 2), vshr_n_u8(g6, 4));
                uint8x8_t b5 = vand_u8(lo, c1F);
                uint8x8_t b8 = vorr_u8(vshl_n_u8(b5, 3), vshr_n_u8(b5, 2));

                uint8x8x4_t bgra;
                bgra.val[0] = b8;
                bgra.val[1] = g8;
                bgra.val[2] = r8;
                bgra.val[3] = zero;
                vst4_u8((uint8_t*)(op + i), bgra);
            }
#endif
            for (; i < w; ++i) {
                const uint32_t lo = lop[i];
                const uint32_t hi = hip[i];
                const uint32_t r8 = (hi & 0xF8u) | (hi >> 5);
                const uint32_t g6 = ((hi & 0x07u) << 3) | (lo >> 5);
                const uint32_t g8 = (g6 << 2) | (g6 >> 4);
                const uint32_t b5 = lo & 0x1Fu;
                const uint32_t b8 = (b5 << 3) | (b5 >> 2);
                op[i] = (r8 << 16) | (g8 << 8) | b8;
            }
        }
    }

    /**
     * @brief Dual-row 2x8 NEON & 2x2 scalar BT.709 YUV420p -> 0x00RRGGBB converter.
     *
     * Shares chroma loads and chroma matrix math across vertical row pairs (2*cy, 2*cy+1),
     * cutting chroma instructions in half while remaining 100% bit-exact to V1 BT.709 math.
     */
    static void convert_yuv420_to_screen(const uint8_t* Y, const uint8_t* U, const uint8_t* V,
                                         int w, int h, uint32_t* o,
                                         int y0 = 0, int y1 = -1,
                                         const uint8_t* dirty_strips = nullptr) {
        if (y1 < 0) y1 = h;
        const int cw = w / 2;
        const int cy_start = y0 / 2;
        const int cy_end = (y1 + 1) / 2;

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        const int16x4_t c298 = vdup_n_s16(298);
        const int16x4_t c459 = vdup_n_s16(459);
        const int16x4_t c55  = vdup_n_s16(55);
        const int16x4_t c136 = vdup_n_s16(136);
        const int16x4_t c541 = vdup_n_s16(541);
        const int32x4_t c128 = vdupq_n_s32(128);
        const int16x8_t c16_s16  = vdupq_n_s16(16);
        const int16x8_t c128_s16 = vdupq_n_s16(128);
        const uint8x8_t zero_u8  = vdup_n_u8(0);

        for (int cy = cy_start; cy < cy_end; ++cy) {
            if (dirty_strips && !dirty_strips[cy]) continue;

            const int j0 = cy * 2;
            const uint8_t* yr0 = Y + (std::size_t)j0 * w;
            const uint8_t* yr1 = yr0 + w;
            const uint8_t* ur = U + (std::size_t)cy * cw;
            const uint8_t* vr = V + (std::size_t)cy * cw;
            uint32_t* or0 = o + (std::size_t)j0 * w;
            uint32_t* or1 = or0 + w;

            int i = 0;
            for (; i <= w - 8; i += 8) {
                uint32_t u_val, v_val;
                std::memcpy(&u_val, ur + (i / 2), 4);
                std::memcpy(&v_val, vr + (i / 2), 4);

                uint8x8_t u_half = vreinterpret_u8_u32(vset_lane_u32(u_val, vdup_n_u32(0), 0));
                uint8x8_t v_half = vreinterpret_u8_u32(vset_lane_u32(v_val, vdup_n_u32(0), 0));

                uint8x8_t u_u8 = vzip_u8(u_half, u_half).val[0];
                uint8x8_t v_u8 = vzip_u8(v_half, v_half).val[0];

                int16x8_t u_s16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u_u8)), c128_s16);
                int16x8_t v_s16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v_u8)), c128_s16);

                int16x4_t u_lo = vget_low_s16(u_s16);
                int16x4_t v_lo = vget_low_s16(v_s16);
                int16x4_t u_hi = vget_high_s16(u_s16);
                int16x4_t v_hi = vget_high_s16(v_s16);

                // Shared chroma offsets for both even & odd scanlines
                int32x4_t r_uv_lo = vmlal_s16(c128, v_lo, c459);
                int32x4_t g_uv_lo = vmlsl_s16(vmlsl_s16(c128, u_lo, c55), v_lo, c136);
                int32x4_t b_uv_lo = vmlal_s16(c128, u_lo, c541);

                int32x4_t r_uv_hi = vmlal_s16(c128, v_hi, c459);
                int32x4_t g_uv_hi = vmlsl_s16(vmlsl_s16(c128, u_hi, c55), v_hi, c136);
                int32x4_t b_uv_hi = vmlal_s16(c128, u_hi, c541);

                // Even row (j0)
                {
                    int16x8_t y0_s16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(yr0 + i))), c16_s16);
                    int32x4_t y0_lo = vmull_s16(vget_low_s16(y0_s16), c298);
                    int32x4_t y0_hi = vmull_s16(vget_high_s16(y0_s16), c298);

                    int32x4_t r_lo = vshrq_n_s32(vaddq_s32(y0_lo, r_uv_lo), 8);
                    int32x4_t g_lo = vshrq_n_s32(vaddq_s32(y0_lo, g_uv_lo), 8);
                    int32x4_t b_lo = vshrq_n_s32(vaddq_s32(y0_lo, b_uv_lo), 8);

                    int32x4_t r_hi = vshrq_n_s32(vaddq_s32(y0_hi, r_uv_hi), 8);
                    int32x4_t g_hi = vshrq_n_s32(vaddq_s32(y0_hi, g_uv_hi), 8);
                    int32x4_t b_hi = vshrq_n_s32(vaddq_s32(y0_hi, b_uv_hi), 8);

                    uint8x8x4_t bgra;
                    bgra.val[0] = vqmovun_s16(vcombine_s16(vqmovn_s32(b_lo), vqmovn_s32(b_hi)));
                    bgra.val[1] = vqmovun_s16(vcombine_s16(vqmovn_s32(g_lo), vqmovn_s32(g_hi)));
                    bgra.val[2] = vqmovun_s16(vcombine_s16(vqmovn_s32(r_lo), vqmovn_s32(r_hi)));
                    bgra.val[3] = zero_u8;
                    vst4_u8((uint8_t*)(or0 + i), bgra);
                }

                // Odd row (j0 + 1)
                {
                    int16x8_t y1_s16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(yr1 + i))), c16_s16);
                    int32x4_t y1_lo = vmull_s16(vget_low_s16(y1_s16), c298);
                    int32x4_t y1_hi = vmull_s16(vget_high_s16(y1_s16), c298);

                    int32x4_t r_lo = vshrq_n_s32(vaddq_s32(y1_lo, r_uv_lo), 8);
                    int32x4_t g_lo = vshrq_n_s32(vaddq_s32(y1_lo, g_uv_lo), 8);
                    int32x4_t b_lo = vshrq_n_s32(vaddq_s32(y1_lo, b_uv_lo), 8);

                    int32x4_t r_hi = vshrq_n_s32(vaddq_s32(y1_hi, r_uv_hi), 8);
                    int32x4_t g_hi = vshrq_n_s32(vaddq_s32(y1_hi, g_uv_hi), 8);
                    int32x4_t b_hi = vshrq_n_s32(vaddq_s32(y1_hi, b_uv_hi), 8);

                    uint8x8x4_t bgra;
                    bgra.val[0] = vqmovun_s16(vcombine_s16(vqmovn_s32(b_lo), vqmovn_s32(b_hi)));
                    bgra.val[1] = vqmovun_s16(vcombine_s16(vqmovn_s32(g_lo), vqmovn_s32(g_hi)));
                    bgra.val[2] = vqmovun_s16(vcombine_s16(vqmovn_s32(r_lo), vqmovn_s32(r_hi)));
                    bgra.val[3] = zero_u8;
                    vst4_u8((uint8_t*)(or1 + i), bgra);
                }
            }

            // Scalar tail for 2x2 macro-pixels
            for (; i < w; i += 2) {
                const int D = (int)ur[i / 2] - 128;
                const int E = (int)vr[i / 2] - 128;
                const int r_chroma = 459 * E + 128;
                const int g_chroma = -55 * D - 136 * E + 128;
                const int b_chroma = 541 * D + 128;

                const int Y00 = 298 * ((int)yr0[i] - 16);
                or0[i] = ((uint32_t)clamp_u8((Y00 + r_chroma) >> 8) << 16) |
                         ((uint32_t)clamp_u8((Y00 + g_chroma) >> 8) << 8)  |
                         (uint32_t)clamp_u8((Y00 + b_chroma) >> 8);

                const int Y10 = 298 * ((int)yr1[i] - 16);
                or1[i] = ((uint32_t)clamp_u8((Y10 + r_chroma) >> 8) << 16) |
                         ((uint32_t)clamp_u8((Y10 + g_chroma) >> 8) << 8)  |
                         (uint32_t)clamp_u8((Y10 + b_chroma) >> 8);

                if (i + 1 < w) {
                    const int Y01 = 298 * ((int)yr0[i + 1] - 16);
                    or0[i + 1] = ((uint32_t)clamp_u8((Y01 + r_chroma) >> 8) << 16) |
                                 ((uint32_t)clamp_u8((Y01 + g_chroma) >> 8) << 8)  |
                                 (uint32_t)clamp_u8((Y01 + b_chroma) >> 8);

                    const int Y11 = 298 * ((int)yr1[i + 1] - 16);
                    or1[i + 1] = ((uint32_t)clamp_u8((Y11 + r_chroma) >> 8) << 16) |
                                 ((uint32_t)clamp_u8((Y11 + g_chroma) >> 8) << 8)  |
                                 (uint32_t)clamp_u8((Y11 + b_chroma) >> 8);
                }
            }
        }
#else
        // 2x2 macro-pixel scalar conversion sharing chroma across 4 pixels
        for (int cy = cy_start; cy < cy_end; ++cy) {
            if (dirty_strips && !dirty_strips[cy]) continue;

            const int j0 = cy * 2;
            const uint8_t* yr0 = Y + (std::size_t)j0 * w;
            const uint8_t* yr1 = yr0 + w;
            const uint8_t* ur = U + (std::size_t)cy * cw;
            const uint8_t* vr = V + (std::size_t)cy * cw;
            uint32_t* or0 = o + (std::size_t)j0 * w;
            uint32_t* or1 = or0 + w;

            for (int i = 0; i < w; i += 2) {
                const int D = (int)ur[i / 2] - 128;
                const int E = (int)vr[i / 2] - 128;
                const int r_chroma = 459 * E + 128;
                const int g_chroma = -55 * D - 136 * E + 128;
                const int b_chroma = 541 * D + 128;

                const int Y00 = 298 * ((int)yr0[i] - 16);
                or0[i] = ((uint32_t)clamp_u8((Y00 + r_chroma) >> 8) << 16) |
                         ((uint32_t)clamp_u8((Y00 + g_chroma) >> 8) << 8)  |
                         (uint32_t)clamp_u8((Y00 + b_chroma) >> 8);

                const int Y10 = 298 * ((int)yr1[i] - 16);
                or1[i] = ((uint32_t)clamp_u8((Y10 + r_chroma) >> 8) << 16) |
                         ((uint32_t)clamp_u8((Y10 + g_chroma) >> 8) << 8)  |
                         (uint32_t)clamp_u8((Y10 + b_chroma) >> 8);

                if (i + 1 < w) {
                    const int Y01 = 298 * ((int)yr0[i + 1] - 16);
                    or0[i + 1] = ((uint32_t)clamp_u8((Y01 + r_chroma) >> 8) << 16) |
                                 ((uint32_t)clamp_u8((Y01 + g_chroma) >> 8) << 8)  |
                                 (uint32_t)clamp_u8((Y01 + b_chroma) >> 8);

                    const int Y11 = 298 * ((int)yr1[i + 1] - 16);
                    or1[i + 1] = ((uint32_t)clamp_u8((Y11 + r_chroma) >> 8) << 16) |
                                 ((uint32_t)clamp_u8((Y11 + g_chroma) >> 8) << 8)  |
                                 (uint32_t)clamp_u8((Y11 + b_chroma) >> 8);
                }
            }
        }
#endif
    }
};
