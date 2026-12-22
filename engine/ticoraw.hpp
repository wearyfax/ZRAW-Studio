// Nikon N-RAW / R3D NE (.R3D from the ZR and other Z cameras, and the Z CAM recorder's NE clips): a QuickTime-like
// file whose video samples are 'NRAW' boxes, each holding metadata tags and an intoPIX TicoRAW codestream (JPEG XS
// entropy coding and 5/3 wavelets over four Star-Tetrix components, then a transfer curve).
//
// The codestream decoder is ported from ticoraw (https://github.com/lukaj99/ticoraw, Copyright (c) 2026 Luka
// Jovanovic), used under its MIT license: third_party/ticoraw-LICENSE-MIT.txt. Added here: frames whose component
// planes have an odd number of rows (3410 and 2330 line video), which end in a precinct with only its first line.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>
#include "camera_color.hpp"
#include "zraw.hpp"

namespace ticoraw_detail
{
    inline uint32_t be(const uint8_t* p, int n) { uint32_t v = 0; while (n--) v = v << 8 | *p++; return v; }
    [[noreturn]] inline void fail(const char* why) { throw std::runtime_error(why); }

    // MSB-first reader. Every read is checked; peek() needs 8 readable bytes past the end (DecodeNikonFrame's padding).
    struct Bits
    {
        const uint8_t* p; size_t pos = 0, end;
        Bits(const uint8_t* d, size_t bytes) : p(d), end(bytes * 8) {}
        uint64_t peek() const { uint64_t v; memcpy(&v, p + (pos >> 3), 8); return _byteswap_uint64(v) << (pos & 7); }   // >= 57 valid bits
        uint32_t get(int n) { if (pos + n > end) fail("bitstream ends early"); uint32_t v = (uint32_t)(peek() >> (64 - n)); pos += n; return v; }
        int unary()   // ones up to a zero
        {
            for (int n = 0; n <= 64; ++n) if (!get(1)) return n;
            fail("unary code too long");
        }
        void align() { pos = (pos + 7) & ~(size_t)7; }
        void skip(size_t n) { if (n > end - pos) fail("bitstream ends early"); pos += n; }
        // To the end of a sub-packet of n bytes that began at bit `start`
        void finish(size_t start, size_t n) { align(); if (pos - start > n * 8) fail("sub-packet overrun"); skip(n * 8 - (pos - start)); }
    };

    struct Band { int comp, width, lines, row, x, gain, priority; };

    struct Layout
    {
        int w = 0, h = 0;               // component plane: half the frame each way
        int precincts = 0, per_slice = 1, ss = 8, fq = 4, br = 4, max_gcli = 18;
        bool uniform = true, run_mode = false;
        int nlx[4] = {};
        std::vector<Band> bands;        // component-major, the order of a precinct's mode bits
        std::vector<std::vector<std::pair<int, int>>> packets;   // (band, line) per packet: four for each precinct line
        int64_t black = 0, gain = 0, knee = 0;                   // transfer curve
        size_t first_slice = 0;
    };

