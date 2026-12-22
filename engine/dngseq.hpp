// CinemaDNG sequences from the in-camera recorder (hi3559-dsp/dng, dsp_dng): a folder of
// <name>_000000.dng, <name>_000001.dng... one frame each, with an optional <name>.gcsv for Gyroflow.
// Each frame becomes the same photosite buffer and ZrawFrame fields a ZRAW frame gives, so every output
// path (lossy, denoise, row noise, matrices) takes it as is.
//
// Only the recorder's own files are taken (Software "dsp_dng..."): IFD0 holds the CFA image, any Bayer order,
// lossless JPEG (compression 7, tiles or strips) or uncompressed. A LinearizationTable (the recorder's
// noise-matched code, DNG_CODE) is applied on decode, so the photosites come out linear with BlackLevel
// and WhiteLevel as the file states them. The frame's ColorMatrix1 / ForwardMatrix1 go through unchanged
// (camera_color.hpp): the recorder already computed them for the shot.
#pragma once
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>
#include "movparse.hpp"
#include "zraw.hpp"

struct DngSeq
{
    std::filesystem::path dir;
    std::string name;                           // the frames' prefix: <name>_000000.dng
    std::vector<std::filesystem::path> files;   // in frame order
    int missing = 0;                            // numbers skipped between the first and last frame
    uint32_t width = 0, height = 0;
    int bits = 12;                              // of the linear photosites
    uint32_t fps_num = 0, fps_den = 0;          // FrameRate (51044)
    ClipTimecode tc;                            // the first frame's TimeCodes (51043) and ReelName (51081)
    ClipShot shot;                              // the model, and the shooting tags the recorder wrote
    RawTag bad_pixels{51008, 7, 0, {}};         // the first frame's OpcodeList1, as recorded
};

namespace dngseq_detail
{
    struct Tag { uint16_t type = 0; uint32_t count = 0; const uint8_t* p = nullptr; };

    struct Tiff
    {
        const uint8_t* b = nullptr;
        size_t n = 0;
        bool le = true;
        std::map<uint16_t, Tag> ifd0;

        uint16_t u16(const uint8_t* p) const { return le ? (uint16_t)(p[0] | p[1] << 8) : (uint16_t)(p[0] << 8 | p[1]); }
        uint32_t u32(const uint8_t* p) const { return le ? (uint32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24) : movparse_detail::be32(p); }

        bool parse(const uint8_t* data, size_t size)
        {
            b = data; n = size;
            if (n < 8 || !((b[0] == 'I' && b[1] == 'I') || (b[0] == 'M' && b[1] == 'M'))) return false;
            le = b[0] == 'I';
            if (u16(b + 2) != 42) return false;
            uint32_t exif = 0;
            if (!read_ifd(u32(b + 4), &exif)) return false;
            if (exif) read_ifd(exif, nullptr);   // the Exif IFD's tags (the recorder's per-frame ISO) join IFD0's
            return true;
        }
        bool read_ifd(uint32_t off, uint32_t* exif)
        {
            if (off + 2ull > n) return false;
            const uint16_t count = u16(b + off);
            if (off + 2ull + 12ull * count > n) return false;
            static const int size_of[] = {0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8, 4, 8, 4};
            for (uint16_t i = 0; i < count; ++i)
            {
                const uint8_t* e = b + off + 2 + 12 * i;
                if (exif && u16(e) == 34665) *exif = u32(e + 8);
                Tag t{u16(e + 2), u32(e + 4), nullptr};
                const uint64_t bytes = (uint64_t)(t.type < 14 ? size_of[t.type] : 1) * t.count;
                if (bytes <= 4) t.p = e + 8;
                else if (u32(e + 8) + bytes <= n) t.p = b + u32(e + 8);
                else continue;
                ifd0.emplace(u16(e), t);
            }
            return true;
        }
        const Tag* get(uint16_t tag) const { auto it = ifd0.find(tag); return it == ifd0.end() ? nullptr : &it->second; }
        // Value i of an integer or rational tag; def when absent
        double num(uint16_t tag, uint32_t i = 0, double def = 0) const
        {
            const Tag* t = get(tag);
            if (!t || i >= t->count) return def;
            switch (t->type)
            {
                case 1: case 7: return t->p[i];
                case 3: return u16(t->p + 2 * i);
                case 4: return u32(t->p + 4 * i);
                case 5: { const uint32_t d = u32(t->p + 8 * i + 4); return d ? (double)u32(t->p + 8 * i) / d : 0; }
                case 10: { const int32_t d = (int32_t)u32(t->p + 8 * i + 4); return d ? (double)(int32_t)u32(t->p + 8 * i) / d : 0; }
                default: return def;
            }
        }
        uint32_t count(uint16_t tag) const { const Tag* t = get(tag); return t ? t->count : 0; }
        std::string text(uint16_t tag) const
        {
            const Tag* t = get(tag);
            return t && t->type == 2 ? std::string((const char*)t->p, strnlen((const char*)t->p, t->count)) : std::string();
        }
    };

