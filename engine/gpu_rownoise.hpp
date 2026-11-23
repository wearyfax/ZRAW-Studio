// Row noise removal (--row-noise) on the GPU: the same algorithm as rownoise.hpp, which stays the CPU
// path and the reference. On 16 threads the CPU pass halved conversion speed; here the CPU only copies
// the frame in and out.
//
// Kernels, all on one frame buffer (two 16-bit samples per element):
//  - promote_main: 12-bit frames to 14 bits, as PromoteTo14.
//  - base_main: one thread per column, color and run of 32 same-color rows slides the up and down sums
//    along its run, as the CPU does over the whole column. Mode 0 writes the CPU's samples (gap, level,
//    photosite minus baseline of dark photosites in every 16th column) and a gap histogram; mode 1
//    writes photosite minus baseline and its noise table entry for every photosite that passes the gap
//    limit and guard 1, or kNoRes.
//  - median_main: the gap median from the histogram (bins of 1/64 DN) and the gap limit.
//  - levels_main, bands_main, bandres_main, sigma_main, table_main: the noise table. The CPU sorts the
//    samples by level and cuts 8 bands of equal count; here a level histogram (1/16 DN bins) gives the bands, each
//    bin going whole to the band its first sample falls in, and a histogram of photosite minus baseline
//    per band (1/16 DN bins) gives BandNoise's percentiles, median and clipped standard deviation.
//    Away from the frame's top and bottom, gaps are multiples of 1/8 DN and levels and residuals of
//    1/16 DN, so the histograms hold the exact values; only the band edges can differ by a few samples.
//  - rows_main: one group per row: the noise-weighted mean per row quarter, guard 2.
//  - solve_main: one group: median and spread of the row estimates (bitonic sorts), the Wiener shrink,
//    guard 3 and the zero-mean update of the offsets, or a stop flag where the CPU would stop.
//  - apply_main: subtracts with the same splitmix64 dither (64-bit math from 32-bit halves); with
//    keep12, a promoted 12-bit frame is written back as 12-bit (every row, dithered at that depth).
// Frames taller than 4096 rows (the sort size) go to the CPU.
//
// A few Removers (frame buffers on one GPU) are shared by all worker threads; see Remove below.
#pragma once
#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "gpu_lossy.hpp"
#include "zraw.hpp"

namespace gpu_rownoise
{
    using Microsoft::WRL::ComPtr;
    using gpu_lossy::make_buffer;
    using gpu_lossy::make_uav;

    static const char kShader[] = R"HLSL(
cbuffer Params : register(b0)
{
    uint W, H, mode, words;          // mode (base_main): 0 samples, 1 residuals; words = W x H / 2
    uint seed_lo, seed_hi, demote, cols;   // demote: write a promoted 12-bit frame back as 12-bit; cols: sample columns
    float dark, clip, black, pad0;   // dark: baseline limit for usable photosites; clip: 16382
    uint levels, nsamp, pad1, pad2;  // levels: noise table size; nsamp = H x cols
};
RWStructuredBuffer<uint>   cfa   : register(u0);   // the frame, two 16-bit samples per element
RWStructuredBuffer<uint>   res   : register(u1);   // per photosite: sample minus baseline and its noise table index (pack), or kNoRes
RWStructuredBuffer<float>  off   : register(u2);   // per row: the offset found so far
RWStructuredBuffer<float4> rowst : register(u3);   // per row: estimate, its variance, samples used
RWStructuredBuffer<uint>   hist  : register(u4);   // histograms, see the offsets below
RWStructuredBuffer<float>  state : register(u5);   // [0] gap limit, [1] stop, [2..9] band centers, [10..17] band noise, [32..] noise table
RWStructuredBuffer<float4> smp   : register(u6);   // sweep 0 samples: gap, level, residual, valid

static const int K = 8;              // same-color rows each side
static const uint RUN = 32;          // same-color rows per base_main thread
static const uint SEGS = 4;          // row quarters for guard 2
static const float kNone = 3.0e38;   // no value
static const uint kNoRes = 0xFFFFFFFF;   // not a usable photosite
// hist layout
static const uint GAP0 = 0, GAPN = 4096;          // gaps, 1/64 DN per bin
static const uint LEV0 = 4096, LEVN = 8192;       // levels from -128 DN, 1/16 DN per bin
static const uint BOL0 = 12288;                   // the band of each level bin
static const uint RES0 = 20480, RESN = 4096;      // per band: residuals from -128 DN, 1/16 DN per bin
static const uint SIG0 = 32;                      // noise table in state

// Residual (1/1024 DN steps, +-2048 DN; the CPU's values are multiples of 1/16 away from the frame's
// top and bottom) and noise table index (9 bits) in one word, so the buffer costs 4 bytes per photosite
uint pack(float r, uint idx) { return ((uint)(clamp(round(r * 1024.0), -2097151.0, 2097151.0) + 2097152.0) << 9) | idx; }
float unpack_res(uint v) { return ((float)(v >> 9) - 2097152.0) / 1024.0; }

uint get(uint i) { uint w = cfa[i >> 1]; return (i & 1) ? (w >> 16) : (w & 0xFFFF); }
uint level_bin(float l) { return (uint)clamp(floor((l + 128.0) * 16.0), 0.0, (float)(LEVN - 1)); }
uint res_bin(float r) { return (uint)clamp(floor((r + 128.0) * 16.0), 0.0, (float)(RESN - 1)); }

[numthreads(64, 1, 1)]
void promote_main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= words) return;
    uint w = cfa[id.x], a = w & 0xFFFF, b = w >> 16;
    a = a >= 4094 ? a + 12288 : a * 4;   // 4094/4095 -> 16382/16383
    b = b >= 4094 ? b + 12288 : b * 4;
    cfa[id.x] = a | (b << 16);
}

