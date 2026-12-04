// The camera's gyro, carried from a clip to its converted files so Gyroflow finds it with no setup.
// The E2 (with the gyro recorder) stores it one of two ways:
//  - a Z CAM metadata track in the MOV ('meta' handler, 'zcmd' sample entry), one protobuf ProductMeta
//    per video frame. Read the way telemetry-parser's zcam module reads it (src/zcam/mod.rs): readings
//    evenly spaced at the IMU rate inside each batch, the first reading at video time 0, readings that
//    repeat an earlier batch dropped, the orientation matrix turned into Gyroflow's axis string;
//  - a Gyroflow .gcsv next to the clip, under the clip's name or the name before ZRAW Studio's Tagger
//    added "ZRAW_".
// Either way the result is a .gcsv: Gyroflow reads <name>.gcsv for <name>.mov, and for an image
// sequence <name>_000000.dng it falls back to <name>.gcsv.
#pragma once
#include <array>
#include <cctype>
#include <cmath>
#include <iterator>
#include "movparse.hpp"

struct GyroLog
{
    std::string header;                                 // the .gcsv lines before the readings, column names included
    std::vector<std::pair<double, std::string>> rows;   // each reading: microseconds from the first video frame, its line
    bool from_track = false;                            // false: from the camera's .gcsv
};

namespace gyro_detail
{
    // Calls f(field, wire type, value, data) for each field of a protobuf message: value is the varint,
    // the fixed64 / fixed32 bits, or the length of a length-delimited field, which starts at data.
    template <class F> bool fields(const uint8_t* p, size_t n, F f)
    {
        const uint8_t* end = p + n;
        auto varint = [&](uint64_t& v) {
            v = 0;
            for (int s = 0; s < 64 && p < end; s += 7) { uint8_t b = *p++; v |= (uint64_t)(b & 0x7F) << s; if (!(b & 0x80)) return true; }
            return false;
        };
        while (p < end)
        {
            uint64_t key, v = 0;
            if (!varint(key)) return false;
            const uint8_t* data = p;
            switch (key & 7)
            {
            case 0: if (!varint(v)) return false; break;
            case 1: if (end - p < 8) return false; memcpy(&v, p, 8); p += 8; break;
            case 2: if (!varint(v) || v > (uint64_t)(end - p)) return false; data = p; p += v; break;
            case 5: { if (end - p < 4) return false; uint32_t w; memcpy(&w, p, 4); v = w; p += 4; break; }
            default: return false;
            }
            f((uint32_t)(key >> 3), (int)(key & 7), v, data);
        }
        return true;
    }

    inline float f32(uint64_t bits) { uint32_t w = (uint32_t)bits; float x; memcpy(&x, &w, 4); return x; }

    struct State
    {
        std::string product, lens;
        double rate = 0, scale = 0, readout_us = 0;
        int direction = 0;            // proto: top to bottom, bottom to top, right to left, left to right
        std::vector<float> matrix;    // ImuInfo.orientation_matrix, 9 values row-major
        bool started = false;
        double origin = 0, next = 0;  // first reading's time; earliest time the next reading may have (µs, camera clock)
    };

    // ClipMeta: product name, lens, readout, IMU rate, scale and orientation
    inline void clip_meta(const uint8_t* p, size_t n, State& s)
    {
        fields(p, n, [&](uint32_t f, int wt, uint64_t v, const uint8_t* d) {
            if (wt != 2) return;
            if (f == 1) fields(d, v, [&](uint32_t g, int w, uint64_t u, const uint8_t* e) { if (g == 6 && w == 2) s.product.assign((const char*)e, u); });
            else if (f == 2) fields(d, v, [&](uint32_t g, int w, uint64_t u, const uint8_t* e) { if (g == 1 && w == 2) s.lens.assign((const char*)e, u); });
            else if (f == 3) fields(d, v, [&](uint32_t g, int w, uint64_t u, const uint8_t*) {
                if (g == 5 && w == 5) s.readout_us = f32(u);
                else if (g == 6 && w == 0) s.direction = (int)u;
            });
            else if (f == 5)
            {
                std::vector<float> m;
                fields(d, v, [&](uint32_t g, int w, uint64_t u, const uint8_t* e) {
                    if (g == 1 && w == 5) s.rate = f32(u);
                    else if (g == 2 && w == 5) s.scale = f32(u);
                    else if (g == 6 && w == 5) m.push_back(f32(u));
                    else if (g == 6 && w == 2) for (uint64_t i = 0; i + 4 <= u; i += 4) { float x; memcpy(&x, e + i, 4); m.push_back(x); }
                });
                s.matrix = m;
            }
        });
    }

