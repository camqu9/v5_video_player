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
 * @brief High-performance streaming video player for VEX V5.
 *
 * Supports V5P video files (.v5p / .v5y) containing either YUV420 or RGB24 frames,
 * with or without LZ4 frame compression. Leverages ARM NEON SIMD vectorization
 * for lightning-fast color conversion and direct hardware screen blitting.
 */
class V5P {
public:
    V5P() : st_(false), playing_(false) {}
    ~V5P() { stop(); }

    /**
     * @brief Request asynchronous playback stop.
     */
    void stop() {
        st_.store(true, std::memory_order_relaxed);
    }

    /**
     * @brief Check if video playback is currently active.
     */
    bool is_playing() const {
        return playing_.load(std::memory_order_relaxed);
    }

    /**
     * @brief Stream and render video from MicroSD card.
     *
     * @param fp Path to video file (e.g. "/usd/video.v5p")
     * @param loop If true, automatically rewinds to the first frame on EOF
     * @return true if playback finished normally or was stopped cleanly, false on error
     */
    bool video(const char* fp, bool loop = true) {
        if (!fp || fp[0] == '\0') {
            std::printf("V5P: Invalid file path\n");
            return false;
        }

        // Prevent concurrent playback on the same V5P player instance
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

        // 3. Configure 64KB I/O buffer to minimize SD card read latency spikes
        std::vector<char> io_buffer(64 * 1024);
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

        bool compressed = false;
        int color_format = 0; // 0 = RGB24, 1 = YUV420

        if (!std::memcmp(H, "V5RU", 4))      { compressed = false; color_format = 0; }
        else if (!std::memcmp(H, "V5RZ", 4)) { compressed = true;  color_format = 0; }
        else if (!std::memcmp(H, "V5YU", 4)) { compressed = false; color_format = 1; }
        else if (!std::memcmp(H, "V5YZ", 4)) { compressed = true;  color_format = 1; }
        else {
            pros::screen::set_pen(pros::Color::red);
            pros::screen::print(pros::E_TEXT_MEDIUM, 1, "V5P: Bad magic in '%s'", fp);
            std::printf("V5P: Bad magic in '%s'\n", fp);
            std::fclose(f);
            return false;
        }

        uint16_t w_raw = 0, h_raw = 0, fps_raw = 0;
        uint32_t total_frames = 0;
        std::memcpy(&w_raw, H + 4, 2);
        std::memcpy(&h_raw, H + 6, 2);
        std::memcpy(&fps_raw, H + 8, 2);
        std::memcpy(&total_frames, H + 12, 4);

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

        if (color_format == 1 && ((w & 1) || (h & 1))) {
            pros::screen::set_pen(pros::Color::red);
            pros::screen::print(pros::E_TEXT_MEDIUM, 1, "V5P: YUV420 needs even dims");
            std::printf("V5P: YUV420 requires even dimensions, got %dx%d\n", w, h);
            std::fclose(f);
            return false;
        }

        const std::size_t pc = (std::size_t)w * h;
        const std::size_t cw = (std::size_t)w / 2;
        const std::size_t ch = (std::size_t)h / 2;
        const std::size_t fs = color_format == 0 ? pc * 3 : pc + cw * ch * 2;
        const std::size_t mc = (std::size_t)LZ4_compressBound((int)fs);

        std::vector<uint8_t> buf(fs);
        std::vector<uint8_t> cz;
        std::vector<uint32_t> px(pc);

        if (compressed) cz.resize(mc);

        const uint8_t* yp = buf.data();
        const uint8_t* up = yp + pc;
        const uint8_t* vp = up + cw * ch;

        constexpr int SW = 480, SH = 240;
        const int dw = std::min(w, SW);
        const int dh = std::min(h, SH);
        const int dx = (SW - dw) / 2;
        const int dy = (SH - dh) / 2;
        const int sx = (w - dw) / 2;
        const int sy = (h - dh) / 2;
        uint32_t* const s = px.data() + (std::size_t)sy * w + sx;

        // Clear screen once if video doesn't completely cover the display (letterboxing)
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

            if (compressed) {
                uint32_t ps = 0;
                if (std::fread(&ps, 4, 1, f) != 1) {
                    if (loop && frames_decoded > 0 && !std::ferror(f)) {
                        std::clearerr(f);
                        if (std::fseek(f, 16, SEEK_SET) == 0) {
                            if (std::fread(&ps, 4, 1, f) == 1) {
                                goto process_compressed;
                            }
                        }
                    }
                    break; // EOF or read failure
                }

            process_compressed:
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
                                goto process_frame;
                            }
                        }
                    }
                    break; // EOF or read failure
                }
            process_frame:;
            }

            // Convert frame to 32-bit screen pixels
            if (color_format == 0) {
                convert_rgb24_to_screen(buf.data(), pc, px.data());
            } else {
                convert_yuv420_to_screen(yp, up, vp, w, h, px.data());
            }

            // Direct hardware sub-rectangle blit using native pitch/stride 'w'
            vexDisplayCopyRect(dx, dy, dx + dw - 1, dy + dh - 1, s, w);
            vexDisplayRender(false, false);

            ++frames_decoded;

            // Framerate pacing with sub-millisecond accumulator
            pa += 1000;
            const uint32_t pd = pa / fr;
            pa %= fr;
            nf += pd;

            const int32_t now = (int32_t)pros::millis();
            const int32_t wt = (int32_t)(nf - now);
            if (wt > 0) {
                pros::delay((uint32_t)wt);
            } else {
                // If fell behind by more than 2 frames, resynchronize epoch to avoid bursts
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
    std::atomic<bool> st_{false};
    std::atomic<bool> playing_{false};

    static inline uint8_t clamp_u8(int v) {
        return (uint8_t)std::clamp(v, 0, 255);
    }

    /**
     * @brief Convert RGB24 (3 bytes/pixel) to screen pixel format (0x00RRGGBB).
     */
    static void convert_rgb24_to_screen(const uint8_t* p, std::size_t n, uint32_t* o) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        std::size_t i = 0;
        const uint8x8_t zero = vdup_n_u8(0);
        for (; i + 8 <= n; i += 8) {
            uint8x8x3_t rgb = vld3_u8(p + i * 3);
            uint8x8x4_t bgra;
            bgra.val[0] = rgb.val[2]; // Blue
            bgra.val[1] = rgb.val[1]; // Green
            bgra.val[2] = rgb.val[0]; // Red
            bgra.val[3] = zero;       // Alpha / Unused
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
     * @brief Convert YUV420 planar to screen pixel format (0x00RRGGBB) via BT.709.
     */
    static void convert_yuv420_to_screen(const uint8_t* Y, const uint8_t* U, const uint8_t* V,
                                        int w, int h, uint32_t* o) {
        const int cw = w / 2;

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        const int16x4_t c298 = vdup_n_s16(298);
        const int16x4_t c459 = vdup_n_s16(459);
        const int16x4_t c55  = vdup_n_s16(55);
        const int16x4_t c136 = vdup_n_s16(136);
        const int16x4_t c541 = vdup_n_s16(541);
        const int32x4_t c128 = vdupq_n_s32(128);
        const uint8x8_t zero_u8 = vdup_n_u8(0);

        for (int j = 0; j < h; ++j) {
            const uint8_t* yr = Y + (std::size_t)j * w;
            const uint8_t* ur = U + (std::size_t)(j / 2) * cw;
            const uint8_t* vr = V + (std::size_t)(j / 2) * cw;
            uint32_t* or_ = o + (std::size_t)j * w;

            int i = 0;
            for (; i <= w - 8; i += 8) {
                uint8x8_t y_u8 = vld1_u8(yr + i);

                uint32_t u_val, v_val;
                std::memcpy(&u_val, ur + (i / 2), 4);
                std::memcpy(&v_val, vr + (i / 2), 4);

                uint8x8_t u_half = vreinterpret_u8_u32(vset_lane_u32(u_val, vdup_n_u32(0), 0));
                uint8x8_t v_half = vreinterpret_u8_u32(vset_lane_u32(v_val, vdup_n_u32(0), 0));

                uint8x8_t u_u8 = vzip_u8(u_half, u_half).val[0];
                uint8x8_t v_u8 = vzip_u8(v_half, v_half).val[0];

                int16x8_t y_s16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(y_u8)), vdupq_n_s16(16));
                int16x8_t u_s16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u_u8)), vdupq_n_s16(128));
                int16x8_t v_s16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v_u8)), vdupq_n_s16(128));

                // Process low 4 pixels
                int16x4_t y_lo = vget_low_s16(y_s16);
                int16x4_t u_lo = vget_low_s16(u_s16);
                int16x4_t v_lo = vget_low_s16(v_s16);

                int32x4_t y32_lo = vmlal_s16(c128, y_lo, c298);
                int32x4_t r32_lo = vmlal_s16(y32_lo, v_lo, c459);
                int32x4_t g32_lo = vmlsl_s16(vmlsl_s16(y32_lo, u_lo, c55), v_lo, c136);
                int32x4_t b32_lo = vmlal_s16(y32_lo, u_lo, c541);

                // Process high 4 pixels
                int16x4_t y_hi = vget_high_s16(y_s16);
                int16x4_t u_hi = vget_high_s16(u_s16);
                int16x4_t v_hi = vget_high_s16(v_s16);

                int32x4_t y32_hi = vmlal_s16(c128, y_hi, c298);
                int32x4_t r32_hi = vmlal_s16(y32_hi, v_hi, c459);
                int32x4_t g32_hi = vmlsl_s16(vmlsl_s16(y32_hi, u_hi, c55), v_hi, c136);
                int32x4_t b32_hi = vmlal_s16(y32_hi, u_hi, c541);

                // Shift right by 8
                r32_lo = vshrq_n_s32(r32_lo, 8);
                g32_lo = vshrq_n_s32(g32_lo, 8);
                b32_lo = vshrq_n_s32(b32_lo, 8);

                r32_hi = vshrq_n_s32(r32_hi, 8);
                g32_hi = vshrq_n_s32(g32_hi, 8);
                b32_hi = vshrq_n_s32(b32_hi, 8);

                // Saturate to unsigned 8-bit [0..255]
                uint8x8_t r_u8 = vqmovun_s16(vcombine_s16(vqmovn_s32(r32_lo), vqmovn_s32(r32_hi)));
                uint8x8_t g_u8 = vqmovun_s16(vcombine_s16(vqmovn_s32(g32_lo), vqmovn_s32(g32_hi)));
                uint8x8_t b_u8 = vqmovun_s16(vcombine_s16(vqmovn_s32(b32_lo), vqmovn_s32(b32_hi)));

                // Interleaved BGRA store (little-endian: B=byte0, G=byte1, R=byte2, A=byte3)
                uint8x8x4_t bgra;
                bgra.val[0] = b_u8;
                bgra.val[1] = g_u8;
                bgra.val[2] = r_u8;
                bgra.val[3] = zero_u8;

                vst4_u8((uint8_t*)(or_ + i), bgra);
            }

            // Scalar fallback for remaining pixels in row
            for (; i < w; i += 2) {
                const int D = (int)ur[i / 2] - 128;
                const int E = (int)vr[i / 2] - 128;
                const int r_chroma = 459 * E + 128;
                const int g_chroma = -55 * D - 136 * E + 128;
                const int b_chroma = 541 * D + 128;

                // Pixel 0
                const int C0 = (int)yr[i] - 16;
                const int Y0 = 298 * C0;
                or_[i] = ((uint32_t)clamp_u8((Y0 + r_chroma) >> 8) << 16) |
                         ((uint32_t)clamp_u8((Y0 + g_chroma) >> 8) << 8)  |
                         (uint32_t)clamp_u8((Y0 + b_chroma) >> 8);

                // Pixel 1 (if within bounds)
                if (i + 1 < w) {
                    const int C1 = (int)yr[i + 1] - 16;
                    const int Y1 = 298 * C1;
                    or_[i + 1] = ((uint32_t)clamp_u8((Y1 + r_chroma) >> 8) << 16) |
                                 ((uint32_t)clamp_u8((Y1 + g_chroma) >> 8) << 8)  |
                                 (uint32_t)clamp_u8((Y1 + b_chroma) >> 8);
                }
            }
        }