// id.x: column (every 16th in mode 0), id.y: run of rows, id.z: row parity
[numthreads(64, 1, 1)]
void base_main(uint3 id : SV_DispatchThreadID)
{
    const uint par = id.z, J = (H - par + 1) / 2;   // same-color rows of this parity
    const uint x = mode == 0 ? id.x * 16 : id.x;
    const uint j0 = id.y * RUN;
    if (x >= W || j0 >= J) return;
    const uint j1 = min(j0 + RUN, J);
    const float limit = state[0];
    float up = 0, dn = 0;
    [loop] for (int k = 1; k <= K; ++k)
    {
        if ((int)j0 >= k) { uint y = par + 2 * (j0 - k); up += (float)get(y * W + x) - off[y]; }
        if (j0 + k < J)   { uint y = par + 2 * (j0 + k); dn += (float)get(y * W + x) - off[y]; }
    }
    [loop] for (uint j = j0; j < j1; ++j)
    {
        const uint y = par + 2 * j, nu = min((uint)K, j), nd = min((uint)K, J - 1 - j);
        const float qj = (float)get(y * W + x) - off[y];
        uint r = kNoRes;
        float4 sm = 0;
        if (nu && nd)
        {
            const float iu = 1.0 / nu, idn = 1.0 / nd, ib = 1.0 / (nu + nd);
            const float b = (up + dn) * ib, g = abs(up * iu - dn * idn);
            if (b < dark)
            {
                if (mode == 0)
                {
                    sm = float4(g, b - black, qj - b, 1);
                    InterlockedAdd(hist[GAP0 + min((uint)(g * 64.0), GAPN - 1)], 1);
                }
                else if (g < limit)
                {
                    const uint li = clamp((int)(b - black), 0, (int)levels - 1);
                    if (abs(qj - b) < 2.5 * state[SIG0 + li]) r = pack(qj - b, li);   // guard 1: else scene detail
                }
            }
        }
        if (mode == 0) smp[y * cols + id.x] = sm;
        else res[y * W + x] = r;
        // Slide: up gains row j and loses j - K, dn loses j + 1 and gains j + 1 + K
        up += qj;
        if (j >= (uint)K) { uint yo = par + 2 * (j - K); up -= (float)get(yo * W + x) - off[yo]; }
        if (j + 1 < J) { uint yo = par + 2 * (j + 1); dn -= (float)get(yo * W + x) - off[yo]; }
        if (j + 1 + K < J) { uint yn = par + 2 * (j + 1 + K); dn += (float)get(yn * W + x) - off[yn]; }
    }
}

[numthreads(1, 1, 1)]
void median_main(uint3 id : SV_DispatchThreadID)
{
    uint total = 0;
    for (uint i = 0; i < GAPN; ++i) total += hist[GAP0 + i];
    if (total < 256) { state[0] = 0; state[1] = 1; return; }   // (almost) no dark area: the lines can't show
    const uint m = total / 2;
    uint cum = 0, b = 0;
    for (b = 0; b < GAPN - 1; ++b) { cum += hist[GAP0 + b]; if (cum > m) break; }
    state[0] = 2.5 * 1.4826 * (b / 64.0);
}