    // FrameMeta > FrameMetaOfIMU > IMUData: the batch's timestamp and its readings (gx, gy, gz in LSB)
    inline void frame_meta(const uint8_t* p, size_t n, uint64_t& ts, std::vector<float>& xyz)
    {
        fields(p, n, [&](uint32_t f, int wt, uint64_t v, const uint8_t* d) {
            if (f != 3 || wt != 2) return;
            fields(d, v, [&](uint32_t g, int w, uint64_t u, const uint8_t* e) {
                if (g != 1 || w != 2) return;
                fields(e, u, [&](uint32_t h, int x, uint64_t b, const uint8_t* q) {
                    if (h == 1 && x == 1) ts = b;
                    else if (h == 2 && x == 2)
                    {
                        float r[3] = {0, 0, 0};
                        fields(q, b, [&](uint32_t k, int y, uint64_t c, const uint8_t*) { if (k >= 1 && k <= 3 && y == 5) r[k - 1] = f32(c); });
                        xyz.insert(xyz.end(), r, r + 3);
                    }
                });
            });
        });
    }

    // Gyroflow's axis string for the orientation matrix (telemetry-parser's resolve_imu_orientation):
    // combined = C * transpose(M), C the fixed Z CAM-to-Gyroflow correction. A signed permutation gives
    // the string, uppercase for +; any other rotation is applied to the readings (rot) and gives "XYZ".
    inline std::string orientation(const std::vector<float>& m, double rot[9])
    {
        static const double C[9] = {0, -1, 0, -1, 0, 0, 0, 0, -1};
        for (int i = 0; i < 9; ++i) rot[i] = i % 4 == 0;
        if (m.size() != 9) return "XYZ";
        double c[9];
        for (int r = 0; r < 3; ++r)
            for (int k = 0; k < 3; ++k) c[r * 3 + k] = C[r * 3] * m[k * 3] + C[r * 3 + 1] * m[k * 3 + 1] + C[r * 3 + 2] * m[k * 3 + 2];
        std::string s;
        bool used[3] = {};
        for (int j = 0; j < 3; ++j)   // output axis j: one input axis, weight +-1
        {
            int n = 0, at = 0;
            for (int i = 0; i < 3; ++i) if (std::fabs(c[j * 3 + i]) >= 1e-3) { ++n; at = i; }
            const double v = c[j * 3 + at];
            if (n == 1 && std::fabs(std::fabs(v) - 1) < 1e-3 && !used[at]) { used[at] = true; s += (char)((v > 0 ? 'X' : 'x') + at); }
        }
        if (s.size() == 3) return s;
        memcpy(rot, c, sizeof c);
        return "XYZ";
    }

    inline std::string num(double v) { char b[32]; snprintf(b, sizeof b, "%.9g", v); return b; }
}

