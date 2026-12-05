// CineForm RAW clips from the E2's DSP recorder (dsp_cineform): Bayer CineForm samples in a QuickTime
// file, one per frame. The GoPro CineForm SDK (third_party/cineform-sdk, under its MIT license) decodes
// each sample to 16-bit Bayer and undoes the recorder's Log90 curve; this file turns that into the same
// photosite buffer and ZrawFrame fields a true-RAW ZRAW frame gives, so every output path takes it as is.
//
// What each sample carries, besides the picture: a header of 32-bit big-endian tag/value words, then a
// METADATA chunk (tag 0x4002 negated, size in words) of items, each a fourcc, a 24-bit little-endian
// size, a type byte and the value padded to 4 bytes. The recorder writes the ISP's white balance (WBAL)
// and color matrix (COLM), the encode curve (ECRV) and TAGN/TAGV name and value pairs: RawBitDepth,
// BlackLevel, ColorTemperature and so on. Any of them can be missing, and the first recordings carry
// no metadata at all, so every value falls back to the clip's QuickTime keys, then to the E2's own.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "CFHDTypes.h"
#include "CFHDDecoder.h"
#include "CFHDMetadata.h"
#include "CFHDMetadataTags.h"
#include "movparse.hpp"
#include "zraw.hpp"

// One sample's header and metadata
struct CineformSample
{
    int input_format = 0, encoded_format = 0, quality = 0;   // INPUT_FORMAT 104/105 (BYR4/BYR5) and ENCODED_FORMAT 2 mean Bayer; QUALITY_L 4 = FILMSCAN1, 5 = FILMSCAN2
    uint32_t curve = 0, preset = 0;                          // ECRV, 0 when absent: then the samples hold linear data; PCRV
    uint8_t guid[16] = {};                                   // the clip's ID, the same in every sample
    float wbal[4] = {}, colm[12] = {};                       // R, G, G, B gains against green; the ISP's 3x4 color matrix
    bool has_wbal = false, has_colm = false;
    std::vector<std::pair<std::string, std::string>> pairs;  // TAGN/TAGV
    std::vector<uint32_t> bad_pixels;                        // BADP (first sample only): the camera's list, little-endian (y << 16 | x) words, the 'dpc ' table

    bool bayer() const { return (input_format == 104 || input_format == 105) && encoded_format == 2; }
    bool log90() const { return curve == CFHD_CURVE_LOG_90; }
    std::string pair(const char* name) const
    {
        for (auto& p : pairs) if (p.first == name) return p.second;
        return "";
    }
};

// What the clip says once, for the samples that leave it out
struct CineformClip
{
    uint32_t width = 0, height = 0;   // from the sample description
    int bits = 12;          // RawBitDepth, or 14 when the clip's whiteLevel key says 16383
    uint16_t black = 200;   // the blackLevel key, else the E2's 200 (800 at 14 bits)
    int kelvin = 3900;      // the whiteBalanceKelvin key, else the E2's auto white balance under a 3900 K LED
    float wb_r = 2.2154f, wb_b = 2.1356f;   // and its gains there (CF_GYRO.mov), for clips that recorded none
    bool clip_edges = true;   // set the ringing at the edges of clipped areas to clip (DecodeCineformFrame); off: zrawdng --keep-clip-edges
    std::vector<uint32_t> bad_pixels;   // the first sample's BADP, the camera's bad pixel list (empty in older recordings)
};