    // Lossless JPEG (ITU T.81 process 14, SOF3) into out: rows of width * components samples. Any
    // predictor, one Huffman table per component, no restart markers (the recorder writes none).
    inline bool DecodeLj92(const uint8_t* p, size_t n, std::vector<uint16_t>& out, int& width, int& height, std::string& err)
    {
        struct Huff { uint8_t look_len[1 << 12] = {}, look_val[1 << 12] = {}; int32_t maxcode[18] = {}; int32_t valptr[17] = {}; uint16_t mincode[17] = {}; uint8_t vals[256] = {}; };
        std::vector<Huff> tables(4);
        int precision = 0, comps = 0, pred = 1, pt = 0;
        int comp_id[4] = {}, comp_table[4] = {};
        size_t pos = 2;
        if (n < 4 || p[0] != 0xFF || p[1] != 0xD8) { err = "tile is not a JPEG"; return false; }
        for (;;)
        {
            while (pos < n && p[pos] != 0xFF) ++pos;
            while (pos < n && p[pos] == 0xFF) ++pos;
            if (pos + 2 >= n) { err = "JPEG ends before its scan"; return false; }
            const uint8_t m = p[pos++];
            const size_t len = (size_t)p[pos] << 8 | p[pos + 1];
            const uint8_t* s = p + pos + 2;
            if (pos + len > n || len < 2) { err = "truncated JPEG marker"; return false; }
            if (m == 0xC3)
            {
                precision = s[0]; height = s[1] << 8 | s[2]; width = s[3] << 8 | s[4]; comps = s[5];
                if (comps < 1 || comps > 4 || precision < 2 || precision > 16) { err = "unsupported lossless JPEG"; return false; }
                for (int c = 0; c < comps; ++c) comp_id[c] = s[6 + 3 * c];
            }
            else if (m == 0xC4)
            {
                for (size_t q = 0; q + 17 <= len - 2;)
                {
                    const int id = s[q] & 3;
                    Huff& h = tables[id];
                    h = Huff();
                    int total = 0, code = 0;
                    for (int l = 1; l <= 16; ++l) total += s[q + l];
                    if (total > 256 || q + 17 + total > len - 2) { err = "bad Huffman table"; return false; }
                    memcpy(h.vals, s + q + 17, total);
                    for (int l = 1, k = 0; l <= 16; ++l)
                    {
                        const int cnt = s[q + l];
                        h.valptr[l] = k; h.mincode[l] = (uint16_t)code;
                        for (int i = 0; i < cnt; ++i, ++k, ++code)
                            if (l <= 12)
                                for (int f = code << (12 - l); f < (code + 1) << (12 - l); ++f) { h.look_len[f] = (uint8_t)l; h.look_val[f] = h.vals[k]; }
                        h.maxcode[l] = cnt ? code - 1 : -1;
                        code <<= 1;
                    }
                    h.maxcode[17] = 0x7FFFFFFF;
                    q += 17 + total;
                }
            }
            else if (m == 0xDA)
            {
                const int ns = s[0];
                if (ns != comps) { err = "scan doesn't hold every component"; return false; }
                for (int c = 0; c < ns; ++c)
                {
                    comp_table[c] = s[2 + 2 * c] >> 4 & 3;
                    if (s[1 + 2 * c] != comp_id[c]) { err = "scan components out of order"; return false; }
                }
                pred = s[1 + 2 * ns];
                pt = s[3 + 2 * ns] & 15;
                pos += len;
                break;
            }
            else if (m == 0xD9) { err = "JPEG has no scan"; return false; }
            pos += len;
        }
        if (!precision || width <= 0 || height <= 0) { err = "JPEG has no lossless frame header"; return false; }

        // Bit reader over the entropy data: 0xFF00 is a stuffed 0xFF; any other marker ends it (zeros after)
        uint64_t acc = 0;
        int have = 0;
        const uint8_t* q = p + pos;
        const uint8_t* end = p + n;
        auto fill = [&] {
            while (have <= 56)
            {
                uint8_t c = 0;
                if (q < end)
                {
                    c = *q;
                    if (c == 0xFF) { if (q + 1 < end && q[1] == 0) q += 2; else { c = 0; q = end; } }
                    else ++q;
                }
                acc |= (uint64_t)c << (56 - have);
                have += 8;
            }
        };
        auto take = [&](int k) { const uint32_t v = k ? (uint32_t)(acc >> (64 - k)) : 0; acc <<= k; have -= k; return v; };
        auto decode_diff = [&](const Huff& h) -> int {
            fill();
            const uint32_t peek = (uint32_t)(acc >> 52);
            int l = h.look_len[peek], ssss;
            if (l) { ssss = h.look_val[peek]; take(l); }
            else
            {
                const uint32_t bits16 = (uint32_t)(acc >> 48);
                for (l = 13; l <= 16 && (int32_t)(bits16 >> (16 - l)) > h.maxcode[l]; ++l) {}
                if (l > 16) return INT32_MIN;
                ssss = h.vals[h.valptr[l] + (int)(bits16 >> (16 - l)) - h.mincode[l]];
                take(l);
            }
            if (ssss == 0) return 0;
            if (ssss > 16) return INT32_MIN;
            if (ssss == 16) return 32768;
            fill();
            const int v = (int)take(ssss);
            return v < (1 << (ssss - 1)) ? v - (1 << ssss) + 1 : v;
        };

        const int row = width * comps;
        out.resize((size_t)row * height);
        for (int y = 0; y < height; ++y)
        {
            uint16_t* o = out.data() + (size_t)y * row;
            const uint16_t* up = y ? o - row : nullptr;
            for (int x = 0; x < width; ++x)
                for (int c = 0; c < comps; ++c)
                {
                    const int i = x * comps + c;
                    int pv;
                    if (!y && !x) pv = 1 << (precision - pt - 1);
                    else if (!y) pv = o[i - comps];
                    else if (!x) pv = up[i];
                    else
                    {
                        const int a = o[i - comps], b = up[i], cc = up[i - comps];
                        switch (pred)
                        {
                            case 1: pv = a; break;
                            case 2: pv = b; break;
                            case 3: pv = cc; break;
                            case 4: pv = a + b - cc; break;
                            case 5: pv = a + ((b - cc) >> 1); break;
                            case 6: pv = b + ((a - cc) >> 1); break;
                            default: pv = (a + b) >> 1; break;
                        }
                    }
                    const int d = decode_diff(tables[comp_table[c]]);
                    if (d == INT32_MIN) { err = "bad Huffman code"; return false; }
                    o[i] = (uint16_t)(pv + d);
                }
        }
        if (pt) for (auto& v : out) v = (uint16_t)(v << pt);
        return true;
    }