    inline Layout ParseHeader(const uint8_t* cs, size_t n)
    {
        if (n < 4 || be(cs, 2) != 0xFF10) fail("no TicoRAW codestream");
        const uint8_t *pih = nullptr, *cdt = nullptr, *wgt = nullptr;
        size_t pih_n = 0, cdt_n = 0, wgt_n = 0, pos = 2;
        for (;;)
        {
            if (pos + 4 > n) fail("codestream header ends early");
            const uint32_t marker = be(cs + pos, 2), len = be(cs + pos + 2, 2);
            if (marker == 0xFF20) break;   // the first slice
            if (len < 2 || pos + 2 + len > n) fail("bad marker segment");
            const uint8_t* body = cs + pos + 4;
            if (marker == 0xFF12) { pih = body; pih_n = len - 2; }
            else if (marker == 0xFF13) { cdt = body; cdt_n = len - 2; }
            else if (marker == 0xFF14) { wgt = body; wgt_n = len - 2; }
            pos += 2 + len;
        }
        if (pih_n < 36 || cdt_n < 8 || cdt_n % 4) fail("incomplete codestream header");
        Layout l;
        l.first_slice = pos;
        const uint32_t wf = be(pih + 8, 2), hf = be(pih + 10, 2);
        l.per_slice = std::max<int>(1, be(pih + 14, 2));
        l.ss = pih[18]; l.max_gcli = pih[19]; l.fq = pih[20] >> 4; l.br = pih[20] & 15;
        l.uniform = (pih[23] >> 4 & 3) == 1; l.run_mode = (pih[23] & 3) == 1;
        // The profile every Nikon file uses. The limits on Bw and Fq keep the transforms inside 32 bits.
        if (pih[16] != 4 || pih[17] != 4 || be(pih + 12, 2) || !l.ss || l.max_gcli > 18 || l.fq > 4 || l.br < 1 || l.br > 8 ||
            (pih[21] & 0x7F) != 0x10 || (pih[23] >> 4 & 3) > 1 || (pih[23] >> 2 & 3) != 1 || (pih[23] & 3) > 1) fail("unsupported TicoRAW profile");
        if (wf < 64 || hf < 64 || wf > 16384 || hf > 16384 || (wf | hf) & 1) fail("unsupported frame size");
        if ((uint64_t)n * 16 < (uint64_t)wf * hf) fail("codestream too small for its frame");   // before allocating for it
        const uint8_t* t = pih + 24;
        l.black = (t[3] & 0x0F) << 8 | t[4]; l.gain = (t[7] & 3) << 16 | t[8] << 8 | t[9]; l.knee = t[10] << 8 | t[11];
        l.w = wf / 2; l.h = hf / 2; l.precincts = (l.h + 1) / 2;

        int first[5] = {};
        for (int c = 0; c < 4; ++c)
        {
            const uint8_t* e = cdt + c * (cdt_n / 4);
            const int lx = cdt_n / 4 > 2 ? e[2] >> 4 : pih[22] >> 4, ly = cdt_n / 4 > 2 ? e[2] & 15 : pih[22] & 15;
            if (e[1] != 0x11 || ly > 1 || (!ly && lx) || (ly && !lx) || lx > 5) fail("unsupported TicoRAW decomposition");
            l.nlx[c] = lx;
            first[c] = (int)l.bands.size();
            if (!lx) { l.bands.push_back({c, l.w, 2, 0, 0, 0, 0}); continue; }
            int highs[8], w = l.w, x = 0;
            for (int i = 0; i < lx; ++i) { highs[i] = w / 2; w -= w / 2; }
            l.bands.push_back({c, w, 1, 0, 0, 0, 0});
            x = w;
            for (int i = lx; i-- > 0; x += highs[i]) l.bands.push_back({c, highs[i], 1, 0, x, 0, 0});
            l.bands.push_back({c, l.w - l.w / 2, 1, 1, 0, 0, 0});
            l.bands.push_back({c, l.w / 2, 1, 1, l.w - l.w / 2, 0, 0});
        }
        first[4] = (int)l.bands.size();
        if (wgt_n != 2 * l.bands.size()) fail("WGT doesn't match the bands");
        for (int line = 0; line < 2; ++line)
            for (int c = 0; c < 4; ++c)
            {
                l.packets.emplace_back();
                if (!l.nlx[c]) l.packets.back().push_back({first[c], line});
                else for (int b = first[c]; b < first[c + 1]; ++b) if (l.bands[b].row == line) l.packets.back().push_back({b, 0});
            }
        // WGT lists the bands in the order the packets first use them
        std::vector<char> seen(l.bands.size(), 0);
        for (auto& p : l.packets)
            for (auto& bl : p)
                if (!seen[bl.first]) { seen[bl.first] = 1; l.bands[bl.first].gain = *wgt++; l.bands[bl.first].priority = *wgt++; }
        return l;
    }

    struct BandState { int gtli = 0; std::vector<int> gcli[2]; };