inline bool ParseCineformSample(const uint8_t* p, size_t n, CineformSample& s)
{
    using movparse_detail::be32;
    s = CineformSample();
    for (size_t pos = 0; pos + 4 <= n && pos < 4096; pos += 4)
    {
        const uint32_t w = be32(p + pos);
        const int tag = (int16_t)(w >> 16), value = (int)(w & 0xFFFF);
        switch (std::abs(tag))
        {
            case 71: s.input_format = value; break;
            case 84: s.encoded_format = value; break;
            case 80: s.quality = value; break;
        }
        if (tag == 2) pos += 4ull * value;   // INDEX: the channel sizes follow
        if (tag != -0x4002) continue;
        // The first METADATA chunk: the recorder's items
        const size_t end = std::min<size_t>(n, pos + 4 + 4 * (size_t)value);
        std::string name;
        for (size_t q = pos + 4; q + 8 <= end;)
        {
            const uint8_t* it = p + q;
            const uint32_t size = it[4] | it[5] << 8 | it[6] << 16;
            const char type = (char)it[7];
            const uint8_t* v = it + 8;
            if (q + 8 + size > end) break;
            auto is = [&](const char* fourcc) { return !memcmp(it, fourcc, 4); };
            auto text = [&] { return std::string((const char*)v, strnlen((const char*)v, size)); };
            if (is("ECRV") && size == 4) memcpy(&s.curve, v, 4);
            else if (is("PCRV") && size == 4) memcpy(&s.preset, v, 4);
            else if (is("GUID") && size == 16) memcpy(s.guid, v, 16);
            else if (is("WBAL") && size == 16 && type == 'f') { memcpy(s.wbal, v, 16); s.has_wbal = true; }
            else if (is("BADP") && size % 4 == 0) { s.bad_pixels.resize(size / 4); memcpy(s.bad_pixels.data(), v, size); }   // little-endian words
            else if (is("COLM") && size == 48 && type == 'f') { memcpy(s.colm, v, 48); s.has_colm = true; }
            else if (is("TAGN") && type == 'c') name = text();
            else if (is("TAGV") && type == 'c' && !name.empty()) { s.pairs.emplace_back(name, text()); name.clear(); }
            q += 8 + (size + 3) / 4 * 4;
        }
        return true;
    }
    return s.input_format != 0;
}

// The clip's CineForm video track: where each sample lives, the frame rate, and the clip-level values.
// False for anything but a Bayer CineForm track (CineForm YUV or RGB from other software is not raw).
inline bool OpenCineform(const std::filesystem::path& path, MovZraw& out, CineformClip& clip, std::string& err)
{
    using namespace movparse_detail;
    out = MovZraw();
    clip = CineformClip();
    std::vector<uint8_t> moov;
    err.clear();
    if (!LoadMoov(path, moov, err)) return false;
    int index = -1;
    for (auto& trak : children(moov.data(), moov.size()))
    {
        if (memcmp(trak.type, "trak", 4)) continue;
        ++index;
        auto t = children(trak.body, trak.size);
        const Atom* mdia = find(t, "mdia");
        if (!mdia) continue;
        auto md = children(mdia->body, mdia->size);
        const Atom *mdhd = find(md, "mdhd"), *hdlr = find(md, "hdlr"), *minf = find(md, "minf");
        if (!mdhd || !hdlr || !minf || hdlr->size < 12 || memcmp(hdlr->body + 8, "vide", 4)) continue;
        auto mi = children(minf->body, minf->size);
        const Atom* stbl = find(mi, "stbl");
        if (!stbl) continue;
        auto st = children(stbl->body, stbl->size);
        const Atom *stsd = find(st, "stsd"), *stts = find(st, "stts");
        if (!stsd || stsd->size < 44 || be32(stsd->body + 4) != 1 || memcmp(stsd->body + 12, "CFHD", 4)) continue;
        const uint8_t* e = stsd->body + 8;   // the visual sample entry: width and height after 32 bytes
        clip.width = (uint32_t)e[32] << 8 | e[33];
        clip.height = (uint32_t)e[34] << 8 | e[35];
        out.track_index = index;
        out.timescale = be32(mdhd->body + (mdhd->body[0] == 1 ? 20 : 12));
        if (stts && stts->size >= 16 && be32(stts->body + 4) > 0) out.frame_duration = be32(stts->body + 12);
        if (!SampleTable(st, out.offsets, out.sizes, err)) return false;
        break;
    }
    if (out.track_index < 0 || out.offsets.empty()) { err = "no CineForm video track"; return false; }

    // The first sample decides whether this is raw, and gives the bit depth when the recorder wrote it
    std::vector<uint8_t> head((size_t)std::min<uint64_t>(out.sizes[0], 1 << 20));   // the header and metadata, BADP included
    std::ifstream f(path, std::ios::binary);
    CineformSample s;
    if (!f.seekg((std::streamoff)out.offsets[0]) || !f.read((char*)head.data(), (std::streamsize)head.size()) || !ParseCineformSample(head.data(), head.size(), s))
        { err = "cannot read the first CineForm sample"; return false; }
    if (!s.bayer()) { err = "CineForm, but not CineForm RAW"; out.track_index = -1; return false; }

    int white = 0, black = 0;
    for (auto& kv : ReadClipMeta(path))
    {
        if (kv.first == "whiteLevel") white = atoi(kv.second.c_str());
        else if (kv.first == "blackLevel") black = atoi(kv.second.c_str());
        else if (kv.first == "whiteBalanceKelvin" && atoi(kv.second.c_str()) > 0) clip.kelvin = atoi(kv.second.c_str());
    }
    const int depth = atoi(s.pair("RawBitDepth").c_str());
    clip.bits = depth == 12 || depth == 14 ? depth : white > 4095 ? 14 : 12;
    clip.black = (uint16_t)(black > 0 ? black : 200 << (clip.bits - 12));
    clip.bad_pixels = std::move(s.bad_pixels);
    return true;
}

