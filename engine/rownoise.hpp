// Row noise removal (--row-noise). Off by default: with it the output is no longer byte-identical to
// zraw-parser's.
//
// CMOS sensors add a small offset to each row as it is read out, different in every frame. On the E2
// it is about 14% of the read noise (0.27 DN14 in Low Noise 14-bit, 0.10 DN12 in normal 12-bit, ISO
// 500), one value across the whole row, the same for both colors in it, uncorrelated between
// neighboring rows; the part that repeats from frame to frame is a fifth of that. It only shows as
// horizontal lines when deep shadows are pushed several stops.
//
// The offsets are estimated from each frame itself, so nothing here is specific to one camera:
//  - For every photosite, the mean of the same-color rows 2 to 16 above it and 2 to 16 below it is
//    the scene without this row's offset (the neighbors' offsets average out).
//  - Only dark photosites count (6 stops or more under clip, where the lines show and shot noise is
//    small), and only where the rows above and below agree (no horizontal edge passing through).
//  - Scene structure that runs along a row (brick mortar, boards, a window grille) looks exactly like
//    an offset there, and the first version painted it across whole rows (C0318: corrections up to
//    6 DN against 0.3 of real row noise). Three guards keep it out:
//      1. the frame's own noise by brightness (photosite minus baseline, 8 brightness bands): a
//         photosite further than 2.5 x that noise from its baseline is scene detail and is left out;
//         the rest are weighted by their noise;
//      2. a real offset is the same across the row: the row's four quarters must agree within their
//         noise, or the row is left alone;
//      3. no correction bigger than 3.5 x the frame's row noise (measured robustly from the rows).
//  - Rows with few usable photosites get a proportionally smaller correction (estimate variance
//    against the frame's row variance), and the corrections average to zero, so black stays put.
//  - Two passes: the second sees neighbors that are already corrected.
// The offsets are fractions of a DN, so 12-bit frames are raised to 14 bits (x 4) and the result is
// dithered to whole numbers (adds 1% noise). With keep12 (lossless and uncompressed, where 14-bit files
// are bigger) a 12-bit frame is estimated the same way but written back as 12-bit, dithered at that
// depth, which adds more noise of its own. Clipped photosites keep their value.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>
#include "zraw.hpp"

namespace rownoise_detail
{
    constexpr int SEGS = 4;   // row quarters for guard 2

    // Uniform [0, 1) from a frame seed and a photosite index (splitmix64), so the dither is reproducible
    inline float Dither(uint64_t seed, uint64_t i)
    {
        uint64_t z = seed * 0x9E3779B97F4A7C15ull + i + 0x632BE59BD9B4E019ull;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return (float)((z ^ (z >> 31)) >> 40) * (1.0f / 16777216.0f);
    }

    inline float Median(std::vector<float>& v)
    {
        const size_t m = v.size() / 2;
        std::nth_element(v.begin(), v.begin() + m, v.end());
        return v[m];
    }

    // Robust spread (1.4826 x median absolute deviation from the median)
    inline float Spread(std::vector<float> v)
    {
        const float med = Median(v);
        for (auto& x : v) x = std::fabs(x - med);
        return 1.4826f * Median(v);
    }

    // Noise of one brightness band: standard deviation within 4 widths of the median, the width being
    // half the 16th-to-84th percentile range. Median-absolute-deviation estimates collapse on 12-bit
    // frames raised to 14 bits (residuals in steps of 4, most photosites of a band on one value) and read
    // 0.1 DN instead of 3, which made the guards reject every row there.
    inline float BandNoise(std::vector<float> v)
    {
        const size_t n = v.size(), lo = n * 16 / 100, hi = n * 84 / 100;
        std::nth_element(v.begin(), v.begin() + lo, v.end());
        const float q16 = v[lo];
        std::nth_element(v.begin(), v.begin() + hi, v.end());
        const float q84 = v[hi];
        const float med = Median(v), lim = 4.0f * std::max((q84 - q16) / 2, 1e-3f);
        double s2 = 0;
        int k = 0;
        for (float x : v) if (std::fabs(x - med) < lim) { s2 += (double)(x - med) * (x - med); ++k; }
        return k > 1 ? (float)std::sqrt(s2 / k) : lim / 4;
    }
}

// Raises a 12-bit frame to 14 bits: samples and black x 4, the clip codes 4094/4095 to 16382/16383
inline void PromoteTo14(ZrawFrame& f, uint16_t* cfa)
{
    if (f.bits() != 12) return;
    const size_t n = (size_t)f.width * f.height;
    for (size_t i = 0; i < n; ++i) cfa[i] = (uint16_t)(cfa[i] >= 4094 ? 16383 - (4095 - cfa[i]) : cfa[i] * 4);
    for (auto& b : f.black) b = (uint16_t)(b * 4);
    f.bitdepth_code = 3;   // 8 + 2 x 3 = 14 bits
}