    // DNG TimeCodes as a frame count at `base` frames per second: TimecodeBytes (movparse.hpp) read back
    inline uint32_t TimecodeFrames(const uint8_t tc[4], uint32_t base, bool drop)
    {
        auto bcd = [](uint8_t v) { return (uint32_t)(v >> 4 & 0xF) * 10 + (v & 0xF); };
        const uint32_t step = TimecodeStep(base), second = step == 2 ? tc[base == 50 ? 3 : 1] >> 7 : 0;
        const uint32_t ff = bcd(tc[0] & 0x3F) * step + second, ss = bcd(tc[1] & 0x7F), mm = bcd(tc[2] & 0x7F), hh = bcd(tc[3] & 0x3F);
        uint32_t n = ((hh * 60 + mm) * 60 + ss) * base + ff;
        if (drop && base % 30 == 0) { const uint32_t minutes = hh * 60 + mm; n -= base / 15 * (minutes - minutes / 10); }
        return n;
    }

    // The same for the recorder's clips above 30 fps from before 2026-12-22: the whole byte is the plain frame number
    // (41 as 0x41), never drop-frame
    inline uint32_t PlainTimecodeFrames(const uint8_t tc[4], uint32_t base)
    {
        const uint8_t whole_second[4] = {0, tc[1], tc[2], tc[3]};
        return TimecodeFrames(whole_second, base, false) + (tc[0] >> 4) * 10 + (tc[0] & 0xF);
    }

