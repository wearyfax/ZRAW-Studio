// Hot and dead pixel removal for the previews. DNG conversion doesn't change pixels: it writes the
// camera's list into each DNG as a FixBadPixelsList opcode (BadPixelOpcodes in movparse.hpp), and the
// raw processor repairs them.
//
// Two sources, merged:
//  - The camera's defect list: the 'dpc' block in frame 0. Entries are little-endian (y << 16 | x) in
//    final CFA coordinates. On the E2 it is a factory map (one table, tagged 100) whose pixels are only
//    slightly warm at high ISO, so on its own it misses the hot pixels that show.
//  - Stuck pixels found in the footage: frames spread through the clip are checked, and a photosite
//    that sits well above (hot) or below (dead) every same-color neighbor in most of them is stuck.
//    Noise and fine moving detail don't repeat at one spot, so they are left alone.
// Each defective photosite is replaced by the median of its four nearest same-color neighbors.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <thread>
#include <vector>
#include "clip.hpp"

// Camera list from a frame's 'dpc' block (all tables, bright and dark), as linear CFA indices
inline void AddCameraDefects(const ZrawFrame& f, int W, int H, std::vector<uint32_t>& out)
{
    for (uint32_t yx : CameraDefects(f))
    {
        const uint32_t x = yx & 0xFFFF, y = yx >> 16;
        if ((int)x < W && (int)y < H) out.push_back(y * (uint32_t)W + x);
    }
}

// Photosites more than `threshold` above every same-color neighbor (or below every one) in at
// least three quarters of `samples` frames spread through the clip. Decodes the samples in parallel.
inline std::vector<uint32_t> FindStuckPixels(const ZrawClip& clip, int samples = 8, int threshold = 32)
{
    const int W = clip.width, H = clip.height;
    std::vector<int> picks;
    for (int i = 0; i < samples; ++i)
    {
        int f = samples > 1 ? (int)((int64_t)i * (clip.frames - 1) / (samples - 1)) : 0;
        if (picks.empty() || picks.back() != f) picks.push_back(f);
    }
    std::vector<std::vector<uint32_t>> found(picks.size());
    std::vector<std::thread> pool;
    for (size_t k = 0; k < picks.size(); ++k)
        pool.emplace_back([&, k] {
            std::vector<uint8_t> data;
            std::vector<uint16_t> cfa;
            ZrawFrame f;
            std::string err;
            if (!clip.Decode(picks[k], data, f, cfa, err)) return;
            for (int y = 2; y < H - 2; ++y)
            {
                const uint16_t* r = cfa.data() + (size_t)y * W;
                for (int x = 2; x < W - 2; ++x)
                {
                    const int v = r[x];
                    const uint16_t nb[8] = {r[x - 2], r[x + 2], r[x - 2 * W], r[x + 2 * W], r[x - 2 * W - 2], r[x - 2 * W + 2], r[x + 2 * W - 2], r[x + 2 * W + 2]};
                    int hi = nb[0], lo = nb[0];
                    for (int i = 1; i < 8; ++i) { hi = std::max(hi, (int)nb[i]); lo = std::min(lo, (int)nb[i]); }
                    if (v - hi > threshold || lo - v > threshold) found[k].push_back((uint32_t)y * W + x);
                }
            }
        });
    for (auto& t : pool) t.join();

    std::vector<uint32_t> all;
    for (auto& v : found) all.insert(all.end(), v.begin(), v.end());
    std::sort(all.begin(), all.end());
    const size_t need = (picks.size() * 3 + 3) / 4;
    std::vector<uint32_t> stuck;
    for (size_t i = 0; i < all.size();)
    {
        size_t j = i;
        while (j < all.size() && all[j] == all[i]) ++j;
        if (j - i >= need) stuck.push_back(all[i]);
        i = j;
    }
    return stuck;
}

// Camera list plus stuck pixels, sorted and without duplicates
// Setting the environment variable ZRAW_NO_DEFECTS turns repair off, for before/after comparisons.
inline std::vector<uint32_t> BuildDefectMap(const ZrawClip& clip)
{
    if (getenv("ZRAW_NO_DEFECTS")) return {};
    std::vector<uint32_t> map = FindStuckPixels(clip);
    std::vector<uint8_t> data;
    ZrawFrame f0;
    std::string err;
    if (auto cf = clip.Cineform())   // CineForm RAW keeps the same list in its first sample's BADP item
    {
        for (uint32_t yx : cf->bad_pixels)
            if ((int)(yx & 0xFFFF) < clip.width && (int)(yx >> 16) < clip.height) map.push_back((yx >> 16) * (uint32_t)clip.width + (yx & 0xFFFF));
    }
    else if (clip.Read(0, data) && ParseZrawFrame(data.data(), data.size() - 16, f0, err)) AddCameraDefects(f0, clip.width, clip.height, map);
    std::sort(map.begin(), map.end());
    map.erase(std::unique(map.begin(), map.end()), map.end());
    return map;
}

// Replaces each listed photosite with the median of its four nearest same-color neighbors
inline void RepairDefects(uint16_t* cfa, int W, int H, const std::vector<uint32_t>& map)
{
    for (uint32_t i : map)
    {
        const int x = (int)(i % (uint32_t)W), y = (int)(i / (uint32_t)W);
        int v[4], n = 0;
        if (x >= 2) v[n++] = cfa[i - 2];
        if (x < W - 2) v[n++] = cfa[i + 2];
        if (y >= 2) v[n++] = cfa[i - 2 * (size_t)W];
        if (y < H - 2) v[n++] = cfa[i + 2 * (size_t)W];
        if (!n) continue;
        std::sort(v, v + n);
        cfa[i] = (uint16_t)(n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2] + 1) / 2);
    }
}