namespace cineform_detail
{
    // An SDK decoder limited to one core: the workers already run one frame each, and so the output
    // never depends on how the SDK splits a frame between threads.
    class Decoder
    {
        CFHD_DecoderRef dec_ = nullptr;
        CFHD_MetadataRef meta_ = nullptr;
        uint8_t key_[24] = {};   // the clip ID, curve and preset it was opened for
        int w_ = 0, h_ = 0;

        void close()
        {
            if (meta_) CFHD_CloseMetadata(meta_);
            if (dec_) CFHD_CloseDecoder(dec_);
            meta_ = nullptr; dec_ = nullptr; w_ = h_ = 0;
        }

    public:
        std::vector<uint16_t> out;   // 16-bit Bayer, MSB-aligned and linear

        ~Decoder() { close(); }

        // A sample with no encode curve holds linear data (the first recordings), and the SDK would
        // undo a Log90 curve that was never applied, so the decoder is told. A decoder also keeps the
        // curve of the first clip it decoded: reused for a Log90 clip after a linear one it gave back
        // log codes. So it is opened again whenever the clip or its curve changes.
        bool Decode(const uint8_t* p, size_t n, const CineformSample& s, int& w, int& h, std::string& err)
        {
            uint8_t key[24];
            memcpy(key, s.guid, 16);
            memcpy(key + 16, &s.curve, 4);
            memcpy(key + 20, &s.preset, 4);
            if (dec_ && memcmp(key, key_, sizeof key)) close();
            const bool linear = !s.curve;
            CFHD_PixelFormat fmt;
            if (!dec_)
            {
                if (CFHD_OpenDecoder(&dec_, nullptr) || CFHD_OpenMetadata(&meta_)) { err = "cannot start the CineForm decoder"; close(); return false; }
                if (CFHD_PrepareToDecode(dec_, 0, 0, CFHD_PIXEL_FORMAT_BYR4, CFHD_DECODED_RESOLUTION_FULL, CFHD_DECODING_FLAGS_NONE, (void*)p, n, &w_, &h_, &fmt))
                    { err = "not a CineForm sample the decoder accepts"; close(); return false; }
                uint32_t one = 1, curve = CFHD_CURVE_LINEAR;
                CFHD_SetActiveMetadata(dec_, meta_, TAG_CPU_MAX, METADATATYPE_HIDDEN, &one, 4);
                if (linear)
                {
                    CFHD_SetActiveMetadata(dec_, meta_, TAG_ENCODE_CURVE, METADATATYPE_LONG_HEX, &curve, 4);
                    CFHD_SetActiveMetadata(dec_, meta_, TAG_ENCODE_PRESET, METADATATYPE_LONG_HEX, &one, 4);
                }
                memcpy(key_, key, sizeof key);
            }
            w = w_; h = h_;
            out.resize((size_t)w * h);
            if (CFHD_DecodeSample(dec_, (void*)p, (int)n, out.data(), w * 2)) { err = "CineForm decode failed"; return false; }
            return true;
        }
    };