// The gyro in the clip's Z CAM metadata track, if it has one with readings
inline bool ReadGyroTrack(const std::filesystem::path& clip, GyroLog& out)
{
    using namespace movparse_detail;
    using namespace gyro_detail;
    std::vector<uint8_t> moov;
    std::string err;
    if (!LoadMoov(clip, moov, err)) return false;
    for (auto& trak : children(moov.data(), moov.size()))
    {
        if (memcmp(trak.type, "trak", 4)) continue;
        auto t = children(trak.body, trak.size);
        const Atom* mdia = find(t, "mdia");
        if (!mdia) continue;
        auto md = children(mdia->body, mdia->size);
        const Atom *hdlr = find(md, "hdlr"), *minf = find(md, "minf");
        if (!hdlr || !minf || hdlr->size < 12 || memcmp(hdlr->body + 8, "meta", 4)) continue;
        auto mi = children(minf->body, minf->size);
        const Atom* stbl = find(mi, "stbl");
        if (!stbl) continue;
        auto st = children(stbl->body, stbl->size);
        const Atom* stsd = find(st, "stsd");
        std::vector<uint64_t> offsets, sizes;
        if (!stsd || stsd->size < 16 || memcmp(stsd->body + 12, "zcmd", 4) || !SampleTable(st, offsets, sizes, err)) continue;

        std::ifstream f(clip, std::ios::binary);
        State s;
        double rot[9];
        std::vector<std::pair<double, std::array<float, 3>>> readings;   // camera-clock µs, raw LSB
        std::vector<uint8_t> buf;
        for (size_t i = 0; i < sizes.size(); ++i)
        {
            if (sizes[i] > (64u << 20)) return false;
            buf.resize((size_t)sizes[i]);
            if (!f.seekg((std::streamoff)offsets[i]) || !f.read((char*)buf.data(), buf.size())) return false;
            uint64_t ts = 0;
            std::vector<float> xyz;
            fields(buf.data(), buf.size(), [&](uint32_t fld, int wt, uint64_t v, const uint8_t* d) {
                if (wt != 2) return;
                if (fld == 1) clip_meta(d, v, s);
                else if (fld == 3) frame_meta(d, v, ts, xyz);
            });
            if (xyz.empty() || s.rate <= 0) continue;
            const double dt = 1e6 / s.rate, t0 = (double)ts;
            if (!s.started) { s.started = true; s.origin = t0; s.next = -INFINITY; }
            for (size_t k = 0; k < xyz.size() / 3; ++k)
            {
                const double tk = t0 + k * dt;
                if (tk < s.next) continue;
                readings.push_back({tk - s.origin, {xyz[3 * k], xyz[3 * k + 1], xyz[3 * k + 2]}});
            }
            s.next = t0 + (xyz.size() / 3 - 1) * dt + dt / 2;
        }
        if (readings.empty() || s.scale == 0) continue;

        static const char* dir[] = {"0", "1", "3", "2"};   // proto order to Gyroflow's (2 = left to right)
        const std::string orient = orientation(s.matrix, rot);
        std::string name = s.product.empty() ? "E2" : s.product;
        for (auto& c : name) if (c == ',' || c == '\n' || c == '\r') c = ' ';
        out = GyroLog();
        out.from_track = true;
        out.header = "GYROFLOW IMU LOG\nversion,1.3\nid," + name + "\norientation," + orient + "\nvendor,Z CAM\n";
        if (!s.lens.empty())
        {
            std::string lens = s.lens;
            for (auto& c : lens) if (c == ',' || c == '\n' || c == '\r') c = ' ';
            out.header += "lens_info," + lens + "\n";
        }
        out.header += "tscale,0.000001\ngscale," + num(s.scale * 3.14159265358979323846 / 180) + "\n";   // rad/s per LSB
        if (s.readout_us > 0) out.header += "frame_readout_time," + num(s.readout_us / 1000) + "\nframe_readout_direction," + dir[s.direction & 3] + "\n";
        out.header += "t,gx,gy,gz\n";
        for (auto& r : readings)
        {
            double g[3];
            for (int k = 0; k < 3; ++k) g[k] = rot[k * 3] * r.second[0] + rot[k * 3 + 1] * r.second[1] + rot[k * 3 + 2] * r.second[2];
            char line[96];
            snprintf(line, sizeof line, "%.0f,%s,%s,%s\n", r.first, num(g[0]).c_str(), num(g[1]).c_str(), num(g[2]).c_str());
            out.rows.push_back({r.first, line});
        }
        return true;
    }
    return false;
}

// The camera's .gcsv beside the clip: <name>.gcsv, or without the "ZRAW_" the Tagger adds
inline bool ReadGyroSidecar(const std::filesystem::path& clip, GyroLog& out)
{
    std::string stem = clip.stem().string();
    std::vector<std::filesystem::path> tries;
    for (const std::string& s : {stem, stem.compare(0, 5, "ZRAW_") ? std::string() : stem.substr(5)})
        if (!s.empty()) for (const char* ext : {".gcsv", ".GCSV"}) tries.push_back(clip.parent_path() / (s + ext));
    for (auto& p : tries)
    {
        std::ifstream f(p, std::ios::binary);
        std::string line;
        if (!f || !std::getline(f, line) || line.compare(0, 16, "GYROFLOW IMU LOG")) continue;
        out = GyroLog();
        double tscale = 0.001;   // the GCSV default
        bool rows = false;
        do
        {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!rows)
            {
                if (!line.compare(0, 7, "tscale,")) tscale = atof(line.c_str() + 7);
                out.header += line + "\n";
                rows = !line.compare(0, 2, "t,");
            }
            else if (!line.empty()) out.rows.push_back({atof(line.c_str()) * tscale * 1e6, line + "\n"});
        } while (std::getline(f, line));
        if (!out.rows.empty()) return true;
    }
    return false;
}