    // One precinct (two rows of every component plane, one at the end of an odd plane) from its body
    inline void DecodePrecinct(const Layout& l, const uint8_t* head, const uint8_t* body, size_t body_n, int p,
                               const std::vector<BandState>* top, std::vector<BandState>& st, std::vector<int32_t> planes[4])
    {
        const int q = head[3], rf = head[4];
        auto mode = [&](int b) { return head[5 + b / 4] >> (6 - 2 * (b & 3)) & 3; };   // bit 1: significance flags, bit 0: vertical prediction
        for (size_t b = 0; b < l.bands.size(); ++b)
            st[b].gtli = std::min(15, std::max(0, q - l.bands[b].gain - (l.bands[b].priority < rf ? 1 : 0)));
        Bits r(body, body_n);
        const size_t packets = 2 * p + 1 < l.h ? 8 : 4;
        for (size_t k = 0; k < packets; ++k)
        {
            const auto& packet = l.packets[k];
            uint64_t hdr = (uint64_t)r.get(28) << 28;   // raw flag, then 20-bit data, 20-bit GCLI and 15-bit sign sizes
            hdr |= r.get(28);
            const bool raw = hdr >> 55 & 1;
            const size_t ldat = hdr >> 35 & 0xFFFFF, lcnt = hdr >> 15 & 0xFFFFF, lsgn = hdr & 0x7FFF;

            std::vector<std::vector<char>> insignificant(packet.size());
            if (!raw)
            {
                for (size_t i = 0; i < packet.size(); ++i)
                    if (mode(packet[i].first) & 2)
                    {
                        insignificant[i].resize(((l.bands[packet[i].first].width + 3) / 4 + l.ss - 1) / l.ss);
                        for (char& s : insignificant[i]) s = (char)r.get(1);
                    }
                r.align();
            }

            size_t start = r.pos;
            for (size_t i = 0; i < packet.size(); ++i)
            {
                const int b = packet[i].first, line = packet[i].second, gw = (l.bands[b].width + 3) / 4, gtli = st[b].gtli;
                std::vector<int>& g = st[b].gcli[line];
                g.resize(gw);
                if (raw) { for (int& v : g) v = r.get(l.br); continue; }
                // Predicted from the line above, which may be the previous precinct's; nothing is above a slice's first line
                const std::vector<int>* ref = !(mode(b) & 1) ? nullptr : line ? &st[b].gcli[0] : top ? &(*top)[b].gcli[l.bands[b].lines - 1] : nullptr;
                const int t = ref ? std::max(gtli, line ? gtli : (*top)[b].gtli) : 0;
                const char* sig = insignificant[i].empty() ? nullptr : insignificant[i].data();
                for (int j = 0; j < gw; ++j)
                {
                    const bool skip = sig && sig[j / l.ss];
                    if (!ref) { g[j] = skip ? gtli : gtli + r.unary(); continue; }
                    const int m = std::max((*ref)[j], t);
                    if (skip) { g[j] = l.run_mode ? gtli : m; continue; }
                    const int x = r.unary(), thr = std::max(0, m - gtli);
                    g[j] = m + (x > 2 * thr ? x - thr : x & 1 ? -(x + 1) / 2 : x / 2);
                }
            }
            r.finish(start, lcnt);

            start = r.pos;
            int leftover[16] = {};   // nonzero coefficients coded past a band's end: they have signs too
            auto row = [&](size_t i) { const Band& bd = l.bands[packet[i].first]; return &planes[bd.comp][(size_t)(2 * p + bd.row + packet[i].second) * l.w + bd.x]; };
            for (size_t i = 0; i < packet.size(); ++i)
            {
                const Band& bd = l.bands[packet[i].first];
                const std::vector<int>& gcli = st[packet[i].first].gcli[packet[i].second];
                const int gtli = st[packet[i].first].gtli;
                int32_t* out = row(i);
                for (size_t g = 0; g < gcli.size(); ++g)
                {
                    const int bp = gcli[g] - gtli;
                    if (bp <= 0) continue;   // the planes start as zeros
                    if (bp > 15 || gcli[g] > l.max_gcli) fail("too many bit planes");
                    int mag[4] = {};
                    for (int i2 = 0; i2 < bp; ++i2)
                    {
                        const uint32_t nib = r.get(4);
                        for (int c = 0; c < 4; ++c) mag[c] = mag[c] << 1 | (nib >> (3 - c) & 1);
                    }
                    for (int c = 0; c < 4; ++c)
                    {
                        int v = mag[c] << gtli;
                        if (v && gtli)
                        {
                            if (l.uniform) { int acc = 0; for (int x = v; x > 0; x >>= bp + 1) acc += x; v = acc; }
                            else v |= 1 << (gtli - 1);
                        }
                        const size_t at = 4 * g + c;
                        if (at < (size_t)bd.width) out[at] = v; else if (v) ++leftover[i];
                    }
                }
            }
            r.finish(start, ldat);

            start = r.pos;
            for (size_t i = 0; i < packet.size(); ++i)
            {
                int32_t* v = row(i);
                for (int x = 0, w = l.bands[packet[i].first].width; x < w; ++x)
                    if (v[x]) v[x] = (r.get(1) ? -v[x] : v[x]) * (1 << l.fq);
                r.skip(leftover[i]);
            }
            r.finish(start, lsgn);
        }
    }