bool sample_ok(float4 s) { return s.w > 0 && s.x < state[0]; }

[numthreads(64, 1, 1)]
void levels_main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= nsamp) return;
    const float4 s = smp[id.x];
    if (sample_ok(s)) InterlockedAdd(hist[LEV0 + level_bin(s.y)], 1);
}

groupshared uint gs_scan[1024];
groupshared uint gs_first[8], gs_last[8];
groupshared float gs_val[3];
groupshared float2 gs_f[1024];

// Exclusive prefix sum of v over the group's 1024 threads; total gets the sum
uint scan1024(uint t, uint v, out uint total)
{
    gs_scan[t] = v;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 1; s < 1024; s <<= 1)
    {
        const uint a = t >= s ? gs_scan[t - s] : 0;
        GroupMemoryBarrierWithGroupSync();
        gs_scan[t] += a;
        GroupMemoryBarrierWithGroupSync();
    }
    total = gs_scan[1023];
    const uint r = gs_scan[t] - v;
    GroupMemoryBarrierWithGroupSync();
    return r;
}

// 8 bands of (nearly) equal count from the level histogram, each bin going whole to the band its
// first sample falls in, and their centers. One group, 8 bins per thread.
[numthreads(1024, 1, 1)]
void bands_main(uint t : SV_GroupIndex)
{
    uint c[8], mine = 0, n;
    [unroll] for (uint i = 0; i < 8; ++i) { c[i] = hist[LEV0 + t * 8 + i]; mine += c[i]; }
    if (t < 8) { gs_first[t] = 0xFFFFFFFF; gs_last[t] = 0; }
    uint cum = scan1024(t, mine, n);
    [unroll] for (uint i2 = 0; i2 < 8; ++i2)
    {
        if (c[i2])
        {
            uint band = 7;
            while (band > 0 && n * band / 8 > cum) --band;
            const uint b = t * 8 + i2;
            hist[BOL0 + b] = band;
            InterlockedMin(gs_first[band], b);
            InterlockedMax(gs_last[band], b);
        }
        cum += c[i2];
    }
    GroupMemoryBarrierWithGroupSync();
    if (t < 8) state[2 + t] = gs_first[t] == 0xFFFFFFFF ? kNone : (gs_first[t] + gs_last[t]) / 32.0 - 128.0;
    if (t == 0 && n < 256) state[1] = 1;   // (almost) nothing passed the edge limit
}

[numthreads(64, 1, 1)]
void bandres_main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= nsamp) return;
    const float4 s = smp[id.x];
    if (sample_ok(s)) InterlockedAdd(hist[RES0 + hist[BOL0 + level_bin(s.y)] * RESN + res_bin(s.z)], 1);
}

// BandNoise, one group per band, 4 residual bins per thread: the 16th and 84th percentiles and the
// median from the running count, then the standard deviation within 4 widths of the median
[numthreads(1024, 1, 1)]
void sigma_main(uint3 gid : SV_GroupID, uint t : SV_GroupIndex)
{
    const uint k = gid.x, base = RES0 + k * RESN + t * 4;
    uint c[4], mine = 0, n;
    [unroll] for (uint i = 0; i < 4; ++i) { c[i] = hist[base + i]; mine += c[i]; }
    const uint cum = scan1024(t, mine, n);
    const uint pos[3] = {n * 16 / 100, n * 84 / 100, n / 2};
    [unroll] for (uint q = 0; q < 3; ++q)
        if (pos[q] >= cum && pos[q] < cum + mine)
        {
            uint run = cum, b = 0;
            for (b = 0; b < 3; ++b) { run += c[b]; if (run > pos[q]) break; }
            gs_val[q] = (t * 4 + b) / 16.0 - 128.0;
        }
    GroupMemoryBarrierWithGroupSync();
    const float q16 = gs_val[0], q84 = gs_val[1], med = gs_val[2], lim = 4.0 * max((q84 - q16) / 2, 1e-3);
    float2 a = 0;   // sum of squares, count
    [unroll] for (uint i2 = 0; i2 < 4; ++i2)
    {
        const float d = (t * 4 + i2) / 16.0 - 128.0 - med;
        if (c[i2] && abs(d) < lim) a += float2(c[i2] * d * d, c[i2]);
    }
    gs_f[t] = a;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 512; s > 0; s >>= 1)
    {
        if (t < s) gs_f[t] += gs_f[t + s];
        GroupMemoryBarrierWithGroupSync();
    }
    if (t == 0) state[10 + k] = n == 0 ? kNone : max(gs_f[0].y > 1 ? sqrt(gs_f[0].x / gs_f[0].y) : lim / 4, 1e-3);
}