// The clip's gyro, the metadata track first
inline bool ReadGyro(const std::filesystem::path& clip, GyroLog& out) { return ReadGyroTrack(clip, out) || ReadGyroSidecar(clip, out); }

// Writes the readings up to end_us (the end of the last converted frame) as a .gcsv; the number written, -1 on error
inline long WriteGcsv(const std::filesystem::path& path, const GyroLog& g, double end_us)
{
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << g.header;
    long n = 0;
    for (auto& r : g.rows)
        if (r.first < end_us) { f << r.second; ++n; }
    f.close();
    return f ? n : -1;
}

namespace gyroflow_json
{
    // A parsed JSON value, enough to read Gyroflow's lens profiles; [b, e) is its text in the source
    struct Value
    {
        enum Type { Null, Bool, Number, String, Array, Object } type = Null;
        double number = 0;
        std::string text;                                     // String
        std::vector<Value> items;                             // Array
        std::vector<std::pair<std::string, Value>> members;   // Object
        size_t b = 0, e = 0;
        const Value* get(const char* key) const { for (auto& m : members) if (m.first == key) return &m.second; return nullptr; }
    };

    inline void skip(const std::string& s, size_t& p) { while (p < s.size() && isspace((unsigned char)s[p])) ++p; }

    inline bool parse_string(const std::string& s, size_t& p, std::string& out)
    {
        if (p >= s.size() || s[p] != '"') return false;
        for (++p; p < s.size(); ++p)
        {
            const char c = s[p];
            if (c == '"') { ++p; return true; }
            if (c != '\\') { out += c; continue; }
            if (++p >= s.size()) return false;
            switch (s[p])
            {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u':
                {
                    if (p + 4 >= s.size()) return false;
                    const unsigned cp = (unsigned)strtoul(s.substr(p + 1, 4).c_str(), nullptr, 16);
                    p += 4;
                    if (cp < 0x80) out += (char)cp;
                    else if (cp < 0x800) { out += (char)(0xC0 | cp >> 6); out += (char)(0x80 | (cp & 63)); }
                    else { out += (char)(0xE0 | cp >> 12); out += (char)(0x80 | (cp >> 6 & 63)); out += (char)(0x80 | (cp & 63)); }
                    break;
                }
                default: out += s[p];   // \" \\ \/
            }
        }
        return false;
    }

    inline bool parse(const std::string& s, size_t& p, Value& v, int depth = 0)
    {
        skip(s, p);
        if (p >= s.size() || depth > 64) return false;
        v.b = p;
        const char c = s[p];
        if (c == '{' || c == '[')
        {
            v.type = c == '{' ? Value::Object : Value::Array;
            const char close = c == '{' ? '}' : ']';
            ++p;
            skip(s, p);
            if (p < s.size() && s[p] == close) { v.e = ++p; return true; }
            for (;;)
            {
                std::string key;
                if (v.type == Value::Object)
                {
                    skip(s, p);
                    if (!parse_string(s, p, key)) return false;
                    skip(s, p);
                    if (p >= s.size() || s[p++] != ':') return false;
                }
                Value item;
                if (!parse(s, p, item, depth + 1)) return false;
                if (v.type == Value::Object) v.members.emplace_back(key, std::move(item));
                else v.items.push_back(std::move(item));
                skip(s, p);
                if (p < s.size() && s[p] == ',') { ++p; continue; }
                if (p < s.size() && s[p] == close) { v.e = ++p; return true; }
                return false;
            }
        }
        if (c == '"') { v.type = Value::String; if (!parse_string(s, p, v.text)) return false; v.e = p; return true; }
        if (!s.compare(p, 4, "null")) { v.e = p += 4; return true; }
        if (!s.compare(p, 4, "true")) { v.type = Value::Bool; v.number = 1; v.e = p += 4; return true; }
        if (!s.compare(p, 5, "false")) { v.type = Value::Bool; v.e = p += 5; return true; }
        char* end = nullptr;
        v.number = strtod(s.c_str() + p, &end);
        if (end == s.c_str() + p) return false;
        v.type = Value::Number;
        v.e = p = (size_t)(end - s.c_str());
        return true;
    }