    // Inverse 5/3 along a row laid out as [L_n, H_n, ..., H_1]
    inline void SynthesizeRow(int32_t* row, int w, int levels, std::vector<int32_t>& tmp)
    {
        int widths[8] = {w};
        for (int i = 0; i < levels; ++i) widths[i + 1] = widths[i] - widths[i] / 2;
        tmp.resize(w);
        for (int i = levels; i-- > 0;)
        {
            const int n = widths[i], nl = widths[i + 1], nh = n - nl;
            const int32_t *lo = row, *hi = row + nl;
            for (int k = 0; k < nl; ++k) tmp[2 * k] = lo[k] - ((hi[std::max(k - 1, 0)] + hi[std::min(k, nh - 1)] + 2) >> 2);
            for (int k = 0; k < nh; ++k) tmp[2 * k + 1] = hi[k] + ((tmp[2 * k] + tmp[2 * k + 2 < n ? 2 * k + 2 : 2 * k]) >> 1);
            memcpy(row, tmp.data(), n * sizeof(int32_t));
        }
    }

    // Inverse 5/3 down the columns, in place: even rows hold the low lines, odd rows the high ones
    inline void SynthesizeColumns(std::vector<int32_t>& v, int w, int h)
    {
        const int last = (h / 2) * 2 - 1;   // last high row
        for (int y = 0; y < h; y += 2)
        {
            int32_t* e = &v[(size_t)y * w];
            const int32_t *a = &v[(size_t)std::max(y - 1, 1) * w], *b = &v[(size_t)std::min(y + 1, last) * w];
            for (int x = 0; x < w; ++x) e[x] -= (a[x] + b[x] + 2) >> 2;
        }
        for (int y = 1; y < h; y += 2)
        {
            int32_t* o = &v[(size_t)y * w];
            const int32_t *a = o - w, *b = y + 1 < h ? o + w : a;
            for (int x = 0; x < w; ++x) o[x] += (a[x] + b[x]) >> 1;
        }
    }

    // One Star-Tetrix lifting step: t += sign * ((a + b + c + d) >> shift), each tap a plane at a (row, column) offset,
    // clamped at the edges
    struct Tap { const std::vector<int32_t>& p; int dy, dx; };
    inline void Lift(std::vector<int32_t>& t, int w, int h, int sign, int shift, Tap a, Tap b, Tap c, Tap d)
    {
        const Tap* taps[4] = {&a, &b, &c, &d};
        for (int y = 0; y < h; ++y)
        {
            const int32_t* s[4];
            for (int i = 0; i < 4; ++i) s[i] = &taps[i]->p[(size_t)std::min(h - 1, std::max(0, y + taps[i]->dy)) * w];
            int32_t* o = &t[(size_t)y * w];
            auto edge = [&](int x) { int sum = 0; for (int i = 0; i < 4; ++i) sum += s[i][std::min(w - 1, std::max(0, x + taps[i]->dx))]; o[x] += sign * (sum >> shift); };
            const int32_t *s0 = s[0] + a.dx, *s1 = s[1] + b.dx, *s2 = s[2] + c.dx, *s3 = s[3] + d.dx;
            edge(0);
            for (int x = 1; x < w - 1; ++x) o[x] += sign * ((s0[x] + s1[x] + s2[x] + s3[x]) >> shift);
            edge(w - 1);
        }
    }
}