// Removes the per-row offsets in place. `seed` picks the dither (use the frame index). keep12: a 12-bit
// frame stays 12-bit.
inline void RemoveRowNoise(ZrawFrame& f, uint16_t* cfa, uint64_t seed, bool keep12 = false)
{
    using namespace rownoise_detail;
    if (f.bits() != 12 && f.bits() != 14) return;
    const bool demote = keep12 && f.bits() == 12;
    PromoteTo14(f, cfa);
    const int W = (int)f.width, H = (int)f.height, K = 8;
    const float black = (f.black[0] + f.black[1] + f.black[2] + f.black[3]) / 4.0f;
    const int clip = (1 << f.bits()) - 2;
    const float dark = black + (clip - black) / 64.0f;
    const int levels = (int)(dark - black) + 2;   // noise table: one entry per DN of baseline above black

    std::vector<float> off(H, 0.0f), est(H), var(H), up(W), dn(W), sigma(levels, 1.0f);
    std::vector<int> cnt(H);
    struct Sample { float gap, level, res; };
    std::vector<Sample> samples;
    const std::vector<uint16_t> zero(W, 0);
    auto q = [&](int y, int x) { return cfa[(size_t)y * W + x] - off[y]; };
    // Per row: up = sum of same-color rows y-2..y-2K, dn = rows y+2..y+2K. The first sweep (once per
    // frame) samples dark photosites for the edge limit and the noise table; each pass then estimates.
    float gap_limit = 0.0f;
    [&] {   // estimation; returns early when there is nothing to correct
    for (int pass = 0; pass < 2; ++pass)
    {
        for (int sweep = pass ? 1 : 0; sweep < 2; ++sweep)
        {
            for (int par = 0; par < 2; ++par)
            {
                std::fill(up.begin(), up.end(), 0.0f);
                std::fill(dn.begin(), dn.end(), 0.0f);
                int nu = 0, nd = 0;
                for (int y = par + 2; y <= par + 2 * K && y < H; y += 2, ++nd)
                    for (int x = 0; x < W; ++x) dn[x] += q(y, x);
                for (int y = par; y < H; y += 2)
                {
                    if (sweep) { est[y] = 0.0f; var[y] = 0.0f; cnt[y] = 0; }
                    if (nu && nd)
                    {
                        const float iu = 1.0f / nu, id = 1.0f / nd, ib = 1.0f / (nu + nd);
                        double sw[SEGS] = {}, swr[SEGS] = {};
                        int sn[SEGS] = {}, n = 0;
                        for (int x = 0; x < W; ++x)
                        {
                            const float b = (up[x] + dn[x]) * ib;
                            if (b >= dark) continue;
                            const float g = std::fabs(up[x] * iu - dn[x] * id), r = q(y, x) - b;
                            if (!sweep) { if ((x & 15) == 0) samples.push_back({g, b - black, r}); continue; }
                            if (g >= gap_limit) continue;
                            const float s = sigma[std::min(std::max((int)(b - black), 0), levels - 1)];
                            if (std::fabs(r) >= 2.5f * s) continue;    // guard 1: scene detail
                            const int k = x * SEGS / W;
                            const double w = 1.0 / ((double)s * s);
                            sw[k] += w; swr[k] += w * r; ++sn[k]; ++n;
                        }
                        if (sweep && n >= 32)
                        {
                            double tw = 0, twr = 0;
                            for (int k = 0; k < SEGS; ++k) { tw += sw[k]; twr += swr[k]; }
                            const double e = twr / tw;
                            double chi = 0;
                            int segs = 0;
                            for (int k = 0; k < SEGS; ++k)
                                if (sn[k] >= 16) { const double d = swr[k] / sw[k] - e; chi += d * d * sw[k]; ++segs; }
                            if (segs < 2 || chi <= 3.0 * (segs - 1) + 6.0)   // guard 2: same offset across the row
                            {
                                est[y] = (float)e;
                                var[y] = (float)(1.0 / tw * (1.0 + 1.0 / (2 * K)));
                                cnt[y] = n;
                            }
                        }
                    }
                    // Slide both windows two rows down in one go: up gains row y and loses y-2K, dn loses
                    // y+2 and gains y+2+2K. Rows that don't exist read as zero.
                    auto row = [&](int r, bool exists, float& o) { o = exists ? off[r] : 0.0f; return exists ? cfa + (size_t)r * W : zero.data(); };
                    float o_old, o_in, o_out, o_new;
                    const bool has_old = y >= par + 2 * K, has_out = y + 2 < H, has_new = y + 2 + 2 * K < H;
                    const uint16_t* r_old = row(y - 2 * K, has_old, o_old);
                    const uint16_t* r_in = cfa + (size_t)y * W;
                    const uint16_t* r_out = row(y + 2, has_out, o_out);
                    const uint16_t* r_new = row(y + 2 + 2 * K, has_new, o_new);
                    o_in = off[y];
                    const float du = o_old - o_in, dd = o_out - o_new;
                    for (int x = 0; x < W; ++x)
                    {
                        up[x] += (float)r_in[x] - (float)r_old[x] + du;
                        dn[x] += (float)r_new[x] - (float)r_out[x] + dd;
                    }
                    if (!has_old) ++nu;
                    nd += (has_new ? 1 : 0) - (has_out ? 1 : 0);
                }
            }
            if (!sweep)
            {
                // Edge limit, then the noise table from the samples that pass it: 8 brightness bands of
                // equal size, the robust spread of photosite minus baseline in each, linear in between
                if (samples.size() < 256) return;   // (almost) no dark area: the lines can't show
                std::vector<float> v(samples.size());
                for (size_t i = 0; i < samples.size(); ++i) v[i] = samples[i].gap;
                gap_limit = 2.5f * 1.4826f * Median(v);
                std::vector<Sample> ok;
                for (auto& s : samples) if (s.gap < gap_limit) ok.push_back(s);
                if (ok.size() < 256) return;
                std::sort(ok.begin(), ok.end(), [](const Sample& a, const Sample& b) { return a.level < b.level; });
                float cen[8], sig[8];
                for (int i = 0; i < 8; ++i)
                {
                    const size_t a = ok.size() * i / 8, b = ok.size() * (i + 1) / 8;
                    std::vector<float> r;
                    for (size_t j = a; j < b; ++j) r.push_back(ok[j].res);
                    cen[i] = (ok[a].level + ok[b - 1].level) / 2;
                    sig[i] = std::max(BandNoise(r), 1e-3f);
                }
                for (int l = 0; l < levels; ++l)
                {
                    int i = 0;
                    while (i < 7 && cen[i + 1] < l) ++i;
                    const float t = i < 7 && cen[i + 1] > cen[i] ? std::min(std::max((l - cen[i]) / (cen[i + 1] - cen[i]), 0.0f), 1.0f) : 0.0f;
                    sigma[l] = l <= cen[0] ? sig[0] : l >= cen[7] ? sig[7] : sig[i] + t * (sig[i + 1] - sig[i]);
                }
            }
        }
        // Frame row variance from well-measured rows (median and spread, so scene rows that slipped
        // through can't inflate it), then a shrunk, capped, zero-mean correction
        std::vector<float> e, v;
        for (int y = 0; y < H; ++y) if (cnt[y] >= 1000) { e.push_back(est[y]); v.push_back(var[y]); }
        if (e.size() <= 20) break;
        const float spread = Spread(e);
        const double rowvar = std::max(0.0, (double)spread * spread - Median(v));
        const float cap = 3.5f * (float)std::sqrt(rowvar);
        std::vector<float> add(H, 0.0f);
        double asum = 0;
        int an = 0;
        for (int y = 0; y < H; ++y)
        {
            if (!cnt[y]) continue;
            const float a = (float)(est[y] * rowvar / (rowvar + var[y]));
            if (std::fabs(a) > cap) continue;   // guard 3: bigger than row noise gets
            add[y] = a; asum += a; ++an;
        }
        const float amean = an ? (float)(asum / an) : 0.0f;
        for (int y = 0; y < H; ++y) if (add[y] != 0.0f) off[y] += add[y] - amean;
    }
    }();

    // Subtract with dither; clipped photosites stay as they are
    if (demote)
    {
        for (int y = 0; y < H; ++y)
        {
            uint16_t* r = cfa + (size_t)y * W;
            for (int x = 0; x < W; ++x)
            {
                if (r[x] >= clip) { r[x] = (uint16_t)(4095 - (16383 - r[x])); continue; }
                const float v = std::floor((r[x] - off[y]) * 0.25f + Dither(seed, (uint64_t)y * W + x));
                r[x] = (uint16_t)std::min(std::max(v, 0.0f), 4093.0f);
            }
        }
        for (auto& b : f.black) b = (uint16_t)(b / 4);
        f.bitdepth_code = 2;   // back to 12 bits
        return;
    }
    for (int y = 0; y < H; ++y)
    {
        if (off[y] == 0.0f) continue;
        uint16_t* r = cfa + (size_t)y * W;
        for (int x = 0; x < W; ++x)
        {
            if (r[x] >= clip) continue;
            const float v = std::floor(r[x] - off[y] + Dither(seed, (uint64_t)y * W + x));
            r[x] = (uint16_t)std::min(std::max(v, 0.0f), (float)(clip - 1));
        }
    }
}