    inline std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

    inline std::string quote(const std::string& s)
    {
        std::string out = "\"";
        for (char c : s) { if (c == '"' || c == '\\') out += '\\'; out += c; }
        return out + "\"";
    }

    // A calibration's camera matrix (9 numbers) and distortion coefficients; false if malformed
    inline bool params(const Value* v, std::vector<double>& cm, std::vector<double>& k)
    {
        const Value* m = v ? v->get("camera_matrix") : nullptr;
        const Value* d = v ? v->get("distortion_coeffs") : nullptr;
        if (!m || !d || m->items.size() != 3) return false;
        cm.clear(); k.clear();
        for (auto& row : m->items) { if (row.items.size() != 3) return false; for (auto& x : row.items) cm.push_back(x.number); }
        for (auto& x : d->items) k.push_back(x.number);
        return true;
    }
}

// The user's own calibration of the clip's lens, from the folder where Gyroflow keeps the profiles it
// calibrates (%LOCALAPPDATA%\Gyroflow\lens_profiles), as the calibration_data text of a project. It takes
// a profile whose camera brand is Z CAM, whose camera model is the clip's, whose lens name contains the
// clip's (case ignored), and whose frame has the clip's shape:
//  - a profile for one focal length, within 0.5 mm of the clip's (or with no focal length in it), as it is;
//  - a zoom profile ("interpolations": calibrations at several focal lengths, which Gyroflow blends by each
//    frame's focal length, and a DNG sequence carries none) cut down to the clip's focal length: the
//    calibration at it, or a straight-line blend of the two around it, as a fixed lens.
// Empty when nothing matches; `name` gets the profile's name.
inline std::string CalibratedLensProfile(const std::string& model, const std::string& lens, double focal_mm, uint32_t w, uint32_t h, std::string& name)
{
    using namespace gyroflow_json;
    const char* home = getenv("LOCALAPPDATA");
    if (!home || lens.empty() || !w || !h) return "";
    std::error_code ec;
    std::vector<std::filesystem::path> files;
    for (auto& e : std::filesystem::directory_iterator(std::filesystem::path(home) / "Gyroflow" / "lens_profiles", ec))
        if (e.path().extension() == ".json") files.push_back(e.path());
    std::sort(files.begin(), files.end());
    std::string best;
    bool best_exact = false;
    for (auto& file : files)
    {
        std::ifstream in(file, std::ios::binary);
        const std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        size_t p = 0;
        Value v;
        if (!parse(s, p, v) || v.type != Value::Object) continue;
        auto text = [&](const char* k) { const Value* x = v.get(k); return x ? lower(x->text) : std::string(); };
        const Value* dim = v.get("calib_dimension");
        const Value *cw = dim ? dim->get("w") : nullptr, *ch = dim ? dim->get("h") : nullptr;
        if (text("camera_brand") != "z cam" || text("camera_model") != lower(model) || text("lens_model").find(lower(lens)) == std::string::npos) continue;
        if (!cw || !ch || cw->number <= 0 || std::fabs(cw->number * h - ch->number * w) > 0.01 * w * h) continue;   // same shape; Gyroflow scales it to the frame

        // The calibration at the clip's focal length
        std::vector<double> cm, k;
        bool exact = true;
        const Value* interp = v.get("interpolations");
        const Value* fl = v.get("focal_length");
        if (interp && interp->type == Value::Object && !interp->members.empty() && focal_mm > 0)
        {
            std::vector<std::pair<double, const Value*>> at;
            for (auto& m : interp->members) at.emplace_back(atof(m.first.c_str()), &m.second);
            std::sort(at.begin(), at.end(), [](const std::pair<double, const Value*>& a, const std::pair<double, const Value*>& b) { return a.first < b.first; });
            if (focal_mm < at.front().first - 0.5 || focal_mm > at.back().first + 0.5) continue;
            size_t i = 0;
            while (i + 2 < at.size() && focal_mm > at[i + 1].first) ++i;
            std::vector<double> cm2, k2;
            const double f0 = at[i].first, f1 = at.size() > 1 ? at[i + 1].first : f0;
            const double t = f1 > f0 ? std::min(1.0, std::max(0.0, (focal_mm - f0) / (f1 - f0))) : 0.0;
            if (!params(at[i].second, cm, k) || (t > 0 && (!params(at[i + 1].second, cm2, k2) || k2.size() != k.size()))) continue;
            for (size_t j = 0; t > 0 && j < cm.size(); ++j) cm[j] += t * (cm2[j] - cm[j]);
            for (size_t j = 0; t > 0 && j < k.size(); ++j) k[j] += t * (k2[j] - k[j]);
            exact = false;
        }
        else if (fl && fl->type == Value::Number && focal_mm > 0 && std::fabs(fl->number - focal_mm) > 0.5) continue;

        // The profile with that calibration in place of its own, and no interpolations left to blend
        std::string out = "{";
        for (auto& m : v.members)
        {
            if (m.first == "interpolations" && !exact) continue;
            std::string val = s.substr(m.second.b, m.second.e - m.second.b);
            if (!exact && m.first == "focal_length") { char b[32]; snprintf(b, sizeof b, "%g", focal_mm); val = b; }
            if (!exact && m.first == "name") val = quote(m.second.text + ", at the clip's " + std::to_string((int)std::lround(focal_mm)) + " mm");
            if (!exact && m.first == "fisheye_params")
            {
                char b[64];
                val = "{ \"RMS_error\": 0.0, \"camera_matrix\": [";
                for (int r = 0; r < 3; ++r) { val += r ? ", [" : "["; for (int c = 0; c < 3; ++c) { snprintf(b, sizeof b, "%s%.17g", c ? ", " : "", cm[3 * r + c]); val += b; } val += "]"; }
                val += "], \"distortion_coeffs\": [";
                for (size_t j = 0; j < k.size(); ++j) { snprintf(b, sizeof b, "%s%.17g", j ? ", " : "", k[j]); val += b; }
                val += "] }";
            }
            out += (out.size() > 1 ? ", " : "") + quote(m.first) + ": " + val;
        }
        out += "}";
        // One made for this focal length beats a zoom profile's blend
        if (best.empty() || (exact && !best_exact))
        {
            best = out;
            best_exact = exact;
            const Value* n = v.get("name");
            name = n ? n->text : file.filename().string();
        }
    }
    return best;
}