    // Whether a clip has that older form, from two of its frames `apart` numbers apart: the tag says nothing about its
    // form, but only one of the two readings moves on by as many frames as the clip did. With one frame
    // (apart 0) there is only the number itself: too high for the new form, or it is taken as new.
    inline bool IsPlainTimecode(const uint8_t a[4], const uint8_t b[4], uint32_t apart, uint32_t base)
    {
        const uint32_t step = TimecodeStep(base), day = 86400 * base;
        if (step < 2) return false;
        if (((a[0] >> 4) * 10u + (a[0] & 0xF)) * step >= base) return true;
        if (!apart) return false;
        const uint32_t plain = (PlainTimecodeFrames(b, base) + day - PlainTimecodeFrames(a, base)) % day;
        const uint32_t grouped = (TimecodeFrames(b, base, false) + day - TimecodeFrames(a, base, false)) % day;
        const uint32_t slack = step == 2 ? 0 : step - 1;   // groups of 4 don't say which frame of the 4
        return plain == apart && (grouped + slack < apart || grouped > apart + slack);
    }

    inline bool ReadWhole(const std::filesystem::path& p, std::vector<uint8_t>& data, size_t max = SIZE_MAX)
    {
        std::ifstream f(p, std::ios::binary | std::ios::ate);
        if (!f) return false;
        const size_t size = std::min<size_t>((size_t)f.tellg(), max);
        data.resize(size + 16);
        memset(data.data() + size, 0, 16);
        return f.seekg(0) && f.read((char*)data.data(), (std::streamsize)size);
    }
}

// True for a DNG the in-camera recorder wrote (its Software tag). The whole file is read: a tool that rewrites a
// tag may move the IFD to the end
inline bool IsRecorderDng(const std::filesystem::path& p)
{
    std::vector<uint8_t> head;
    dngseq_detail::Tiff t;
    return dngseq_detail::ReadWhole(p, head) && t.parse(head.data(), head.size() - 16) && !t.text(305).compare(0, 7, "dsp_dng");
}

inline bool ReadDngClip(const dngseq_detail::Tiff& t, DngSeq& out, std::string& err);