// Decodes a bare TicoRAW codestream to its RGGB mosaic, each photosite through `map` (65536 entries: what to store for
// a value of the codestream's own 16-bit domain), which `curve` fills from the transfer curve's black, gain and knee.
// Throws std::runtime_error. cs needs 8 readable bytes past n.
template <class Curve>
inline void DecodeTicoraw(const uint8_t* cs, size_t n, int& width, int& height, std::vector<uint16_t>& cfa, Curve curve)
{
    using namespace ticoraw_detail;
    const Layout l = ParseHeader(cs, n);
    const size_t head = 5 + (2 * l.bands.size() + 7) / 8;
    std::vector<int32_t> planes[4];
    for (auto& p : planes) p.assign((size_t)l.w * l.h, 0);
    std::vector<BandState> above(l.bands.size()), now(l.bands.size());
    size_t pos = l.first_slice;
    for (int p = 0; p < l.precincts; ++p)
    {
        const bool first = p % l.per_slice == 0;
        if (first)
        {
            if (pos + 6 > n || be(cs + pos, 2) != 0xFF20 || be(cs + pos + 4, 2) != (uint32_t)(p / l.per_slice)) fail("slice header missing");
            pos += 6;
        }
        if (pos + head > n) fail("codestream ends early");
        const size_t body = be(cs + pos, 3);
        if (body > n - pos - head) fail("codestream ends early");
        DecodePrecinct(l, cs + pos, cs + pos + head, body, p, first ? nullptr : &above, now, planes);
        std::swap(above, now);
        pos += head + body;
    }
    std::vector<int32_t> tmp;
    for (int c = 0; c < 4; ++c)
        if (l.nlx[c])
        {
            for (int y = 0; y < l.h; ++y) SynthesizeRow(&planes[c][(size_t)y * l.w], l.w, y & 1 ? 1 : l.nlx[c], tmp);
            SynthesizeColumns(planes[c], l.w, l.h);
        }

    // Inverse Star-Tetrix. Components: Y (green right of red), Cr (red), Delta (green left of blue), Cb (blue)
    auto &Y = planes[0], &R = planes[1], &D = planes[2], &B = planes[3];
    Lift(Y, l.w, l.h, -1, 3, {D, -1, 0}, {D, -1, 1}, {D, 0, 0}, {D, 0, 1});
    Lift(D, l.w, l.h, 1, 2, {Y, 0, -1}, {Y, 0, 0}, {Y, 1, -1}, {Y, 1, 0});
    Lift(Y, l.w, l.h, -1, 3, {R, 0, 0}, {R, 0, 1}, {B, -1, 0}, {B, 0, 0});
    Lift(D, l.w, l.h, -1, 3, {B, 0, -1}, {B, 0, 0}, {R, 0, 0}, {R, 1, 0});
    Lift(R, l.w, l.h, 1, 2, {Y, 0, -1}, {Y, 0, 0}, {D, -1, 0}, {D, 0, 0});
    Lift(B, l.w, l.h, 1, 2, {D, 0, 0}, {D, 0, 1}, {Y, 0, 0}, {Y, 1, 0});

    std::vector<uint16_t> map(65536);
    for (int i = 0; i < 65536; ++i)
    {
        const int64_t d = i - l.knee, g = (d * l.gain + 32768) >> 16, q = d < 0 ? -(d * d) : g * g;
        map[i] = curve((int)std::min<int64_t>(16383, std::max<int64_t>(0, l.black + ((q + 163840) >> 18))));   // 14-bit
    }
    width = 2 * l.w; height = 2 * l.h;
    cfa.resize((size_t)width * height);
    auto at = [&](int32_t v) { return map[std::min(65535, std::max(0, v + 32768))]; };
    for (int y = 0; y < l.h; ++y)
    {
        uint16_t *t = &cfa[(size_t)2 * y * width], *b = t + width;
        const size_t o = (size_t)y * l.w;
        for (int x = 0; x < l.w; ++x) { t[2 * x] = at(R[o + x]); t[2 * x + 1] = at(Y[o + x]); b[2 * x] = at(D[o + x]); b[2 * x + 1] = at(B[o + x]); }
    }
}

