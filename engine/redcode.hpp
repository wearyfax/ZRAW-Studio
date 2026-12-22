// REDCODE RAW of the DCT generation in .R3D files: what the Z CAM REDCODE recorder writes, and RED's own KOMODO-type
// clips. (Older RED cameras use wavelets; DecodeRedFrame refuses those.) The same decoder as the ZCAM project's
// hi3559-dsp/redcode/tools/rc_dec.py and rc_cmp.py, where the format is described (RESEARCH.md).
//
// The file is a clip header, then records on a 4096-byte grid: u32 size, then "RDI\1" (a frame), "RDA\1" (sound) or
// "RDX" (motion). A frame record is 4096 bytes of tags, then the picture: 16 bytes, a 600-byte header with the
// quantiser and Huffman tables, then slices of 128 x 16 photosites of each of G1, G2, R and B.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include "ticoraw.hpp"   // Bits, SetFileColor

namespace redcode_detail
{
    using ticoraw_detail::be;
    using ticoraw_detail::fail;
    using ticoraw_detail::Bits;

    // Scan index of each coefficient of a 16x16 block, row by row
    const uint8_t kZigzag[256] = {
        0,1,5,6,14,15,27,28,44,45,65,66,90,91,119,120,2,4,7,13,16,26,29,43,46,64,67,89,92,118,121,150,
        3,8,12,17,25,30,42,47,63,68,88,93,117,122,149,151,9,11,18,24,31,41,48,62,69,87,94,116,123,148,152,177,
        10,19,23,32,40,49,61,70,86,95,115,124,147,153,176,178,20,22,33,39,50,60,71,85,96,114,125,146,154,175,179,200,
        21,34,38,51,59,72,84,97,113,126,145,155,174,180,199,201,35,37,52,58,73,83,98,112,127,144,156,173,181,198,202,219,
        36,53,57,74,82,99,111,128,143,157,172,182,197,203,218,220,54,56,75,81,100,110,129,142,158,171,183,196,204,217,221,234,
        55,76,80,101,109,130,141,159,170,184,195,205,216,222,233,235,77,79,102,108,131,140,160,169,185,194,206,215,223,232,236,245,
        78,103,107,132,139,161,168,186,193,207,214,224,231,237,244,246,104,106,133,138,162,167,187,192,208,213,225,230,238,243,247,252,
        105,134,137,163,166,188,191,209,212,226,229,239,242,248,251,253,135,136,164,165,189,190,210,211,227,228,240,241,249,250,254,255};

    struct Range { int low, k; };   // k: Golomb-Rice suffix bits, -1 for a single value, -2 - k for Exp-Golomb of order k
    const Range kDc[7] = {{0, 2}, {16, 2}, {32, 3}, {64, 4}, {128, 5}, {256, 6}, {512, -9}};
    const Range kAc[9] = {{0, -1}, {1, -1}, {2, -1}, {3, -1}, {4, 0}, {8, 1}, {16, 2}, {32, 3}, {64, -6}};

    // Prefix codes of up to 12 bits, looked up by the next 12 bits: length << 8 | symbol, 0 where there is no code
    struct Codes
    {
        std::vector<uint16_t> t = std::vector<uint16_t>(4096, 0);
        void add(const uint8_t* p, int n, int base)   // n entries of 4-bit length + 12-bit code
        {
            for (int i = 0; i < n; ++i)
            {
                const uint32_t e = be(p + 2 * i, 2), len = e >> 12, code = e & 0xFFF;
                if (!len) continue;
                if (len > 12 || code >> len) fail("bad Huffman table");
                for (uint32_t k = code << (12 - len), end = k + (1u << (12 - len)); k < end; ++k) t[k] = (uint16_t)(len << 8 | (base + i));
            }
        }
        int get(Bits& r) const
        {
            const uint16_t e = t[r.peek() >> 52];
            if (!e) fail("bad Huffman code");
            r.get(e >> 8);
            return e & 255;
        }
    };

    inline int value(Bits& r, const Range& g)
    {
        if (g.k == -1) return g.low;
        int q = 0;
        while (!r.get(1)) if (++q > 16) fail("bad Golomb code");
        if (g.k >= 0) return g.low + (q << g.k) + (g.k ? (int)r.get(g.k) : 0);
        const int n = q - 2 - g.k;   // q + order
        return g.low + (1 << n) - (1 << (-2 - g.k)) + (int)r.get(n);
    }

    // The tagged value (u16 length, u16 tag, value) in a record's tag block, or null
    inline const uint8_t* tag(const uint8_t* rec, uint32_t head)
    {
        for (int i = 64; i + 8 <= 4096; ++i) if (be(rec + i, 4) == head) return rec + i + 4;
        return nullptr;
    }
}