// The folder's recorder DNGs, in frame order, and the clip-level values from the first one. False (err
// set) when the folder holds none, or more than one clip's frames.
inline bool OpenDngSequence(const std::filesystem::path& dir, DngSeq& out, std::string& err)
{
    namespace fs = std::filesystem;
    using namespace dngseq_detail;
    out = DngSeq();
    out.dir = dir;
    // <name>_<digits>.dng; other DNGs in the folder (the recorder's _check_ frames) are ignored
    std::map<std::string, std::vector<std::pair<long, fs::path>>> clips;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(dir, ec))
    {
        const std::string f = e.path().filename().string();
        std::string ext = f.size() > 4 ? f.substr(f.size() - 4) : "";
        std::transform(ext.begin(), ext.end(), ext.begin(), [](char c) { return (char)tolower(c); });
        if (f.size() < 12 || ext != ".dng") continue;
        const size_t u = f.rfind('_', f.size() - 5);
        if (u == std::string::npos || u + 1 == f.size() - 4) continue;
        if (!std::all_of(f.begin() + u + 1, f.end() - 4, [](char c) { return c >= '0' && c <= '9'; })) continue;
        clips[f.substr(0, u)].push_back({atol(f.c_str() + u + 1), e.path()});
    }
    if (ec) { err = ec.message(); return false; }
    // The clip whose frames these are: the folder's name if one matches, else the only one
    auto it = clips.find(dir.filename().string());
    if (it == clips.end() && clips.size() == 1) it = clips.begin();
    if (it == clips.end()) { err = clips.empty() ? "no numbered DNG frames" : "more than one clip's frames in the folder"; return false; }
    out.name = it->first;
    auto& frames = it->second;
    std::sort(frames.begin(), frames.end());
    for (auto& f : frames) out.files.push_back(f.second);
    out.missing = (int)(frames.back().first - frames.front().first + 1 - (long)frames.size());

    std::vector<uint8_t> data;
    Tiff t;
    if (!ReadWhole(out.files[0], data) || !t.parse(data.data(), data.size() - 16)) { err = "cannot read " + out.files[0].filename().string(); return false; }
    if (!ReadDngClip(t, out, err)) return false;
    const uint32_t step = TimecodeStep(out.tc.base);
    if (out.tc.ok && step > 1)   // the older form of the timecode?
    {
        const size_t k = std::min<size_t>(step, frames.size() - 1);
        std::vector<uint8_t> later;
        Tiff u;
        const Tag *a = t.get(51043), *b = nullptr;
        if (k && ReadWhole(out.files[k], later) && u.parse(later.data(), later.size() - 16)) b = u.get(51043);
        const bool two = b && b->count >= 4;
        if (IsPlainTimecode(a->p, two ? b->p : a->p, two ? (uint32_t)(frames[k].first - frames[0].first) : 0, out.tc.base))
        {
            out.tc.drop = false;
            out.tc.start = PlainTimecodeFrames(a->p, out.tc.base);
        }
    }
    return true;
}