// How many millimeters of the sensor a recorded frame of width w spans, for the pinhole lens below.
// E2: 17.3, the Four Thirds width, across the frame; that matches Gyroflow's two E2-M4 calibrations of an
// Olympus 12 mm at 3840x2160 (fx 2652 and 2683). E2-F6 (IMX410, 6064 photosites of 5.94 um): the modes
// read 6064, 5760 (6064 scaled by the VI), 3032 and 2020 wide span the whole 36.02 mm; other widths are
// crops at 5.94 um a photosite. `crop` is dsp_cineform's com.zcam.cineform.crop, "x,y WxH of WrxHr",
// when it cut the raw frame (Wr) down to w.
inline double FrameSpanMm(const std::string& model, uint32_t w, const std::string& crop)
{
    if (model.find("F6") == std::string::npos || !w) return 17.3;
    unsigned x, y, cw, ch, rw = 0, rh;
    if (sscanf(crop.c_str(), "%u,%u %ux%u of %ux%u", &x, &y, &cw, &ch, &rw, &rh) != 6 || !rw) rw = w;
    const double raw_mm = (rw == 6064 || rw == 5760 || rw == 3032 || rw == 2020) ? 36.02 : rw * 0.00594;
    return raw_mm * w / rw;
}

// A Gyroflow project for a DNG sequence, written as <first frame's name>.gyroflow beside it. Gyroflow's
// OpenFX plugin reads a clip's size, frame rate and length from the media file, and a DNG isn't one it
// reads (UnsupportedFormat), so in Resolve it can't stabilize a DNG sequence on its own. Before that it
// looks for <media file name>.gyroflow, both when the effect is applied and on "Load for current file";
// a project supplies those values (video_info), the motion data (gyro_source: the .gcsv) and the lens.
// The lens is the user's own calibration of it when Gyroflow has one (CalibratedLensProfile; `lens_name`
// gets its name), else a pinhole camera with no distortion at the clip's recorded focal length (focal_mm,
// 0 for none: then the project has no lens and the plugin's profile is used), at width / span_mm pixels
// per mm (FrameSpanMm). False if the file can't be written.
inline bool WriteGyroflowProject(const std::filesystem::path& path, const std::filesystem::path& first_frame, const std::filesystem::path& gcsv,
                                 const GyroLog& g, uint32_t w, uint32_t h, int frames, double fps, const std::string& model, const std::string& lens,
                                 double focal_mm, double span_mm, std::string& lens_name)
{
    const std::string calibrated = CalibratedLensProfile(model, lens, focal_mm, w, h, lens_name);
    auto str = [](const std::filesystem::path& p) {
        std::string s = p.generic_u8string(), out = "\"";
        for (char c : s) { if (c == '"' || c == '\\') out += '\\'; out += c; }
        return out + "\"";
    };
    double readout = 0;   // ms, from the .gcsv header
    const size_t at = g.header.find("frame_readout_time,");
    if (at != std::string::npos) readout = atof(g.header.c_str() + at + 19);
    char num[2048];
    std::string j = "{\n  \"title\": \"Gyroflow data file\",\n  \"version\": 3,\n  \"app_version\": \"ZRAW Studio\",\n";
    j += "  \"videofile\": " + str(first_frame) + ",\n";
    snprintf(num, sizeof num, "  \"image_sequence_start\": 0,\n  \"image_sequence_fps\": %.6f,\n", fps);
    j += num;
    snprintf(num, sizeof num, "  \"video_info\": { \"width\": %u, \"height\": %u, \"rotation\": 0.0, \"num_frames\": %d, \"fps\": %.6f, \"duration_ms\": %.3f },\n",
             w, h, frames, fps, frames * 1000.0 / fps);
    j += num;
    if (!calibrated.empty()) j += "  \"calibration_data\": " + calibrated + ",\n";
    else if (focal_mm > 0)
    {
        const double f = focal_mm * w / span_mm;
        snprintf(num, sizeof num,
                 "  \"calibration_data\": { \"name\": \"Z CAM %s, %g mm (pinhole from the clip's focal length)\", \"camera_brand\": \"Z CAM\", \"camera_model\": \"%s\",\n"
                 "    \"calibrator_version\": \"ZRAW Studio\", \"calib_dimension\": { \"w\": %u, \"h\": %u }, \"orig_dimension\": { \"w\": %u, \"h\": %u },\n"
                 "    \"input_horizontal_stretch\": 1.0, \"input_vertical_stretch\": 1.0, \"distortion_model\": \"opencv_standard\",\n"
                 "    \"fisheye_params\": { \"RMS_error\": 0.0, \"camera_matrix\": [[%.3f, 0.0, %.1f], [0.0, %.3f, %.1f], [0.0, 0.0, 1.0]], \"distortion_coeffs\": [0, 0, 0, 0, 0, 0, 0, 0] } },\n",
                 model.c_str(), focal_mm, model.c_str(), w, h, w, h, f, w / 2.0, f, h / 2.0);
        j += num;
    }
    if (readout > 0) { snprintf(num, sizeof num, "  \"stabilization\": { \"frame_readout_time\": %.3f },\n", readout); j += num; }
    // One sync point, offset 0 in mid-clip (key: video time in microseconds; value: ms). The .gcsv is already
    // in the video's time (0 = the first frame, the camera's timing fit applied), the way Gyroflow takes the
    // same data from a camera file's own track; without a sync point the plugin says "Not synced"
    snprintf(num, sizeof num, "  \"offsets\": { \"%lld\": 0.0 },\n", (long long)std::llround(frames * 500000.0 / fps));
    j += num;
    j += "  \"gyro_source\": { \"filepath\": " + str(gcsv) + " }\n}\n";
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << j;
    f.close();
    return (bool)f;
}