    // Decoders are lent out per frame and never closed. Closing one waits for the SDK's own threads, and at
    // thread or process exit (thread_local or static destructors) Windows holds the loader lock those
    // threads need to exit: the engine hung there. The pool holds one decoder per thread that ever
    // decoded at once.
    struct Lease
    {
        Decoder* d;
        static std::mutex& m() { static std::mutex x; return x; }
        static std::vector<Decoder*>& pool() { static auto* p = new std::vector<Decoder*>(); return *p; }
        Lease()
        {
            std::lock_guard<std::mutex> l(m());
            if (pool().empty()) d = new Decoder();
            else { d = pool().back(); pool().pop_back(); }
        }
        ~Lease() { std::lock_guard<std::mutex> l(m()); pool().push_back(d); }
    };

    inline float num(const std::string& s) { return s.empty() ? 0.0f : (float)atof(s.c_str()); }
}

// Decodes one sample into cfa (photosites at the clip's bit depth) and fills fr's geometry, depth,
// black, white balance, color temperature and the ISP's matrix, the fields the writers read.
//
// Highlights: a clipped area decodes to the top of the curve (65516 of 65535), but CineForm's wavelets
// ring at its edges and pull clipped photosites below it: on ZRAW frames with blown highlights put
// through the recorder's encode, by up to 11% of the range above black at FILMSCAN1 and 5% at FILMSCAN2
// (14-bit: 3.5% and 1.6%). Flat clipped areas also come out in blocks a code or two under the top. Raw
// processors read all of those as unclipped: colored edges, and highlight recovery rebuilding from
// greens that are a stop or more too low (a pink white patch on CF_GYRO's chart). So every photosite at
// 99% of the range or more, and within 16 photosites of the same color of one, anything above 90%
// (FILMSCAN1) or 93% (FILMSCAN2 and up), is set to the clip value, as the sensor delivered it; nothing
// else changes, so exposure and WhiteLevel stay what ZRAW clips have. On those frames (C0217, C0220,
// 14-bit C0316) 99.95 to 100% of the clipped photosites then read as clipped, against about 20% before
// (none at 14 bits, where the top of the curve decodes to 16379, under white), plus 0.007 to 0.12% of
// the frame that was 83% or more but not clipped. Any color within 16 pixels caught about as many, but
// in a white patch whose green clips while red and blue sit near the threshold, it clipped red and blue
// in square patches, which Resolve's highlight recovery showed as pink and peach blocks. clip.clip_edges
// off leaves the decode as it is.
inline bool DecodeCineformFrame(const CineformClip& clip, const uint8_t* p, size_t n, ZrawFrame& fr, std::vector<uint16_t>& cfa, std::string& err)
{
    using namespace cineform_detail;
    CineformSample s;
    if (!ParseCineformSample(p, n, s) || !s.bayer()) { err = "not a CineForm RAW sample"; return false; }
    Lease lease;
    Decoder& dec = *lease.d;
    int w = 0, h = 0;
    if (!dec.Decode(p, n, s, w, h, err)) return false;

    const int depth = atoi(s.pair("RawBitDepth").c_str());
    const int bits = depth == 12 || depth == 14 ? depth : clip.bits, shift = 16 - bits;
    fr = ZrawFrame();
    fr.width = (uint32_t)w;
    fr.height = (uint32_t)h;
    fr.bitdepth_code = (uint32_t)(bits - 8) / 2;
    unsigned bl[4];
    const std::string blacks = s.pair("BlackLevel");   // "200 200 200 200", R Gr Gb B
    if (sscanf(blacks.c_str(), "%u %u %u %u", &bl[0], &bl[1], &bl[2], &bl[3]) == 4) for (int i = 0; i < 4; ++i) fr.black[i] = (uint16_t)bl[i];
    else for (auto& b : fr.black) b = clip.black;

    // White balance: the ISP's gains against green; AsShotNeutral is their inverse
    float g[4] = {};
    if (s.has_wbal) memcpy(g, s.wbal, sizeof g);
    else if (sscanf(s.pair("WhiteBalanceGains").c_str(), "%f %f %f %f", &g[0], &g[1], &g[2], &g[3]) == 4 && g[1] + g[2] > 0)
        { const float gm = (g[1] + g[2]) / 2; for (auto& v : g) v /= gm; }
    if (g[0] <= 0 || g[3] <= 0) { g[0] = clip.wb_r; g[3] = clip.wb_b; }
    fr.awb_g = 1 << 16;
    fr.awb_r = (uint32_t)std::lround(g[0] * 65536);
    fr.awb_b = (uint32_t)std::lround(g[3] * 65536);
    fr.kelvin = (int)num(s.pair("ColorTemperature"));
    if (fr.kelvin <= 0) fr.kelvin = (int)num(s.pair("WhiteBalanceKelvin"));
    if (fr.kelvin <= 0) fr.kelvin = clip.kelvin;
    const std::string model = s.pair("Model");   // "E2", "E2-F6"...; none on the first test clips, all E2
    fr.other_sensor = !model.empty() && model != "E2";
    fr.iso = num(s.pair("ISOExact"));   // the AE's gain as this frame was exposed
    if (s.has_colm)
    {
        fr.has_isp_matrix = true;
        for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) fr.isp_matrix[3 * r + c] = s.colm[4 * r + c];
    }

    cfa.resize(dec.out.size());
    const uint16_t* in = dec.out.data();
    const int round = 1 << (shift - 1);
    for (size_t i = 0; i < cfa.size(); ++i) cfa[i] = (uint16_t)std::min<int>((in[i] + round) >> shift, (1 << bits) - 1);

    if (!s.log90() || !clip.clip_edges) return true;
    const int black = (fr.black[0] + fr.black[1] + fr.black[2] + fr.black[3]) / 4, clipv = (1 << bits) - 2;
    // Tops: 99% of the range and up, the last few Log90 codes. Flat clipped areas also decode a step or
    // two under the top code (4087 in 12 bits) in blocks too far from any top to be reached otherwise
    const int topv = (int)std::ceil(black + 0.99 * (clipv - black));
    const uint32_t top = ((uint32_t)topv << shift) - round;   // in 16-bit decoder units
    const uint16_t thr = (uint16_t)(black + (s.quality >= 5 ? 0.93 : 0.90) * (clipv - black));
    // Each CFA color on its own: tops of that color within R photosites of it, as a sliding count down
    // each column (run), then across each row
    const int R = 16, pw = w / 2, ph = h / 2;
    std::vector<int> run(pw);
    for (int oy = 0; oy < 2; ++oy)
        for (int ox = 0; ox < 2; ++ox)
        {
            auto at = [&](int y, int x) { return (size_t)(2 * y + oy) * w + 2 * x + ox; };
            auto is_top = [&](int y, int x) { return y >= 0 && y < ph && in[at(y, x)] >= top; };
            std::fill(run.begin(), run.end(), 0);
            for (int x = 0; x < pw; ++x) for (int y = 0; y < R; ++y) run[x] += is_top(y, x);
            for (int y = 0; y < ph; ++y)
            {
                for (int x = 0; x < pw; ++x) run[x] += is_top(y + R, x) - is_top(y - R - 1, x);
                int across = 0;
                for (int x = 0; x < R && x < pw; ++x) across += run[x];
                for (int x = 0; x < pw; ++x)
                {
                    if (x + R < pw) across += run[x + R];
                    if (x - R - 1 >= 0) across -= run[x - R - 1];
                    uint16_t& v = cfa[at(y, x)];
                    if (across && v >= thr) v = (uint16_t)((1 << bits) - 1);
                }
            }
        }
    return true;
}