// The clip-level values of a recorder DNG's IFD (one frame is enough, but for the timecode of an older clip above
// 30 fps: OpenDngSequence). False when it isn't the recorder's.
inline bool ReadDngClip(const dngseq_detail::Tiff& t, DngSeq& out, std::string& err)
{
    using namespace dngseq_detail;
    if (t.text(305).compare(0, 7, "dsp_dng")) { err = "not from the Z CAM CinemaDNG recorder"; return false; }
    out.width = (uint32_t)t.num(256);
    out.height = (uint32_t)t.num(257);
    const double white = t.num(50717, 0, 4095);
    out.bits = white <= 4095 ? 12 : white <= 16383 ? 14 : 0;
    if (!out.bits) { err = "white level over 14 bits"; return false; }
    if (const Tag* r = t.get(51044); r && (r->type == 5 || r->type == 10) && r->count == 1)   // 24/1, 30000/1001...
    {
        out.fps_num = t.u32(r->p);
        out.fps_den = t.u32(r->p + 4);
    }
    const double fps = out.fps_den ? (double)out.fps_num / out.fps_den : 0;
    if (const Tag* tc = t.get(51043); tc && tc->count >= 4 && fps > 0)
    {
        out.tc.base = (uint32_t)std::lround(fps);
        out.tc.drop = (tc->p[0] & 0x40) != 0;
        out.tc.start = TimecodeFrames(tc->p, out.tc.base, out.tc.drop);
        out.tc.ok = true;
        out.tc.reel = t.text(51081);
    }
    std::string model = t.text(50708);
    if (!model.compare(0, 6, "Z CAM ")) model = model.substr(6);
    out.shot.model = model.empty() ? t.text(272) : model;
    out.shot.orientation = (uint16_t)t.num(274, 0, 1);   // the recorder's Orientation, kept in the conversion
    out.shot.iso = (uint32_t)t.num(34855);
    out.shot.lens = t.text(42036);
    out.shot.focal_mm = t.num(37386);
    out.shot.fnumber = t.num(33437);
    if (const Tag* e = t.get(33434); e && e->type == 5) { out.shot.shutter_num = t.u32(e->p); out.shot.shutter_den = t.u32(e->p + 4); }
    if (const Tag* ops = t.get(51008); ops && ops->type == 7 && ops->count >= 16)
    {
        out.bad_pixels.count = ops->count;
        out.bad_pixels.data.assign(ops->p, ops->p + ops->count);
    }
    return true;
}