groupshared float gs_cen[8], gs_sig[8];

// The noise table by level, interpolated between the band centers as the CPU does
[numthreads(64, 1, 1)]
void table_main(uint t : SV_GroupIndex)
{
    if (t < 8) { gs_sig[t] = state[10 + t]; gs_cen[t] = state[2 + t]; }
    GroupMemoryBarrierWithGroupSync();
    if (t == 0)   // a band that got no level bin (one level holding more than an eighth): its neighbor's values
    {
        for (uint i = 1; i < 8; ++i) if (gs_sig[i] == kNone) { gs_sig[i] = gs_sig[i - 1]; gs_cen[i] = gs_cen[i - 1]; }
        for (int i2 = 6; i2 >= 0; --i2) if (gs_sig[i2] == kNone) { gs_sig[i2] = gs_sig[i2 + 1]; gs_cen[i2] = gs_cen[i2 + 1]; }
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint l = t; l < levels; l += 64)
    {
        uint i = 0;
        while (i < 7 && gs_cen[i + 1] < (float)l) ++i;
        const float tt = i < 7 && gs_cen[i + 1] > gs_cen[i] ? clamp((l - gs_cen[i]) / (gs_cen[i + 1] - gs_cen[i]), 0.0, 1.0) : 0.0;
        state[SIG0 + l] = l <= gs_cen[0] ? gs_sig[0] : l >= gs_cen[7] ? gs_sig[7] : gs_sig[i] + tt * (gs_sig[i + 1] - gs_sig[i]);
    }
}

groupshared float gs_q[256][3 * SEGS];

// One group per row: noise-weighted mean per quarter, the row estimate, guard 2
[numthreads(256, 1, 1)]
void rows_main(uint3 gid : SV_GroupID, uint t : SV_GroupIndex)
{
    const uint y = gid.x, base = y * W;
    float sw[SEGS] = {0, 0, 0, 0}, swr[SEGS] = {0, 0, 0, 0}, sn[SEGS] = {0, 0, 0, 0};
    for (uint x = t; x < W; x += 256)
    {
        const uint v = res[base + x];
        if (v == kNoRes) continue;
        const float s = state[SIG0 + (v & 511)], w = 1.0 / (s * s), r = unpack_res(v);
        const uint k = x * SEGS / W;
        sw[k] += w; swr[k] += w * r; sn[k] += 1;
    }
    [unroll] for (uint k = 0; k < SEGS; ++k) { gs_q[t][k] = sw[k]; gs_q[t][SEGS + k] = swr[k]; gs_q[t][2 * SEGS + k] = sn[k]; }
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 128; s > 0; s >>= 1)
    {
        if (t < s) { [unroll] for (uint i = 0; i < 3 * SEGS; ++i) gs_q[t][i] += gs_q[t + s][i]; }
        GroupMemoryBarrierWithGroupSync();
    }
    if (t == 0)
    {
        float tw = 0, twr = 0, n = 0;
        [unroll] for (uint k2 = 0; k2 < SEGS; ++k2) { tw += gs_q[0][k2]; twr += gs_q[0][SEGS + k2]; n += gs_q[0][2 * SEGS + k2]; }
        float4 r = 0;
        if (n >= 32)
        {
            const float e = twr / tw;
            float chi = 0, segs = 0;
            [unroll] for (uint k3 = 0; k3 < SEGS; ++k3)
                if (gs_q[0][2 * SEGS + k3] >= 16) { const float d = gs_q[0][SEGS + k3] / gs_q[0][k3] - e; chi += d * d * gs_q[0][k3]; segs += 1; }
            if (segs < 2 || chi <= 3.0 * (segs - 1) + 6.0)   // guard 2: same offset across the row
                r = float4(e, 1.0 / tw * (1.0 + 1.0 / (2 * K)), n, 0);
        }
        rowst[y] = r;
    }
}

groupshared float gs_srt[4096];
groupshared float2 gs_red[1024];
groupshared uint gs_n;

void sort4096(uint t)
{
    [loop] for (uint k = 2; k <= 4096; k <<= 1)
        [loop] for (uint j = k >> 1; j > 0; j >>= 1)
        {
            [unroll] for (uint h = 0; h < 2; ++h)
            {
                const uint p = t + 1024 * h, i = (p / j) * 2 * j + (p % j), l = i + j;
                const float a = gs_srt[i], b = gs_srt[l];
                if ((a > b) == ((i & k) == 0)) { gs_srt[i] = b; gs_srt[l] = a; }
            }
            GroupMemoryBarrierWithGroupSync();
        }
}