// A frame's color, for RenderCfa and PreviewSourceMatrix: white balance gains over green, and the matrix from white
// balanced camera RGB to XYZ whose white is `w`, kept as a DNG ForwardMatrix (D50)
inline void SetFileColor(ZrawFrame& f, double gain_r, double gain_b, const double m[9], const double w[3])
{
    using namespace camera_color_detail;
    if (!(gain_r > 0.05 && gain_r < 50 && gain_b > 0.05 && gain_b < 50)) gain_r = gain_b = 1;
    f.awb_g = 65536; f.awb_r = (uint32_t)(gain_r * 65536); f.awb_b = (uint32_t)(gain_b * 65536);
    double d50[3];
    white(0.34567, 0.35850, d50);
    M3 cam, unused;
    for (int i = 0; i < 9; ++i) cam[i] = m[i];
    f.other_sensor = true;   // not the E2's fixed matrix
    f.has_file_color = std::isfinite(cam[0] + cam[1] + cam[2] + cam[3] + cam[4] + cam[5] + cam[6] + cam[7] + cam[8]) && inv(cam, unused);
    if (!f.has_file_color) return;
    const M3 fm = mul(adapt(w, d50), cam);
    for (int i = 0; i < 9; ++i) f.file_color[9 + i] = fm[i];
}

inline float BigFloat(const uint8_t* p) { const uint32_t v = ticoraw_detail::be(p, 4); float r; memcpy(&r, &v, 4); return r; }

// Decodes one N-RAW video sample to a 16-bit RGGB mosaic whose white is the camera's own. data needs 8 readable bytes
// past size.
inline bool DecodeNikonFrame(const uint8_t* data, size_t size, ZrawFrame& f, std::vector<uint16_t>& cfa, std::string& err)
{
    using namespace ticoraw_detail;
    try
    {
        if (size < 16 || memcmp(data + 4, "NRAW", 4)) fail("not an N-RAW frame");
        double gr = 1, gb = 1, blk = 1008, wht = 15411, d65[3];
        camera_color_detail::white(0.31271, 0.32902, d65);
        double m[9];
        for (int i = 0; i < 9; ++i) m[i] = camera_color_detail::kRec709ToXYZ[i];
        size_t pos = 8;
        while (pos + 8 <= size && be(data + pos, 2) != 0xFF10)
        {
            const size_t box = be(data + pos, 4), end = pos + box;
            if (box < 8 || box > size - pos) fail("bad N-RAW box");
            // NRFH holds NRMT tags: u32 size, "NRMT", u16 group, u16 tag, u8 type, value
            for (size_t t = pos + 8; !memcmp(data + pos + 4, "NRFH", 4) && t + 8 <= end;)
            {
                const size_t len = be(data + t, 4);
                if (len < 8 || len > end - t) break;
                const uint8_t* v = data + t + 13;
                const uint32_t tag = !memcmp(data + t + 4, "NRMT", 4) && len >= 13 ? be(data + t + 8, 4) : 0;
                if (tag == 0x01900009 && len >= 21) { gr = BigFloat(v); gb = BigFloat(v + 4); }
                else if (tag == 0x01900011 && len >= 19) { blk = be(v, 2) / 4.0; wht = be(v + 4, 2) / 4.0; }   // 16-bit scale
                else if (tag == 0x01900012 && len >= 49) for (int i = 0; i < 9; ++i) m[i] = BigFloat(v + 4 * i);
                t += len;
            }
            pos = end;
        }
        if (pos + 8 > size) fail("no codestream in the N-RAW frame");
        if (wht < blk + 256) { blk = 1008; wht = 15411; }
        const double scale = (65535 - 4096) / (wht - blk);
        int w = 0, h = 0;
        DecodeTicoraw(data + pos, size - pos, w, h, cfa, [&](int v) { return (uint16_t)std::min(65535.0, std::max(0.0, 4096 + (v - blk) * scale)); });
        f = ZrawFrame();
        f.width = w; f.height = h; f.bitdepth_code = 4;
        for (auto& b : f.black) b = 4096;
        SetFileColor(f, gr, gb, m, d65);
        return true;
    }
    catch (const std::exception& e) { err = e.what(); return false; }
}