// Offset and size of the first frame record at or after `from` (0: the first frame), reading with read(offset, buf, n)
template <class Read>
inline bool FindRedFrame(Read read, uint64_t file_size, uint64_t from, uint64_t& off, uint32_t& size)
{
    using redcode_detail::be;
    uint8_t h[8];
    bool found = false;
    for (uint64_t pos = 4096; pos + 8192 <= file_size;)   // ponytail: walks the records from the start, a short read each
    {
        if (!read(pos, h, 8)) return found;
        const uint32_t n = be(h, 4);
        if (n < 8 || memcmp(h + 4, "RD", 2) || n > file_size - pos) return found;   // the last good frame of a truncated clip
        if (!memcmp(h + 4, "RDI\1", 4) && n > 8192) { off = pos; size = n; found = true; if (pos >= from) return true; }
        pos += ((uint64_t)n + 4095) & ~4095ull;
    }
    return found;
}

// Decodes one frame record to a linear 16-bit GRBG mosaic. rec needs 8 readable bytes past n.
inline bool DecodeRedFrame(const uint8_t* rec, size_t n, ZrawFrame& f, std::vector<uint16_t>& cfa, std::string& err)
{
    using namespace redcode_detail;
    try
    {
        const size_t H = 4104;   // the picture header; its fields are counted from here
        if (n < H + 600 || memcmp(rec + 4, "RDI\1", 4)) fail("not an R3D frame");
        const uint8_t* s = rec + H;
        const int w = be(s + 10, 2), h = be(s + 12, 2), slices = be(s + 16, 2), across = (w + 127) / 128;
        if (s[8] != 1 || s[14] != 8 || s[15] || w < 64 || h < 64 || w > 8192 || h > 8192 || slices != across * ((h + 15) / 16)) fail("not DCT REDCODE");
        if ((uint64_t)slices * 9 > n - H - 600) fail("R3D frame too short");
        Codes dc, ac, run;
        dc.add(s + 532, 7, 0);
        ac.add(s + 546, 9, 0);
        ac.add(s + 564, 9, 16);   // a value from this table is followed by a run code
        run.add(s + 582, 9, 0);
        uint8_t pos[256];
        for (int i = 0; i < 256; ++i) pos[kZigzag[i]] = (uint8_t)i;
        float C[16][16];
        for (int k = 0; k < 16; ++k) for (int x = 0; x < 16; ++x) C[k][x] = (float)(sqrt((k ? 2 : 1) / 16.0) * cos(3.14159265358979 * (2 * x + 1) * k / 32));

        // Planes in stream order: G1, G2 less its G1 neighbours, R and B as half their difference from G2; all around 0
        const int pw = across * 128, ph = (h + 15) / 16 * 16;
        std::vector<float> P[4];
        for (auto& p : P) p.assign((size_t)pw * ph, 0.f);
        size_t at = H + 600;
        for (int si = 0; si < slices; ++si)
        {
            if (at + 9 > n) fail("R3D frame ends early");
            const uint8_t* sh = rec + at;
            at += 9;
            for (int c = 0; c < 4; ++c)
            {
                const uint32_t bits = be(sh + 1 + 2 * c, 2);
                if ((bits + 7) / 8 > n - at) fail("R3D frame ends early");
                Bits r(rec + at, 0);
                r.end = bits;
                at += (bits + 7) / 8;
                const uint8_t* q = s + (c < 2 ? 20 : 276);
                float co[8][256] = {};
                int last[8] = {};   // the last row of each block with a coefficient
                int prev = 0;
                for (int m = 0; m < 8; ++m)
                {
                    const int v = value(r, kDc[dc.get(r)]);
                    prev += v && r.get(1) ? -v : v;
                    co[m][0] = (float)prev * q[0] * sh[0];
                }
                for (int j = 0; j < 2040 && r.pos < r.end;)
                {
                    const int a = ac.get(r);
                    int v = value(r, kAc[a & 15]) + 1;
                    if (r.get(1)) v = -v;
                    if (a & 16) j += value(r, kAc[run.get(r)]) + 1;   // the zeros go before the value
                    if (j >= 2040) fail("too many coefficients");
                    const int p = pos[j / 8 + 1], m = j % 8;
                    co[m][p] = (float)v * q[p] * sh[0];
                    last[m] = std::max(last[m], p >> 4);
                    ++j;
                }
                for (int m = 0; m < 8; ++m)
                {
                    float t[16][16] = {};   // rows transformed
                    for (int k = 0; k <= last[m]; ++k)
                        for (int u = 0; u < 16; ++u)
                            if (const float v = co[m][16 * k + u]) for (int x = 0; x < 16; ++x) t[k][x] += v * C[u][x];
                    float* out = &P[c][(size_t)(si / across) * 16 * pw + (si % across) * 128 + m * 16];
                    for (int y = 0; y < 16; ++y, out += pw)
                        for (int k = 0; k <= last[m]; ++k) for (int x = 0; x < 16; ++x) out[x] += t[k][x] * C[k][y];
                }
            }
        }

        // Undo the prediction, then RED's square law (x = A c^2 - B, measured; tools/red_square.json). The recorder puts
        // sensor white at x = 7089 for its data placement, ISO x 2^exposure, of 800
        const uint8_t *iso = tag(rec, 0x0006403B), *ev = tag(rec, 0x00082047), *kt = tag(rec, 0x0008200D);
        double place = (iso ? be(iso, 2) : 800) * (ev ? pow(2.0, BigFloat(ev)) : 1.0);
        if (!(place >= 50 && place <= 12800)) place = 800;
        const double scale = (65535 - 4096) / (7089 * 800 / place);
        const float A = (float)(0.002169554741561357 * scale), base = (float)(4096 - 35.57755004813222 * scale);
        auto lin = [&](float c) { c += 2048; const float v = c > 0 ? A * c * c + base : base; return (uint16_t)(v < 0 ? 0 : v > 65535 ? 65535 : v); };
        for (int y = 0; y < h; ++y)
        {
            const float *g0 = &P[0][(size_t)y * pw], *g1 = y + 1 < h ? g0 + pw : g0;
            float* g = &P[1][(size_t)y * pw];
            for (int x = 0; x < w; ++x) { const int x1 = x + 1 < w ? x + 1 : x; g[x] += (g0[x] + g0[x1] + g1[x] + g1[x1]) / 4; }
        }
        cfa.resize((size_t)4 * w * h);
        for (int y = 0; y < h; ++y)
        {
            const float *g = &P[1][(size_t)y * pw], *up = y ? g - pw : g, *g0 = &P[0][(size_t)y * pw], *r = &P[2][(size_t)y * pw], *b = &P[3][(size_t)y * pw];
            uint16_t *t = &cfa[(size_t)4 * y * w], *u = t + 2 * w;
            for (int x = 0; x < w; ++x)
            {
                t[2 * x] = lin(g0[x]);
                t[2 * x + 1] = lin(2 * r[x] + (up[x] + g[x]) / 2);
                u[2 * x] = lin(2 * b[x] + (g[x ? x - 1 : 0] + g[x]) / 2);
                u[2 * x + 1] = lin(g[x]);
            }
        }
        f = ZrawFrame();
        f.width = 2 * w; f.height = 2 * h; f.bitdepth_code = 4; f.bayer_mode = 1;
        for (auto& k : f.black) k = 4096;

        // Color block 208b: gains (R, 1, B) and matrices (balanced RGB -> XYZ with white 1, 1, 1) for three illuminants.
        // RED divides the gains by the camera neutral the matrix gives for its white at the clip's temperature
        // (measured, tools/komodo_kelvin.json)
        const double e[3] = {1, 1, 1}, unit[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        if (be(rec + 587, 4) != 0x00B8208B) { SetFileColor(f, 1, 1, unit, e); return true; }
        double gain[3], nr = 0.97713, nb = 0.96488;
        camera_color_detail::M3 m, back;
        for (int i = 0; i < 3; ++i) gain[i] = BigFloat(rec + 591 + 24 + 4 * i);   // the third illuminant's
        for (int i = 0; i < 9; ++i) m[i] = BigFloat(rec + 591 + 36 + 72 + 4 * i);
        static const double K[8] = {2800, 3200, 3600, 4204, 4800, 5600, 6500, 8000},
                            NR[8] = {1.0853, 1.0467, 1.02163, 0.99512, 0.98408, 0.97713, 0.97721, 0.97303},
                            NB[8] = {0.36493, 0.4677, 0.56553, 0.70029, 0.82014, 0.96488, 1.10073, 1.28137};
        const double kelvin = kt ? std::min(8000.0, std::max(2800.0, (double)BigFloat(kt))) : 5600;
        for (int i = 0; i < 7; ++i)
            if (kelvin >= K[i] && kelvin <= K[i + 1])
            {
                const double a = (1 / kelvin - 1 / K[i]) / (1 / K[i + 1] - 1 / K[i]);
                nr = NR[i] + a * (NR[i + 1] - NR[i]); nb = NB[i] + a * (NB[i + 1] - NB[i]);
            }
        if (camera_color_detail::inv(m, back))
        {
            const double cr = back[0] * nr + back[1] + back[2] * nb, cg = back[3] * nr + back[4] + back[5] * nb, cb = back[6] * nr + back[7] + back[8] * nb;
            gain[0] *= cg / cr; gain[2] *= cg / cb;
        }
        SetFileColor(f, gain[0], gain[2], m.data(), e);
        return true;
    }
    catch (const std::exception& e) { err = e.what(); return false; }
}