// Collects component c (0 estimate, 1 variance) of the well-measured rows into gs_srt, sorted; returns how many
uint gather_sorted(uint t, uint c)
{
    [unroll] for (uint h = 0; h < 4; ++h) gs_srt[t + 1024 * h] = kNone;
    if (t == 0) gs_n = 0;
    GroupMemoryBarrierWithGroupSync();
    for (uint y = t; y < H; y += 1024)
    {
        const float4 r = rowst[y];
        if (r.z >= 1000) { uint i; InterlockedAdd(gs_n, 1, i); gs_srt[i] = c ? r.y : r.x; }
    }
    GroupMemoryBarrierWithGroupSync();
    const uint n = gs_n;
    sort4096(t);
    return n;
}

float2 reduce(uint t, float2 v)
{
    gs_red[t] = v;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 512; s > 0; s >>= 1)
    {
        if (t < s) gs_red[t] += gs_red[t + s];
        GroupMemoryBarrierWithGroupSync();
    }
    const float2 r = gs_red[0];
    GroupMemoryBarrierWithGroupSync();
    return r;
}

// One group: frame row variance from the median and spread of well-measured rows, then a shrunk,
// capped, zero-mean correction
[numthreads(1024, 1, 1)]
void solve_main(uint t : SV_GroupIndex)
{
    const bool stop = state[1] != 0;
    const uint n = gather_sorted(t, 1);
    const float medvar = gs_srt[n / 2];
    GroupMemoryBarrierWithGroupSync();
    gather_sorted(t, 0);
    const float med = gs_srt[n / 2];
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint h = 0; h < 4; ++h) { const uint i = t + 1024 * h; if (i < n) gs_srt[i] = abs(gs_srt[i] - med); }
    GroupMemoryBarrierWithGroupSync();
    sort4096(t);
    const float spread = 1.4826 * gs_srt[n / 2];
    const float rowvar = max(0.0, spread * spread - medvar), cap = 3.5 * sqrt(rowvar);
    float2 a = 0;   // sum of corrections, rows corrected
    for (uint y = t; y < H; y += 1024)
    {
        const float4 r = rowst[y];
        if (r.z <= 0) continue;
        const float d = r.x * rowvar / (rowvar + r.y);
        if (abs(d) <= cap) a += float2(d, 1);   // guard 3: bigger than row noise gets
    }
    const float2 tot = reduce(t, a);
    const float amean = tot.y > 0 ? tot.x / tot.y : 0;
    if (stop || n <= 20)
    {
        if (t == 0) state[1] = 1;   // as the CPU's break: the offsets stay as they are
        return;
    }
    for (uint y2 = t; y2 < H; y2 += 1024)
    {
        const float4 r = rowst[y2];
        if (r.z <= 0) continue;
        const float d = r.x * rowvar / (rowvar + r.y);
        if (abs(d) <= cap && d != 0) off[y2] += d - amean;
    }
}

)HLSL"   // two literals: MSVC caps one at 16 KB
R"HLSL(// 64-bit unsigned math on (low, high) pairs, for splitmix64
uint2 mul32(uint a, uint b)   // the full 64-bit product
{
    const uint a0 = a & 0xFFFF, a1 = a >> 16, b0 = b & 0xFFFF, b1 = b >> 16;
    const uint p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    const uint mid = (p00 >> 16) + (p01 & 0xFFFF) + (p10 & 0xFFFF);
    return uint2((p00 & 0xFFFF) | (mid << 16), p11 + (p01 >> 16) + (p10 >> 16) + (mid >> 16));
}
uint2 mul64(uint2 a, uint2 b) { uint2 p = mul32(a.x, b.x); p.y += a.x * b.y + a.y * b.x; return p; }
uint2 add64(uint2 a, uint2 b) { const uint lo = a.x + b.x; return uint2(lo, a.y + b.y + (lo < a.x ? 1 : 0)); }
uint2 xorshr(uint2 z, uint s) { return uint2(z.x ^ ((z.x >> s) | (z.y << (32 - s))), z.y ^ (z.y >> s)); }   // z ^ (z >> s), 0 < s < 32