#else
        // Optimized scalar conversion sharing chroma computation across horizontal pairs
        for (int j = 0; j < h; ++j) {
            const uint8_t* yr = Y + (std::size_t)j * w;
            const uint8_t* ur = U + (std::size_t)(j / 2) * cw;
            const uint8_t* vr = V + (std::size_t)(j / 2) * cw;
            uint32_t* or_ = o + (std::size_t)j * w;

            for (int i = 0; i < w; i += 2) {
                const int D = (int)ur[i / 2] - 128;
                const int E = (int)vr[i / 2] - 128;
                const int r_chroma = 459 * E + 128;
                const int g_chroma = -55 * D - 136 * E + 128;
                const int b_chroma = 541 * D + 128;

                // Pixel 0
                const int C0 = (int)yr[i] - 16;
                const int Y0 = 298 * C0;
                or_[i] = ((uint32_t)clamp_u8((Y0 + r_chroma) >> 8) << 16) |
                         ((uint32_t)clamp_u8((Y0 + g_chroma) >> 8) << 8)  |
                         (uint32_t)clamp_u8((Y0 + b_chroma) >> 8);

                // Pixel 1
                if (i + 1 < w) {
                    const int C1 = (int)yr[i + 1] - 16;
                    const int Y1 = 298 * C1;
                    or_[i + 1] = ((uint32_t)clamp_u8((Y1 + r_chroma) >> 8) << 16) |
                                 ((uint32_t)clamp_u8((Y1 + g_chroma) >> 8) << 8)  |
                                 (uint32_t)clamp_u8((Y1 + b_chroma) >> 8);
                }
            }
        }
#endif
    }
};