// Decodes one frame's file (data: the whole file plus 16 bytes of padding) into cfa and fr: geometry,
// depth, black, white balance and the file's matrices. The photosites are linear: a LinearizationTable
// is applied here.
inline bool DecodeDngFrame(const DngSeq& seq, const std::vector<uint8_t>& data, ZrawFrame& fr, std::vector<uint16_t>& cfa, std::string& err)
{
    using namespace dngseq_detail;
    Tiff t;
    if (data.size() <= 16 || !t.parse(data.data(), data.size() - 16)) { err = "not a TIFF file"; return false; }
    const uint32_t W = (uint32_t)t.num(256), H = (uint32_t)t.num(257), bps = (uint32_t)t.num(258), comp = (uint32_t)t.num(259, 0, 1);
    if (W != seq.width || H != seq.height) { err = "frame size changed mid-clip"; return false; }
    if (t.num(262) != 32803 || t.num(277, 0, 1) != 1) { err = "not a CFA image"; return false; }
    int phase = -1;   // where red sits in the 2x2 repeat, as ZrawFrame::bayer_mode counts it
    for (int p = 0; p < 4 && t.count(33422) == 4; ++p)
        if (t.num(33422, p) == 0 && t.num(33422, p ^ 1) == 1 && t.num(33422, p ^ 2) == 1 && t.num(33422, p ^ 3) == 2) phase = p;
    if (phase < 0) { err = "not a Bayer pattern"; return false; }
    if (bps < 8 || bps > 16) { err = "unsupported bits per sample"; return false; }

    // Tiles, or strips as full-width tiles
    const bool tiled = t.get(322) != nullptr;
    const uint32_t tw = tiled ? (uint32_t)t.num(322) : W, th = tiled ? (uint32_t)t.num(323) : (uint32_t)t.num(278, 0, H);
    const uint16_t off_tag = tiled ? 324 : 273, len_tag = tiled ? 325 : 279;
    if (!tw || !th) { err = "bad tile size"; return false; }
    const uint32_t across = (W + tw - 1) / tw, down = (H + th - 1) / th;
    if (t.count(off_tag) != across * down || t.count(len_tag) != across * down) { err = "tile count doesn't match the image"; return false; }

    const size_t n = data.size() - 16;
    const Tag* lin = t.get(50712);
    const uint32_t lin_n = lin && lin->type == 3 ? lin->count : 0;
    const uint32_t top = (1u << seq.bits) - 1;
    cfa.assign((size_t)W * H, 0);
    std::vector<uint16_t> tile;
    for (uint32_t ty = 0; ty < down; ++ty)
        for (uint32_t tx = 0; tx < across; ++tx)
        {
            const uint32_t k = ty * across + tx;
            const uint64_t off = (uint64_t)t.num(off_tag, k), len = (uint64_t)t.num(len_tag, k);
            if (off + len > n) { err = "tile past the end of the file"; return false; }
            const uint8_t* src = data.data() + off;
            if (comp == 7)
            {
                int jw, jh;
                if (!DecodeLj92(src, (size_t)len, tile, jw, jh, err)) return false;
                if (tile.size() < (size_t)tw * th) { err = "lossless JPEG tile smaller than the tile"; return false; }
            }
            else if (comp == 1)
            {
                tile.resize((size_t)tw * th);
                const uint64_t row_bytes = ((uint64_t)tw * bps + 7) / 8;
                if (row_bytes * th > len) { err = "strip shorter than its rows"; return false; }
                for (uint32_t y = 0; y < th; ++y)
                {
                    const uint8_t* r = src + y * row_bytes;
                    if (bps == 16) for (uint32_t x = 0; x < tw; ++x) tile[(size_t)y * tw + x] = t.u16(r + 2 * x);
                    else   // packed, most significant bit first, rows start on a byte
                        for (uint32_t x = 0, bit = 0; x < tw; ++x, bit += bps)
                        {
                            uint32_t v = 0;
                            for (uint32_t b = 0; b < bps; ++b) v = v << 1 | (r[(bit + b) >> 3] >> (7 - ((bit + b) & 7)) & 1);
                            tile[(size_t)y * tw + x] = (uint16_t)v;
                        }
                }
            }
            else { err = "unsupported compression " + std::to_string(comp); return false; }
            const uint32_t x0 = tx * tw, y0 = ty * th, cw = std::min(tw, W - x0), ch = std::min(th, H - y0);
            for (uint32_t y = 0; y < ch; ++y)
            {
                const uint16_t* s = tile.data() + (size_t)y * tw;
                uint16_t* d = cfa.data() + (size_t)(y0 + y) * W + x0;
                if (lin_n) for (uint32_t x = 0; x < cw; ++x) d[x] = (uint16_t)std::min<uint32_t>(t.u16(lin->p + 2 * std::min<uint32_t>(s[x], lin_n - 1)), top);
                else for (uint32_t x = 0; x < cw; ++x) d[x] = (uint16_t)std::min<uint32_t>(s[x], top);
            }
        }

    fr = ZrawFrame();
    fr.width = W;
    fr.height = H;
    fr.bitdepth_code = (uint32_t)(seq.bits - 8) / 2;
    fr.bayer_mode = (uint32_t)phase;
    // BlackLevel: one value, or one per photosite of the 2x2 repeat (R Gr Gb B for RGGB)
    const uint32_t nb = t.count(50714);
    for (int i = 0; i < 4; ++i) fr.black[i] = (uint16_t)std::lround(t.num(50714, nb >= 4 ? i : 0, 0));
    // AsShotNeutral is the inverse of the white balance gains against green
    const double nr = t.num(50728, 0, 1), ng = t.num(50728, 1, 1), nb2 = t.num(50728, 2, 1);
    fr.awb_g = 1 << 16;
    fr.awb_r = nr > 0 ? (uint32_t)std::lround(ng / nr * 65536) : 1 << 16;
    fr.awb_b = nb2 > 0 ? (uint32_t)std::lround(ng / nb2 * 65536) : 1 << 16;
    fr.other_sensor = !seq.shot.model.empty() && seq.shot.model != "E2";
    fr.iso = t.num(34867, 0, t.num(34855));   // ISOSpeed (the whole value), else ISOSpeedRatings
    if (t.count(50721) == 9 && t.count(50964) == 9)
    {
        for (int i = 0; i < 9; ++i) { fr.file_color[i] = t.num(50721, i); fr.file_color[9 + i] = t.num(50964, i); }
        fr.has_file_color = true;
    }
    return true;
}