// rownoise_detail::Dither: uniform [0, 1) from the frame seed and the photosite index
float dither(uint i)
{
    uint2 z = add64(add64(mul64(uint2(seed_lo, seed_hi), uint2(0x7F4A7C15u, 0x9E3779B9u)), uint2(i, 0)), uint2(0xD9B4E019u, 0x632BE59Bu));
    z = mul64(xorshr(z, 30), uint2(0x1CE4E5B9u, 0xBF58476Du));
    z = mul64(xorshr(z, 27), uint2(0x133111EBu, 0x94D049BBu));
    z = xorshr(z, 31);
    return (float)(z.y >> 8) * (1.0 / 16777216.0);
}

uint fix(uint v, float o, uint i)
{
    if (v >= (uint)clip) return v;   // clipped photosites keep their value
    const float r = floor((float)v - o + dither(i));
    return (uint)min(max(r, 0.0), clip - 1);
}

// keep12: dithered at 12 bits, the clip codes back to 4094/4095
uint fix12(uint v, float o, uint i)
{
    if (v >= (uint)clip) return v - 12288;
    const float r = floor((v - o) * 0.25 + dither(i));
    return (uint)min(max(r, 0.0), 4093.0);
}

[numthreads(64, 1, 1)]
void apply_main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= words) return;
    const uint i = id.x * 2, y = i / W;
    const float o = off[y];
    const uint w = cfa[id.x];
    if (demote) cfa[id.x] = fix12(w & 0xFFFF, o, i) | (fix12(w >> 16, o, i + 1) << 16);   // every row: back to 12 bits
    else if (o != 0) cfa[id.x] = fix(w & 0xFFFF, o, i) | (fix(w >> 16, o, i + 1) << 16);
}
)HLSL";

    struct Params { uint32_t W, H, mode, words, seed_lo, seed_hi, demote, cols; float dark, clip, black, pad0; uint32_t levels, nsamp, pad1, pad2; };
    static const UINT kHistWords = 20480 + 8 * 4096, kStateWords = 32 + 512;

    // The compiled kernels, once per GPU
    struct Kernels
    {
        ComPtr<ID3D11ComputeShader> promote, base, median, levels, bands, bandres, sigma, table, rows, solve, apply;
        std::string error;

        static Kernels* Get(gpu_lossy::Device& g)
        {
            static std::mutex m;
            static std::map<gpu_lossy::Device*, std::unique_ptr<Kernels>> made;
            std::lock_guard<std::mutex> l(m);
            auto& k = made[&g];
            if (!k)
            {
                k = std::make_unique<Kernels>();
                // Each kernel on its own thread (about a second in a row), without the device lock: ID3D11Device is free-threaded
                std::pair<const char*, ComPtr<ID3D11ComputeShader>*> list[] = {
                    {"promote_main", &k->promote}, {"base_main", &k->base}, {"median_main", &k->median}, {"levels_main", &k->levels},
                    {"bands_main", &k->bands}, {"bandres_main", &k->bandres}, {"sigma_main", &k->sigma}, {"table_main", &k->table},
                    {"rows_main", &k->rows}, {"solve_main", &k->solve}, {"apply_main", &k->apply}};
                std::string errors[sizeof list / sizeof list[0]];
                std::vector<std::thread> ts;
                for (size_t i = 0; i < sizeof list / sizeof list[0]; ++i)
                    ts.emplace_back([&, i] {
                        ComPtr<ID3DBlob> code, errs;
                        if (FAILED(D3DCompile(kShader, sizeof kShader - 1, "gpu_rownoise.hlsl", nullptr, nullptr, list[i].first, "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errs)))
                            errors[i] = std::string("row noise shader: ") + (errs ? (const char*)errs->GetBufferPointer() : list[i].first);
                        else if (FAILED(g.dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, list[i].second->GetAddressOf())))
                            errors[i] = "CreateComputeShader failed";
                    });
                for (auto& t : ts) t.join();
                for (auto& e : errors) if (k->error.empty()) k->error = e;
            }
            return k->error.empty() ? k.get() : nullptr;
        }
    };

    // GPU buffers for one frame at a time (about 80 MB for UHD)
    class Remover
    {
        gpu_lossy::Device& g;
        Kernels& k;
        ComPtr<ID3D11Buffer> params, frame, stage, res, off, rowst, hist, state, smp;
        ComPtr<ID3D11UnorderedAccessView> frame_uav, res_uav, off_uav, rowst_uav, hist_uav, state_uav, smp_uav;
        uint32_t W = 0, H = 0;
        HANDLE ev;

        bool ensure(uint32_t w, uint32_t h)
        {
            if (w == W && h == H) return true;
            W = H = 0;
            ID3D11Device* dev = g.dev.Get();
            const UINT uav = D3D11_BIND_UNORDERED_ACCESS;
            const UINT words = w * h / 2, nsamp = h * ((w + 15) / 16);
            if (!(make_buffer(dev, sizeof(Params), D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DEFAULT, 0, 0, nullptr, params) &&
                  make_buffer(dev, words * 4, uav, D3D11_USAGE_DEFAULT, 0, 4, nullptr, frame) && make_uav(dev, frame.Get(), frame_uav) &&
                  make_buffer(dev, words * 4, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0, nullptr, stage) &&
                  make_buffer(dev, w * h * 4, uav, D3D11_USAGE_DEFAULT, 0, 4, nullptr, res) && make_uav(dev, res.Get(), res_uav) &&
                  make_buffer(dev, h * 4, uav, D3D11_USAGE_DEFAULT, 0, 4, nullptr, off) && make_uav(dev, off.Get(), off_uav) &&
                  make_buffer(dev, h * 16, uav, D3D11_USAGE_DEFAULT, 0, 16, nullptr, rowst) && make_uav(dev, rowst.Get(), rowst_uav) &&
                  make_buffer(dev, kHistWords * 4, uav, D3D11_USAGE_DEFAULT, 0, 4, nullptr, hist) && make_uav(dev, hist.Get(), hist_uav) &&
                  make_buffer(dev, kStateWords * 4, uav, D3D11_USAGE_DEFAULT, 0, 4, nullptr, state) && make_uav(dev, state.Get(), state_uav) &&
                  make_buffer(dev, nsamp * 16, uav, D3D11_USAGE_DEFAULT, 0, 16, nullptr, smp) && make_uav(dev, smp.Get(), smp_uav))) return false;
            W = w; H = h;
            return true;
        }

    public:
        Remover(gpu_lossy::Device& d, Kernels& kk) : g(d), k(kk), ev(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}
        ~Remover() { CloseHandle(ev); }

        // RemoveRowNoise on the GPU. False if the GPU failed or the frame is too tall: cfa and f are then unchanged.
        bool Run(ZrawFrame& f, uint16_t* cfa, uint64_t seed, bool keep12)
        {
            if (f.bits() != 12 && f.bits() != 14) return true;
            const uint32_t w = f.width, h = f.height, words = w * h / 2, cols = (w + 15) / 16;
            if (h > 4096) return false;
            const bool promote = f.bits() == 12;
            float black = (f.black[0] + f.black[1] + f.black[2] + f.black[3]) / 4.0f;
            if (promote) black *= 4;   // as PromoteTo14 leaves it
            const int clip = (1 << 14) - 2;
            const float dark = black + (clip - black) / 64.0f;
            Params p = {w, h, 0, words, (uint32_t)seed, (uint32_t)(seed >> 32), promote && keep12 ? 1u : 0u, cols,
                        dark, (float)clip, black, 0, (uint32_t)(int)(dark - black) + 2, h * cols, 0, 0};
            ID3D11DeviceContext* c = g.ctx.Get();
            D3D11_MAPPED_SUBRESOURCE m;
            {
                std::lock_guard<std::mutex> l(g.lock);
                if (!ensure(w, h)) return false;
                if (FAILED(c->Map(stage.Get(), 0, D3D11_MAP_WRITE, 0, &m))) return false;   // this Remover's: idle since its last frame
            }
            memcpy(m.pData, cfa, (size_t)w * h * 2);   // outside the lock
            {
                std::lock_guard<std::mutex> l(g.lock);
                c->Unmap(stage.Get(), 0);
                c->CopyResource(frame.Get(), stage.Get());
                UINT zero[4] = {0, 0, 0, 0};
                c->ClearUnorderedAccessViewUint(off_uav.Get(), zero);
                c->ClearUnorderedAccessViewUint(hist_uav.Get(), zero);
                c->ClearUnorderedAccessViewUint(state_uav.Get(), zero);
                ID3D11UnorderedAccessView* uavs[7] = {frame_uav.Get(), res_uav.Get(), off_uav.Get(), rowst_uav.Get(), hist_uav.Get(), state_uav.Get(), smp_uav.Get()};
                c->CSSetUnorderedAccessViews(0, 7, uavs, nullptr);
                c->CSSetConstantBuffers(0, 1, params.GetAddressOf());
                c->UpdateSubresource(params.Get(), 0, nullptr, &p, 0, 0);
                const UINT runs = ((h + 1) / 2 + 31) / 32, sgroups = (h * cols + 63) / 64;
                auto run = [&](ID3D11ComputeShader* cs, UINT x, UINT y, UINT z) { c->CSSetShader(cs, nullptr, 0); c->Dispatch(x, y, z); };
                if (promote) run(k.promote.Get(), (words + 63) / 64, 1, 1);
                // Sweep 0: samples, the gap limit and the noise table
                run(k.base.Get(), (cols + 63) / 64, runs, 2);
                run(k.median.Get(), 1, 1, 1);
                run(k.levels.Get(), sgroups, 1, 1);
                run(k.bands.Get(), 1, 1, 1);
                run(k.bandres.Get(), sgroups, 1, 1);
                run(k.sigma.Get(), 8, 1, 1);
                run(k.table.Get(), 1, 1, 1);
                p.mode = 1;
                c->UpdateSubresource(params.Get(), 0, nullptr, &p, 0, 0);
                for (int pass = 0; pass < 2; ++pass)
                {
                    run(k.base.Get(), (w + 63) / 64, runs, 2);
                    run(k.rows.Get(), h, 1, 1);
                    run(k.solve.Get(), 1, 1, 1);
                }
                run(k.apply.Get(), (words + 63) / 64, 1, 1);
                ID3D11UnorderedAccessView* none[7] = {};
                c->CSSetUnorderedAccessViews(0, 7, none, nullptr);   // the other GPU code binds its own buffers
                c->CopyResource(stage.Get(), frame.Get());
                uint64_t v = ++g.fence_value;
                g.ctx4->Signal(g.fence.Get(), v);
                g.fence->SetEventOnCompletion(v, ev);
                c->Flush();
            }
            WaitForSingleObject(ev, INFINITE);
            {
                std::lock_guard<std::mutex> l(g.lock);
                if (FAILED(c->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
            }
            memcpy(cfa, m.pData, (size_t)w * h * 2);
            {
                std::lock_guard<std::mutex> l(g.lock);
                c->Unmap(stage.Get(), 0);
            }
            if (promote && !keep12)
            {
                for (auto& b : f.black) b = (uint16_t)(b * 4);
                f.bitdepth_code = 3;   // 8 + 2 x 3 = 14 bits
            }
            return true;
        }
    };

    // Compiles the kernels in the background, so the workers' first frames don't all wait for it
    inline void Prepare(gpu_lossy::Device& d) { std::thread([&d] { Kernels::Get(d); }).detach(); }

    // RemoveRowNoise(f, cfa, seed, keep12) on GPU `d`, through a pool of up to kPool Removers shared by all
    // threads (each holds one for a few milliseconds). False if the GPU can't do it: the caller then
    // runs the CPU version, and cfa and f are unchanged.
    inline bool Remove(gpu_lossy::Device& d, ZrawFrame& f, uint16_t* cfa, uint64_t seed, bool keep12)
    {
        static const size_t kPool = 4;
        struct Pool { std::vector<std::unique_ptr<Remover>> all; std::vector<Remover*> free; size_t cap = kPool; std::condition_variable cv; };
        static std::mutex m;
        static std::map<gpu_lossy::Device*, Pool> pools;
        if (f.height > 4096) return false;   // taller than the GPU's sort
        Kernels* k = Kernels::Get(d);
        if (!k) return false;
        Remover* r = nullptr;
        {
            std::unique_lock<std::mutex> l(m);
            Pool& p = pools[&d];
            if (p.free.empty() && p.all.size() < p.cap) { p.all.push_back(std::make_unique<Remover>(d, *k)); r = p.all.back().get(); }
            else
            {
                if (p.all.empty()) return false;
                p.cv.wait(l, [&] { return !p.free.empty(); });
                r = p.free.back();
                p.free.pop_back();
            }
        }
        const bool ok = r->Run(f, cfa, seed, keep12);
        {
            std::lock_guard<std::mutex> l(m);
            Pool& p = pools[&d];
            if (!ok && p.all.size() > 1)
            {
                // Most likely out of GPU memory: drop this one and stop growing the pool
                for (size_t i = 0; i < p.all.size(); ++i) if (p.all[i].get() == r) { p.all.erase(p.all.begin() + i); break; }
                p.cap = p.all.size();
            }
            else p.free.push_back(r);
            p.cv.notify_one();
        }
        return ok;
    }
}
