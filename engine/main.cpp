// zrawdng: fast Z CAM ZRAW (true RAW) to CinemaDNG converter.
//
//   zrawdng convert <clip.MOV | folder>... -o <output folder> [--lossy ratio | --quality x [--min-ratio 2] [--max-ratio 8] | --lossless | --uncompressed [--pack]] [--cpu]
//                   [--scale half|quarter] [-j threads]
//       Writes <output>/<clip name>/<clip name>_<frame, 6 digits>.dng plus <clip name>.mov holding the
//       audio and timecode tracks (--zraw-parser-exact: zraw-parser's track_<t>_<frame>.dng names), and
//       <clip name>.gcsv for Gyroflow when the camera recorded its gyro (gyro.hpp).
//       CineForm RAW clips from the E2's DSP recorder convert the same way (cineform.hpp); the photosites
//       around their clipped areas are set to clip unless --keep-clip-edges is given.
//       By default the DNGs are Blackmagic-style lossy CinemaDNG at 3:1 (12-bit DCT JPEG tiles, the lossy
//       raw Resolve reads); --lossy ratio sets a different ratio (1.5 to 20) relative to 12-bit packed raw.
//       The DCT and rate control run on the GPU when there is one; --cpu keeps them on the CPU, and
//       --gpus 0,1 picks the GPUs by their `zrawdng gpuinfo` number (several share the frames).
//       HEVC ZRAW clips (firmware 0.94 and later, usually .ZRAW files) become <output>/<clip name>/<clip
//       name>.mov, the H.265 stream unscrambled without re-encoding, as zraw-parser does.
//       --lossless writes lossless-JPEG DNGs, byte-identical to zraw-parser's.
//       --uncompressed writes zraw-parser's uncompressed layout (packed samples plus zero padding);
//       --pack drops the padding, 25% smaller for 12-bit footage.
//       --delete-originals (EXPERIMENTAL, untested on real footage): after a clip converts with no errors
//       and every file checks out on disk, move the source clip to the Recycle Bin. Drives without a
//       Recycle Bin keep the clip unless --permanent is also given, which deletes it outright.
//
//   zrawdng play <clip.MOV> [--start frame] [--exposure stops] [--half] [-j threads]
//       Plays a 4K preview (debayered on the GPU), or with --half a CPU-rendered half-resolution
//       preview, in libmpv with audio and full seeking (needs libmpv-2.dll).
//
//   zrawdng hash <clip.MOV> <out.txt> [threads] [first] [count]
//       Decodes frames and writes one fingerprint per frame, same format as zraw-ref, for verification.
//
//   The Linux build (build.sh) runs on the CPU only and has no play, gpuinfo, --gpus, --denoise or
//   --delete-originals.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <io.h>
#include <fcntl.h>
static const char* const kNullFile = "NUL";
#else
#include <fcntl.h>
#include <strings.h>
#include <unistd.h>
#define _stricmp strcasecmp
static const char* const kNullFile = "/dev/null";
#endif
#include <mutex>
#include <thread>
#include <vector>
#include "mov.hpp"
#include "movparse.hpp"
#include "zraw.hpp"
#include "rownoise.hpp"
#include "dng.hpp"
#include "lossy.hpp"
#include "hevczraw.hpp"
#include "cineform.hpp"
#include "dngseq.hpp"
#include "gyro.hpp"
#include "delete_original.hpp"
#ifdef _WIN32   // playback and the GPU encoder and denoise
#include "preview.hpp"
#include "player.hpp"
#include "gpu_lossy.hpp"
#include "gpu_denoise.hpp"
#include "gpu_rownoise.hpp"
#else
namespace gpu_denoise { struct Store; struct Merger; }   // GPU denoise is Windows only; on Linux these stay null
#endif

namespace fs = std::filesystem;
using clk = std::chrono::steady_clock;

// zrawdng convert's options; the Windows build adds the GPU, denoise and Recycle Bin ones
static const char kConvertUsage[] =
    "zrawdng convert <clip.MOV | folder>... -o <output folder> [--lossy ratio | --quality x [--min-ratio 2] [--max-ratio 8] | --lossless | --uncompressed [--pack]]"
    " [--scale half|quarter] [-j threads] [--zcam-dng-color | --camera-color | --videosuite-color] [--row-noise] [--keep-clip-edges]"
#ifdef _WIN32
    " [--cpu] [--denoise [light|strong]] [--delete-originals [--permanent]]"
#endif
    "\n";

static double since(clk::time_point t) { return std::chrono::duration<double>(clk::now() - t).count(); }

static uint64_t fnv1a(const void* p, size_t n)
{
    uint64_t h = 1469598103934665603ull;
    auto b = (const uint8_t*)p;
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

// TinyMovFileLibrary prints every atom to stdout; zrawdng's own messages go to stderr.
static void silence_stdout()
{
    int nul = open(kNullFile, O_WRONLY);
    if (nul >= 0) { fflush(stdout); dup2(nul, 1); close(nul); }
}

static bool is_true_raw(const ZrawTrack& z) { return z.dng || (z.track_index >= 0 && (z.version == 0x12EA78D2 || z.cineform)); }

// The clip's ZRAW track, or else its CineForm RAW track (cineform.hpp); clip_edges: see CineformClip
static ZrawTrack find_track(const fs::path& clip, TinyMovFile& mov, bool clip_edges = true)
{
    ZrawTrack z = FindZrawTrack(mov);
    MovZraw m;
    auto cf = std::make_shared<CineformClip>();
    std::string err;
    if (z.track_index >= 0 || !OpenCineform(clip, m, *cf, err)) return z;
    cf->clip_edges = clip_edges;
    z.track_index = m.track_index;
    z.offsets = m.offsets;
    z.sizes = m.sizes;
    z.timescale = m.timescale;
    z.frame_duration = m.frame_duration;
    z.cineform = cf;
    return z;
}

// Parses and decodes one frame as read (data holds 16 bytes of padding); fr may point into data
static bool decode_frame(const ZrawTrack& z, const std::vector<uint8_t>& data, ZrawFrame& fr, std::vector<uint16_t>& cfa, std::string& err)
{
    if (data.size() <= 16) { err = "empty frame"; return false; }
    if (z.dng) return DecodeDngFrame(*z.dng, data, fr, cfa, err);
    if (z.cineform) return DecodeCineformFrame(*z.cineform, data.data(), data.size() - 16, fr, cfa, err);
    if (!ParseZrawFrame(data.data(), data.size() - 16, fr, err)) return false;
    cfa.resize((size_t)fr.width * fr.height);
    DecodeZrawFrame(fr, cfa.data());
    return true;
}

static bool read_frame(std::ifstream& f, const ZrawTrack& z, int i, std::vector<uint8_t>& data)
{
    data.assign((size_t)z.sizes[i] + 16, 0);   // zero padding for the decoder's 8-byte bit reads
    f.seekg((std::streamoff)z.offsets[i]);
    return (bool)f.read((char*)data.data(), (std::streamsize)z.sizes[i]);
}

#ifdef _WIN32
// Sequential frame reader using ReadFile directly; frames are stored back to back, so with the
// sequential-scan hint Windows reads ahead and the drive stays busy.
class FrameReader
{
    HANDLE h;
public:
    explicit FrameReader(const fs::path& p)
        : h(CreateFileW(p.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr)) {}
    ~FrameReader() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    bool read(uint64_t offset, uint64_t size, std::vector<uint8_t>& data)
    {
        if (h == INVALID_HANDLE_VALUE) return false;
        data.resize((size_t)size + 16);   // reused buffers: only the padding needs clearing
        memset(data.data() + size, 0, 16);   // zero padding for the decoder's 8-byte bit reads
        LARGE_INTEGER pos; pos.QuadPart = (LONGLONG)offset;
        if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) return false;
        DWORD got = 0;
        return ReadFile(h, data.data(), (DWORD)size, &got, nullptr) && got == size;
    }
};
#else
// The same with pread, and the sequential hint so Linux reads ahead
class FrameReader
{
    PosixFile f;
public:
    explicit FrameReader(const fs::path& p) : f(p) { f.sequential(); }
    bool read(uint64_t offset, uint64_t size, std::vector<uint8_t>& data)
    {
        if (!f.ok()) return false;
        data.resize((size_t)size + 16);
        memset(data.data() + size, 0, 16);
        return f.read_at(offset, data.data(), (size_t)size);
    }
};
#endif

// Frame i's bytes plus 16 of zero padding: from the clip's file, or a recorder DNG's own file
static bool read_at(FrameReader& f, const ZrawTrack& z, int i, std::vector<uint8_t>& data)
{
    if (z.dng) return dngseq_detail::ReadWhole(z.dng->files[i], data);
    return f.read(z.offsets[i], z.sizes[i], data);
}

// A folder of recorder DNGs as a track: one "sample" per file
static ZrawTrack dng_track(const fs::path& dir, std::string& err)
{
    ZrawTrack z;
    auto seq = std::make_shared<DngSeq>();
    if (!OpenDngSequence(dir, *seq, err)) return z;
    z.offsets.assign(seq->files.size(), 0);
    z.sizes.assign(seq->files.size(), 0);
    z.timescale = seq->fps_num ? seq->fps_num : 30000;
    z.frame_duration = seq->fps_den ? seq->fps_den : 1001;
    z.dng = seq;
    return z;
}

// Small blocking queue between the disk reader and the workers.
template <class T> class Queue
{
    std::deque<T> q;
    std::mutex m;
    std::condition_variable cv;
    size_t cap;
    bool closed = false;
public:
    explicit Queue(size_t c) : cap(c) {}
    void push(T v) { std::unique_lock<std::mutex> l(m); cv.wait(l, [&] { return q.size() < cap; }); q.push_back(std::move(v)); cv.notify_all(); }
    bool pop(T& v) { std::unique_lock<std::mutex> l(m); cv.wait(l, [&] { return !q.empty() || closed; }); if (q.empty()) return false; v = std::move(q.front()); q.pop_front(); cv.notify_all(); return true; }
    void close() { std::lock_guard<std::mutex> l(m); closed = true; cv.notify_all(); }
};

struct Options { fs::path out; DngStorage storage = DngStorage::LosslessJpeg; bool pack = false; int max_frames = 0; bool no_write = false;
                 DngScale scale = DngScale::Full; int threads = (int)std::thread::hardware_concurrency();
                 bool delete_originals = false, delete_permanently = false;   // delete_*: EXPERIMENTAL, see delete_original.hpp
                 double lossy = 3.0;    // > 0: Blackmagic-style lossy CinemaDNG at this ratio (lossy.hpp), the default
                 double quality = 0;    // > 0: lossy at fixed quality, coding error at most this x the sensor noise
                 double min_ratio = 2, max_ratio = 8;   // fixed quality: the ratio caps per frame
                 bool denoise = false;  // temporal raw denoise on the GPU before encoding (gpu_denoise.hpp)
                 bool rows = false;     // --row-noise: remove the per-row readout offsets after decoding (rownoise.hpp)
                 bool gpu = true;       // lossy DCT and rate control on the GPU when one is available (gpu_lossy.hpp)
#ifdef _WIN32
                 gpu_denoise::Settings dn;                // its strength (--denoise light | strong, --denoise-settings r,t,s)
                 gpu_lossy::Device* dn_device = nullptr;  // the GPU it runs on (filled by cmd_convert)
                 std::vector<gpu_lossy::Device*> gpus;   // the GPUs in use; workers take turns (filled by cmd_convert)
                 gpu_lossy::Device* rows_device = nullptr;   // --row-noise on this GPU (gpu_rownoise.hpp); none: on the CPU
#endif
                 ColorSource color = ColorSource::Ours;    // ZRAW Studio's fitted matrices; the alternatives are --zcam-dng-color (alias --zraw-parser-color), --camera-color and --videosuite-color (camera_color.hpp)
                 bool exact = false;          // --zraw-parser-exact: zraw-parser's WhiteLevel too, for byte comparisons
                 bool clip_edges = true;      // CineForm RAW: ringing at the edges of clipped areas set to clip; off: --keep-clip-edges
                 bool progress = false; };   // --progress: tab-separated "@" lines on stderr for GUIs (see cmd_convert)

// --row-noise: on the GPU when there is one, else (or if it fails) on the CPU
static void remove_rows(const Options& o, ZrawFrame& f, uint16_t* cfa, uint64_t seed)
{
#ifdef _WIN32
    if (o.rows_device && gpu_rownoise::Remove(*o.rows_device, f, cfa, seed, o.lossy <= 0)) return;
#endif
    RemoveRowNoise(f, cfa, seed, o.lossy <= 0);   // lossless and uncompressed keep 12-bit frames 12-bit
}

static int halvings(const Options& o) { return o.scale == DngScale::Half ? 1 : o.scale == DngScale::Quarter ? 2 : 0; }

// Lossy CinemaDNG for one frame, after the optional downscale (same as WriteDng does for the other modes).
// quality_scale > 0: the clip's fixed-quality scale (quality_scale below).
static bool write_lossy(const std::string& path, const ZrawFrame& f, std::vector<uint16_t>& cfa, const Options& o,
                        const ZrawTrack& z, lossy::RateState& rate, std::string& err, uint64_t* written, lossy::Backend* backend,
                        double quality_scale, const ClipTimecode* tc, const ClipShot* shot, int index, const RawTag* bad_pixels)
{
    ZrawFrame g = f;
    for (int i = 0; i < halvings(o); ++i)
        cfa = DownscaleRawTwice(cfa, g.width, g.height);
    lossy::Options lo;
    lo.bad_pixels = bad_pixels;
    lo.ratio = o.lossy;
    lo.quality_scale = quality_scale;
    lo.min_ratio = o.min_ratio;
    lo.max_ratio = o.max_ratio;
    lo.fps_num = z.timescale;
    lo.fps_den = z.frame_duration;
    lo.tc = tc;
    lo.shot = shot;
    lo.frame = (uint32_t)index;
    DngColor color;
    if (FrameDngColor(f, o.color, color)) lo.color = &color;   // else zraw-parser's fixed matrices
    if (lossy::WriteLossyDng(path, g, cfa.data(), lo, rate, err, written, nullptr, backend)) return true;
    if (!backend) return false;
    fprintf(stderr, "%s: %s, redone on the CPU\n", fs::path(path).filename().string().c_str(), err.c_str());   // GPU hiccup: this frame on the CPU
    return lossy::WriteLossyDng(path, g, cfa.data(), lo, rate, err, written);
}

static bool skip_clip(const fs::path& clip, const Options& o, const char* why)
{
    if (o.progress) fprintf(stderr, "@skip\t%s\t%s\n", clip.string().c_str(), why);
    else fprintf(stderr, "skip %s: %s\n", clip.filename().string().c_str(), why);
    return true;
}

// The clip's gyro (gyro.hpp) as a .gcsv beside the converted files, for Gyroflow: the readings up to
// end_us, the end of the last converted frame. An HEVC .mov keeps the clip's gyro track itself, so for
// HEVC clips (track_kept) only the camera's .gcsv is copied. True when the .gcsv was written; g holds the gyro.
static bool write_gyro(const fs::path& clip, const fs::path& out, double end_us, const Options& o, GyroLog& g, bool track_kept = false)
{
    if (o.no_write || (track_kept && ReadGyroTrack(clip, g)) || !ReadGyro(clip, g)) return false;
    const long n = WriteGcsv(out, g, end_us);
    if (n < 0) fprintf(stderr, "could not write %s\n", out.string().c_str());
    else fprintf(stderr, "gyro for Gyroflow: %ld readings in %s\n", n, out.filename().string().c_str());
    return n >= 0;
}

// HEVC ZRAW: one H.265 .mov in <output>/<clip name>/, same protocol lines as the DNG path
static bool convert_hevc_clip(const fs::path& clip, TinyMovFile& mov, const ZrawTrack& z, const Options& o)
{
    if (z.scheme != 1) return skip_clip(clip, o, "unrecognized HEVC ZRAW variant");
    std::string name = clip.stem().string();
    fs::path dir = o.out / name;
    std::error_code ec;
    if (!o.no_write) fs::create_directories(dir, ec);
    if (ec) { fprintf(stderr, "cannot create %s: %s\n", dir.string().c_str(), ec.message().c_str()); return false; }
    const fs::path out = dir / (name + ".mov");
    const int count = (int)z.offsets.size();   // chunks, one frame each in Z CAM files
    if (o.progress) fprintf(stderr, "@clip\t%s\t%d\t%s\n", clip.string().c_str(), count, dir.string().c_str());
    else fprintf(stderr, "%s: HEVC, %d frames -> %s\n", clip.filename().string().c_str(), count, out.string().c_str());

    const uint64_t clip_size = fs::file_size(clip, ec);   // for --delete-originals
    // The same descrambled file the player streams (hevczraw.hpp): real frame sizes and a keyframe
    // table, so editors seek properly (the camera's own stss lists no keyframes)
    auto t0 = clk::now(), last = t0;
    int frames = 0;
    HevcZraw hz;
    std::string err;
    bool ok = hz.Open(clip, err);
    if (!ok) fprintf(stderr, "%s: %s\n", clip.filename().string().c_str(), err.c_str());
#ifdef _WIN32
    FILE* f = ok ? _wfopen(o.no_write ? L"NUL" : out.wstring().c_str(), L"wb") : nullptr;   // --no-write: stream everything, keep nothing
#else
    FILE* f = ok ? fopen(o.no_write ? kNullFile : out.c_str(), "wb") : nullptr;
#endif
    ok = f != nullptr;
    std::vector<uint8_t> buf(8u << 20);
    for (uint64_t pos = 0; ok && pos < hz.Size();)
    {
        size_t n = hz.Read(pos, buf.data(), buf.size());
        ok = n && fwrite(buf.data(), 1, n, f) == n;
        pos += n;
        frames = (int)(pos * count / hz.Size());   // progress by bytes, close enough per frame
        if (since(last) < 0.25 && frames < count) continue;
        last = clk::now();
        if (o.progress) fprintf(stderr, "@progress\t%d\t%d\t%.1f\n", frames, count, frames / since(t0));
        else fprintf(stderr, "\r  %d/%d frames  %.1f fps   ", frames, count, frames / since(t0));
    }
    if (f && fclose(f)) ok = false;
    double secs = since(t0);
    ok = ok && frames == count;
    if (!ok) fprintf(stderr, "%s: writing %s failed after %d of %d frames\n", clip.filename().string().c_str(), out.string().c_str(), frames, count);
    else if (!o.progress) fprintf(stderr, "\r  %d frames in %.1f s, H.265 copied without re-encoding\n", count, secs);
    GyroLog gyro;
    if (ok) write_gyro(clip, dir / (name + ".gcsv"), INFINITY, o, gyro, true);
    // EXPERIMENTAL, as for RAW clips. The .mov on disk must hold every byte streamed into it; then
    // DeleteOriginalAfterConversion checks the flush and the unchanged source size before deleting.
    if (o.delete_originals)
    {
        const uint64_t got = fs::file_size(out, ec);
        std::string msg;
        if (!ok || o.no_write) fprintf(stderr, "  kept original: conversion incomplete\n");
        else if (ec || got != hz.Size()) fprintf(stderr, "  kept original: the .mov on disk differs in size from what was written\n");
        else
        {
            DeleteOriginalAfterConversion(clip, out, {out}, {got}, clip_size, o.delete_permanently, msg);
            fprintf(stderr, "  %s\n", msg.c_str());
        }
    }
    if (o.progress) fprintf(stderr, "@done\t%s\t%d\t%d\t%.1f\t%.1f\n", clip.string().c_str(), ok ? 1 : 0, ok ? 0 : count - frames, secs, frames / secs);
    return ok;
}

// The clip's recorded ISO, 0 when it has none (the E2 records it once per clip)
static double clip_iso(const fs::path& clip, const ZrawTrack& z)
{
    if (z.dng) return z.dng->shot.iso;
    for (auto& kv : ReadClipMeta(clip))
        if (kv.first == "iso" && atof(kv.second.c_str()) > 0) return atof(kv.second.c_str());
    return 0;
}

// The clip's camera ("E2", "E2-F6"...), which picks the noise model (lossy::CameraNoise); "E2" when it doesn't say
static std::string clip_model(const fs::path& clip, const ZrawTrack& z)
{
    if (z.dng) return z.dng->shot.model.empty() ? "E2" : z.dng->shot.model;
    for (auto& kv : ReadClipMeta(clip))
        if ((kv.first == "CameraModel" || kv.first == "com.apple.quicktime.model") && !kv.second.empty()) return kv.second;
    return "E2";
}

// The clip's bit depth from its first frame's header (12, or 14 in the E2's 14-bit mode); 12 if unreadable
static int clip_bits(const fs::path& clip, const ZrawTrack& z)
{
    if (z.cineform) return z.cineform->bits;
    if (z.dng) return z.dng->bits;
    FrameReader f(clip);
    std::vector<uint8_t> data;
    ZrawFrame fr;
    std::string err;
    return !z.offsets.empty() && f.read(z.offsets[0], z.sizes[0], data) && ParseZrawFrame(data.data(), data.size() - 16, fr, err) ? fr.bits() : 12;
}

#ifdef _WIN32
// Denoise: the frames merged into frame k (k - radius .. k + radius, those inside the clip)
static std::vector<int> dn_window(int k, int count, int r)
{
    std::vector<int> v;
    for (int m = std::max(0, k - r); m <= std::min(count - 1, k + r); ++m) v.push_back(m);
    return v;
}

// Denoises one frame, decoding its whole window itself. Used by fixed-quality calibration, which runs
// before the clip's pipeline, so the Store's first slots are free. `fr` points into one of `data`.
static bool denoise_frame_standalone(const fs::path& clip, const ZrawTrack& z, int count, int k, const Options& o, const lossy::Noise& nz,
                                     gpu_denoise::Store& st, gpu_denoise::Merger& mg, std::vector<uint16_t>& out, ZrawFrame& fr,
                                     std::vector<std::vector<uint8_t>>& data)
{
    const auto win = dn_window(k, count, o.dn.radius);
    const int n = (int)win.size();
    data.assign(n, {});
    std::vector<ZrawFrame> frs(n);
    std::vector<std::vector<uint16_t>> cfas(n);
    std::vector<char> ok(n, 0);
    std::vector<std::thread> ts;
    for (int i = 0; i < n; ++i)
        ts.emplace_back([&, i] {
            FrameReader f(clip);
            std::string err;
            if (!read_at(f, z, win[i], data[i]) || !decode_frame(z, data[i], frs[i], cfas[i], err)) return;
            if (frs[i].width != st.W || frs[i].height != st.H) return;
            if (o.rows) remove_rows(o, frs[i], cfas[i].data(), (uint64_t)win[i]);
            ok[i] = 1;
        });
    for (auto& t : ts) t.join();
    const int ref = (int)(std::find(win.begin(), win.end(), k) - win.begin());
    if (!ok[ref]) return false;
    std::vector<uint32_t> slots;
    std::vector<std::pair<int, int>> offs;
    int refpos = 0;
    for (int i = 0; i < n; ++i)
    {
        if (!ok[i]) continue;
        if (i == ref) refpos = (int)slots.size();
        st.Upload((uint32_t)slots.size(), cfas[i].data());
        offs.push_back(i == ref ? std::make_pair(0, 0) : gpu_denoise::Align(cfas[ref].data(), cfas[i].data(), (int)st.W, (int)st.H));
        slots.push_back((uint32_t)slots.size());
    }
    fr = frs[ref];
    out.resize(cfas[ref].size());
    const double black = (fr.black[0] + fr.black[1] + fr.black[2] + fr.black[3]) / 4.0;
    return mg.Run(slots, offs, refpos, black, nz.a, nz.floor2, fr.bits(), o.dn, out.data());
}
#endif

// Fixed quality: the clip's quantization scale. The CPU measures frames spread through the clip.
// The whole clip uses the strictest scale that keeps every sampled frame within o.quality x the
// noise, so the grain stays constant from frame to frame. The noise model comes from the clip's
// recorded ISO (the E2 records it once per clip). With denoise (st, mg), the sample frames are
// denoised first while the target stays the original noise, which is where denoising saves size.
// Returns 0 when nothing could be measured.
static double quality_scale(const fs::path& clip, const ZrawTrack& z, int count, const Options& o,
                            gpu_denoise::Store* st = nullptr, gpu_denoise::Merger* mg = nullptr)
{
    const double iso = clip_iso(clip, z);
    const bool f6 = clip_model(clip, z) == "E2-F6";
    const std::string iso_text = (f6 ? "F6 noise model, ISO " : "E2 noise model, ISO ") +
                                 (iso > 0 ? std::to_string((int)iso) : f6 ? "unknown (using ISO 400's noise, the strictest)" : "unknown (using ISO 500's noise, the strictest)");
    const lossy::Noise nz = lossy::CameraNoise(clip_model(clip, z), iso, clip_bits(clip, z));
    const double var_scale = std::pow(0.25, halvings(o));   // a 2x2 average quarters the noise variance
    const int n = std::min(8, count);
    std::vector<double> s(n, 0);
    std::atomic<int> next(0);
    std::vector<std::thread> ts;
    std::mutex dn_m;   // the calibration's denoising shares one Store and Merger
    for (int t = 0; t < std::min(n, o.threads); ++t)
        ts.emplace_back([&] {
            FrameReader f(clip);
            std::vector<uint8_t> data;
            std::vector<std::vector<uint8_t>> window;
            std::vector<uint16_t> cfa;
            lossy::Coefficients co;
            lossy::NoiseMap w;
            for (int i; (i = next++) < n;)
            {
                const int k = (int)((2 * i + 1) * (int64_t)count / (2 * n));
                ZrawFrame fr;
                std::string err;
                if (st)
                {
#ifdef _WIN32
                    std::lock_guard<std::mutex> l(dn_m);
                    if (!denoise_frame_standalone(clip, z, count, k, o, nz, *st, *mg, cfa, fr, window)) continue;
#endif
                }
                else
                {
                    if (!read_at(f, z, k, data) || !decode_frame(z, data, fr, cfa, err)) continue;
                    if (o.rows) remove_rows(o, fr, cfa.data(), (uint64_t)k);
                }
                uint32_t W = fr.width, H = fr.height;
                for (int h = 0; h < halvings(o); ++h) cfa = DownscaleRawTwice(cfa, W, H);
                lossy::Transform(cfa.data(), (int)W, (int)H, fr.bits(), co);
                lossy::NoiseWeights(co, nz, lossy::Black12(fr), var_scale, w);
                s[i] = lossy::ScaleForQuality(co, w, o.quality);
            }
        });
    for (auto& t : ts) t.join();
    double best = 0;
    for (double v : s) if (v > 0 && (best == 0 || v < best)) best = v;
    if (best > 0) fprintf(stderr, "fixed quality %.2f x noise, %s: scale %.2f from %d %sframes\n", o.quality, iso_text.c_str(), best, n, st ? "denoised " : "");
    else fprintf(stderr, "fixed quality: no frame could be measured, using %.1f:1 instead\n", o.lossy);
    return best;
}

static bool convert_clip(const fs::path& clip, const Options& o)
{
    // Construct in place, as zraw-parser does: copying a TinyMovFile breaks the later SaveMovFile.
    // A folder is a recorder DNG sequence (dngseq.hpp); it has no MOV for the audio and timecode sidecar
    std::error_code same_ec;
    const bool dng_dir = fs::is_directory(clip, same_ec);
    TinyMovFileReader mov_reader;
    TinyMovFile mov = dng_dir ? TinyMovFile() : mov_reader.OpenMovFile(clip.string());
    std::string open_err;
    auto z = dng_dir ? dng_track(clip, open_err) : find_track(clip, mov, o.clip_edges);
    if (dng_dir && !z.dng) return skip_clip(clip, o, open_err.c_str());
    // Both paths end by writing <output>/<stem>/<stem>.mov; if that is the clip itself, it would be truncated.
    // A DNG folder's output folder must not be the folder itself: its frames carry the same names.
    const std::string stem = dng_dir ? clip.filename().string() : clip.stem().string();
    if (fs::equivalent(clip, o.out / stem / (stem + ".mov"), same_ec)) return skip_clip(clip, o, "the output would overwrite the clip");
    if (dng_dir && fs::equivalent(clip, o.out / stem, same_ec)) return skip_clip(clip, o, "the output folder is the DNG folder itself");
    if (z.dng && z.dng->missing) fprintf(stderr, "%s: %d frame number%s missing from the sequence; the frames are converted in order without them\n",
                                         stem.c_str(), z.dng->missing, z.dng->missing == 1 ? " is" : "s are");
    if (z.track_index >= 0 && z.version == 0x45A32DEF) return convert_hevc_clip(clip, mov, z, o);
    if (!is_true_raw(z)) return skip_clip(clip, o, "not a ZRAW clip");

    std::string name = stem;
    fs::path dir = o.out / name;
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) { fprintf(stderr, "cannot create %s: %s\n", dir.string().c_str(), ec.message().c_str()); return false; }

    const int count = o.max_frames > 0 && o.max_frames < (int)z.sizes.size() ? o.max_frames : (int)z.sizes.size();
    if (o.progress) fprintf(stderr, "@clip\t%s\t%d\t%s\n", clip.string().c_str(), count, dir.string().c_str());
    else fprintf(stderr, "%s: %d frames -> %s\n", clip.filename().string().c_str(), count, dir.string().c_str());
    // Denoise: a GPU frame store and a few merge contexts for this clip's frame size (z.width/height are
    // the clip's; every frame is checked against them)
    // Kept across clips of the same frame size, since compiling the shaders and reserving about 1 GB
    // of GPU buffers costs about a second per clip. Clips convert one at a time.
    gpu_denoise::Store* st = nullptr;
    std::vector<gpu_denoise::Merger*> mergers;
#ifdef _WIN32
    static std::unique_ptr<gpu_denoise::Store> st_cache;
    static std::vector<std::unique_ptr<gpu_denoise::Merger>> mergers_cache;
    const int dn_r = o.dn.radius;
    const std::string dn_model = clip_model(clip, z);
    const int dn_bits = clip_bits(clip, z);
    const lossy::Noise dn_noise = lossy::CameraNoise(dn_model, clip_iso(clip, z), dn_bits);
    if (o.denoise && o.dn_device && count > 0)
    {
        uint32_t fw = 0, fh = 0;
        {
            FrameReader f(clip);
            std::vector<uint8_t> data;
            std::vector<uint16_t> cfa;
            ZrawFrame fr;
            std::string err;
            if (read_at(f, z, 0, data) && (z.cineform || z.dng ? decode_frame(z, data, fr, cfa, err) : ParseZrawFrame(data.data(), data.size() - 16, fr, err))) { fw = fr.width; fh = fr.height; }
        }
        const uint32_t slots = (uint32_t)(o.threads + 4 * dn_r + 8);
        if (!st_cache || &st_cache->g != o.dn_device || st_cache->W != fw || st_cache->H != fh || st_cache->slots != slots)
        {
            mergers_cache.clear();
            st_cache.reset();
            st_cache = std::make_unique<gpu_denoise::Store>(*o.dn_device, fw, fh, slots);
            for (int i = 0; i < std::min(3, o.threads) && st_cache->ok(); ++i)
            {
                mergers_cache.push_back(std::make_unique<gpu_denoise::Merger>(*st_cache));
                if (!mergers_cache.back()->ok()) { mergers_cache.pop_back(); break; }
            }
        }
        st = st_cache.get();
        for (auto& m : mergers_cache) mergers.push_back(m.get());
        if (!st->ok() || mergers.empty())
        {
            fprintf(stderr, "denoise unavailable (%s): converting this clip without it\n", st->ok() ? "not enough GPU memory" : st->error.c_str());
            st = nullptr;
            mergers.clear();
            mergers_cache.clear();
            st_cache.reset();
        }
        else fprintf(stderr, "denoise: %d frames per merge (temporal %.1f, spatial %.2f), %s noise model at ISO %.0f%s\n", 2 * dn_r + 1, o.dn.temporal, o.dn.spatial,
                     dn_model == "E2-F6" ? "F6" : "E2", clip_iso(clip, z), z.cineform || z.dng ? ", or each frame's own ISO where it records one" : "");
    }
#endif
    const bool dn = st != nullptr;
    const double qscale = o.lossy > 0 && o.quality > 0 ? quality_scale(clip, z, count, o, st, dn ? mergers[0] : nullptr) : 0;

    // The camera's start timecode, written into every DNG (frame i gets start + i)
    const ClipTimecode tc = z.dng ? z.dng->tc : ReadTimecode(clip);
    const ClipShot shot = z.dng ? z.dng->shot : ReadClipShot(clip, z.timescale, z.frame_duration);   // lens, f-number, ISO, shutter, for every DNG
    if (tc.ok && !o.progress && !o.exact)
    {
        uint8_t b[8];
        TimecodeBytes(tc, 0, b);
        fprintf(stderr, "timecode %02x:%02x:%02x:%02x%s, reel %s\n", b[3], b[2], b[1], b[0] & 0x3F, tc.drop ? " drop-frame" : "", tc.reel.empty() ? "none" : tc.reel.c_str());
    }
    // The camera's bad pixel list, for every DNG as a FixBadPixelsList opcode (movparse.hpp): ZRAW keeps it in
    // frame 0's 'dpc ' block, CineForm RAW in the first sample's BADP. Not at half or quarter size, where
    // the photosites no longer line up, and not in zraw-parser's exact bytes.
    // Frame 0 also gives the frame size, for the Gyroflow project at the end.
    RawTag bad_pixels{51008, 7, 0, {}};
    uint32_t frame_w = z.cineform ? z.cineform->width : z.dng ? z.dng->width : 0, frame_h = z.cineform ? z.cineform->height : z.dng ? z.dng->height : 0;
    std::vector<uint32_t> defects = z.cineform ? z.cineform->bad_pixels : std::vector<uint32_t>();
    uint32_t frame_phase = 0;
    if (!z.cineform && !z.dng && !z.offsets.empty())
    {
        FrameReader f(clip);
        std::vector<uint8_t> data;
        ZrawFrame fr;
        std::string err;
        if (f.read(z.offsets[0], z.sizes[0], data) && ParseZrawFrame(data.data(), data.size() - 16, fr, err))
        {
            frame_w = fr.width; frame_h = fr.height; frame_phase = (uint32_t)fr.cfa_phase();
            defects = CameraDefects(fr);
        }
    }
    if (!o.exact && o.scale == DngScale::Full)
    {
        bad_pixels = z.dng ? z.dng->bad_pixels : BadPixelOpcodes(defects, frame_w, frame_h, frame_phase);   // a recorder DNG's list as recorded
        if (!o.progress && bad_pixels.count) fprintf(stderr, "bad pixels: %u from the camera's list, marked in every DNG\n", (bad_pixels.count - 32) / 8);
    }
    // For --delete-originals: each frame's output path, the bytes written for it, and the source clip's size before conversion
    std::vector<fs::path> dngs(count);
    // Frames are named after the clip, <clip name>_000000.dng on, as Blackmagic's cameras do, so Resolve
    // lists the sequence under the clip's name. --zraw-parser-exact keeps zraw-parser's track_<t>_<frame>.dng.
    for (int i = 0; i < count; ++i)
    {
        char num[16];
        snprintf(num, sizeof num, "_%06d.dng", i);
        dngs[i] = o.exact ? dir / ("track_" + std::to_string(z.track_index) + "_" + std::to_string(i) + ".dng") : dir / (dir.filename().string() + num);
    }
    // Converting over an earlier conversion: its frames that this run won't rewrite are removed, or Resolve
    // would read them as part of the sequence (the old track_<t>_<frame>.dng names next to the new ones,
    // or more frames than this run writes). Only files named the way zrawdng names frames are touched.
    if (!o.no_write)
    {
        std::set<std::string> mine;
        for (auto& p : dngs) mine.insert(p.filename().string());
        auto ours = [&](const std::string& f) {
            auto digits = [&](size_t a, size_t b) { return b > a && std::all_of(f.begin() + a, f.begin() + b, [](char c) { return c >= '0' && c <= '9'; }); };
            if (f.size() < 5 || f.compare(f.size() - 4, 4, ".dng")) return false;
            const size_t end = f.size() - 4;
            if (!f.compare(0, 6, "track_")) { size_t u = f.find('_', 6); return u != std::string::npos && digits(6, u) && digits(u + 1, end); }
            return f.size() == name.size() + 11 && !f.compare(0, name.size() + 1, name + "_") && digits(name.size() + 1, end);
        };
        int removed = 0;
        for (auto& e : fs::directory_iterator(dir, ec))
        {
            const std::string f = e.path().filename().string();
            std::error_code rec;
            if (e.is_regular_file(rec) && ours(f) && !mine.count(f) && fs::remove(e.path(), rec)) ++removed;
        }
        if (removed && !o.progress) fprintf(stderr, "removed %d frame%s of an earlier conversion\n", removed, removed == 1 ? "" : "s");
    }
    std::vector<uint64_t> written(count, 0);
    const uint64_t clip_size = dng_dir ? 0 : fs::file_size(clip, ec);

    struct Job { int index; std::vector<uint8_t> data; };
    Queue<Job> queue((size_t)o.threads * 2);
    // Frame buffers go back here after decoding, so the reader reuses them instead of allocating and
    // page-faulting 5.7 MB per frame
    std::vector<std::vector<uint8_t>> spare;
    std::mutex spare_m;
    std::atomic<int> done(0), failed(0);
    // Wakes the progress loop the moment the last frame is done, instead of at its next 250/500 ms tick
    std::mutex fin_m; std::condition_variable fin_cv;
    auto finished = [&] { if (done + failed >= count) { std::lock_guard<std::mutex> l(fin_m); fin_cv.notify_all(); } };
    auto t0 = clk::now();

    std::thread reader([&] {
        FrameReader f(clip);
        for (int i = 0; i < count; ++i)
        {
            Job j{i, {}};
            { std::lock_guard<std::mutex> l(spare_m); if (!spare.empty()) { j.data = std::move(spare.back()); spare.pop_back(); } }
            if (!read_at(f, z, i, j.data))
            {
                fprintf(stderr, "frame %d: read failed\n", i);
                if (dn) { j.data.clear(); queue.push(std::move(j)); continue; }   // its neighbors still wait for it
                ++failed; finished(); continue;
            }
            queue.push(std::move(j));
        }
        queue.close();
    });

#ifdef _WIN32
    // Denoise: each frame is decoded once, by whichever worker pops it, and put in a GPU slot; the
    // worker that completes the last frame of some frame's window merges that frame and writes it.
    // Nobody waits for a neighbor, so this can't deadlock; a frame and its slot are freed when the
    // last window that uses it is done. Frames that fail to read or decode are left out of their
    // neighbors' windows.
    struct Decoded { std::vector<uint8_t> data; ZrawFrame fr; std::vector<uint16_t> cfa; int slot = -1, uses = 0; bool ok = false; };
    std::vector<std::unique_ptr<Decoded>> dec(dn ? count : 0);
    std::vector<char> dstate(dn ? count : 0, 0);   // 0 not decoded yet, 1 decoded (or failed), 2 being merged
    std::vector<uint32_t> free_slots;
    if (dn) for (uint32_t s = 0; s < st->slots; ++s) free_slots.push_back(s);
    std::vector<gpu_denoise::Merger*> free_mergers;
    for (auto* m : mergers) free_mergers.push_back(m);
    std::mutex dm, mm;
    std::condition_variable slot_cv, merger_cv;
    std::map<std::pair<int, int>, std::pair<int, int>> pair_off;   // (earlier, later) frame -> later's offset against earlier
    double dn_iso_lo = 1e9, dn_iso_hi = 0;                         // the frames' own ISOs denoise used (under dm)
    auto denoise_worker = [&](auto& write_frame) {
        std::vector<uint16_t> out;
        auto process = [&](int k) {
            const auto win = dn_window(k, count, dn_r);
            std::vector<Decoded*> ws;
            Decoded* ref;
            {
                std::lock_guard<std::mutex> l(dm);
                for (int m : win) ws.push_back(dec[m].get());
                ref = dec[k].get();
            }
            auto dec_cfa = [&](int m) { return ws[m - win.front()]->cfa.data(); };
            std::string err;
            bool ok = false;
            if (ref->ok)
            {
                std::vector<uint32_t> slots;
                std::vector<std::pair<int, int>> offs;
                int refpos = 0;
                for (size_t i = 0; i < ws.size(); ++i)
                {
                    Decoded* d = ws[i];
                    if (!d->ok) continue;
                    if (d == ref) refpos = (int)slots.size();
                    slots.push_back((uint32_t)d->slot);
                    std::pair<int, int> off(0, 0);
                    if (d != ref)
                    {
                        // Each pair is aligned once: the offset of the later frame against the earlier one,
                        // negated when the reference is the later frame
                        const int m = win[i], lo = std::min(k, m), hi = std::max(k, m);
                        bool have;
                        {
                            std::lock_guard<std::mutex> l(dm);
                            auto it = pair_off.find({lo, hi});
                            have = it != pair_off.end();
                            if (have) off = it->second;
                        }
                        if (!have)
                        {
                            off = gpu_denoise::Align(dec_cfa(lo), dec_cfa(hi), (int)st->W, (int)st->H);
                            std::lock_guard<std::mutex> l(dm);
                            pair_off[{lo, hi}] = off;
                        }
                        if (k > m) off = {-off.first, -off.second};
                    }
                    offs.push_back(off);
                }
                gpu_denoise::Merger* mg;
                {
                    std::unique_lock<std::mutex> l(mm);
                    merger_cv.wait(l, [&] { return !free_mergers.empty(); });
                    mg = free_mergers.back();
                    free_mergers.pop_back();
                }
                out.resize(ref->cfa.size());
                const double black = (ref->fr.black[0] + ref->fr.black[1] + ref->fr.black[2] + ref->fr.black[3]) / 4.0;
                // Auto ISO: the frame's own ISO when it records one (CineForm RAW, recorder DNGs), else the clip's
                const lossy::Noise nz = ref->fr.iso > 0 ? lossy::CameraNoise(dn_model, ref->fr.iso, dn_bits) : dn_noise;
                if (ref->fr.iso > 0) { std::lock_guard<std::mutex> l(dm); dn_iso_lo = std::min(dn_iso_lo, ref->fr.iso); dn_iso_hi = std::max(dn_iso_hi, ref->fr.iso); }
                const bool merged = mg->Run(slots, offs, refpos, black, nz.a, nz.floor2, ref->fr.bits(), o.dn, out.data());
                { std::lock_guard<std::mutex> l(mm); free_mergers.push_back(mg); }
                merger_cv.notify_one();
                if (merged) ok = write_frame(k, ref->fr, out, err); else err = "denoise failed on the GPU";
            }
            else err = "could not be read or decoded";
            if (ok) ++done; else { fprintf(stderr, "frame %d: %s\n", k, err.c_str()); ++failed; }
            finished();
            {
                std::lock_guard<std::mutex> l(dm);
                for (int m : win)
                    if (--dec[m]->uses == 0)
                    {
                        if (dec[m]->slot >= 0) free_slots.push_back((uint32_t)dec[m]->slot);
                        { std::lock_guard<std::mutex> s(spare_m); spare.push_back(std::move(dec[m]->data)); }
                        dec[m].reset();
                    }
            }
            slot_cv.notify_all();
        };
        Job j;
        for (;;)
        {
            // A slot first, then the next frame: frames then hold slots in order, so the oldest one's
            // neighbors are always in slots too and it can finish. (Taking the slot after decoding
            // would deadlock: frames decoded far ahead fill every slot while the few they need wait.)
            int slot;
            {
                std::unique_lock<std::mutex> l(dm);
                slot_cv.wait(l, [&] { return !free_slots.empty(); });
                slot = (int)free_slots.back();
                free_slots.pop_back();
            }
            if (!queue.pop(j))
            {
                { std::lock_guard<std::mutex> l(dm); free_slots.push_back((uint32_t)slot); }
                slot_cv.notify_all();
                break;
            }
            auto d = std::make_unique<Decoded>();
            d->data = std::move(j.data);
            d->slot = slot;
            std::string err;
            d->ok = decode_frame(z, d->data, d->fr, d->cfa, err) && d->fr.width == st->W && d->fr.height == st->H;
            if (d->ok && o.rows) remove_rows(o, d->fr, d->cfa.data(), (uint64_t)j.index);
            d->uses = (int)dn_window(j.index, count, dn_r).size();   // the windows that include this frame
            if (d->ok) st->Upload((uint32_t)d->slot, d->cfa.data());
            std::vector<int> claims;
            {
                std::lock_guard<std::mutex> l(dm);
                dec[j.index] = std::move(d);
                dstate[j.index] = 1;
                for (int k : dn_window(j.index, count, dn_r))
                {
                    if (dstate[k] != 1) continue;
                    bool ready = true;
                    for (int m : dn_window(k, count, dn_r)) ready = ready && dstate[m] != 0;
                    if (ready) { dstate[k] = 2; claims.push_back(k); }
                }
            }
            for (int k : claims) process(k);
        }
    };
#endif

    std::vector<std::thread> workers;
    for (int t = 0; t < o.threads; ++t)
        workers.emplace_back([&, t] {
            Job j;
            std::vector<uint16_t> cfa;
            lossy::RateState rate;   // per worker: the quantization scale carries over between its frames
#ifdef _WIN32
            // Per-worker GPU buffers. With several GPUs the workers take turns, and since every worker pulls
            // from the same queue, a slower GPU ends up with fewer frames.
            // Kept across clips (one per worker index), since creating 16 of them costs about half a second per clip.
            static std::vector<std::unique_ptr<gpu_lossy::Backend>> pool;
            static std::mutex pool_m;
            gpu_lossy::Backend* gpu = nullptr;
            if (o.lossy > 0 && !o.gpus.empty())
            {
                std::lock_guard<std::mutex> l(pool_m);
                if ((int)pool.size() <= t) pool.resize(t + 1);
                if (!pool[t]) pool[t] = std::make_unique<gpu_lossy::Backend>(*o.gpus[t % o.gpus.size()]);
                gpu = pool[t].get();
            }
#else
            lossy::Backend* gpu = nullptr;   // lossy on the CPU
#endif
            // Writes frame `index` in the chosen format
            auto write_frame = [&](int index, ZrawFrame& fr, std::vector<uint16_t>& img, std::string& err) -> bool {
                // Lossless and uncompressed: a 14-bit frame holding 12-bit data is written as 12-bit, since the
                // padding only costs space. (Lossy files come out the same either way; zraw-parser's exact
                // layout keeps the padding.)
                if (o.lossy <= 0 && !o.exact) StripPadding(fr, img.data());
                if (o.no_write && o.lossy <= 0)
                {
                    const uint8_t* jpeg; size_t len;
                    FastLj92Encode(img.data(), (int)fr.width * 2, (int)fr.height / 2, fr.bits(), jpeg, len, o.exact);
                    return true;
                }
                const std::string path = dngs[index].string();
                ClipShot fshot = shot;   // Auto ISO: each DNG keeps its own frame's ISO
                if (fr.iso > 0) fshot.iso = (uint32_t)std::lround(fr.iso);
                if (o.lossy > 0) return write_lossy(o.no_write ? kNullFile : path, fr, img, o, z, rate, err, &written[index], gpu, qscale, &tc, &fshot, index, &bad_pixels);
                DngColor color;
                const bool own = FrameDngColor(fr, o.color, color);
                const FrameStamp stamp{&tc, (uint32_t)index, z.timescale, z.frame_duration, &fshot, &bad_pixels};
                return WriteDng(path, fr, img, o.storage, o.scale, err, &written[index], own ? &color : nullptr, o.exact, &stamp);
            };
#ifdef _WIN32
            if (dn) { denoise_worker(write_frame); return; }
#endif
            for (;;)
            {
                // The previous frame is fully written (fr points into its buffer), so the buffer goes back
                if (!j.data.empty()) { std::lock_guard<std::mutex> l(spare_m); spare.push_back(std::move(j.data)); j.data = {}; }
                if (!queue.pop(j)) break;
                ZrawFrame fr;
                std::string err;
                if (decode_frame(z, j.data, fr, cfa, err))
                {
                    if (o.rows) remove_rows(o, fr, cfa.data(), (uint64_t)j.index);
                    if (write_frame(j.index, fr, cfa, err)) { ++done; finished(); continue; }
                }
                fprintf(stderr, "frame %d: %s\n", j.index, err.c_str());
                ++failed; finished();
            }
        });

    while (done + failed < count)
    {
        { std::unique_lock<std::mutex> l(fin_m); fin_cv.wait_for(l, std::chrono::milliseconds(o.progress ? 250 : 500), [&] { return done + failed >= count; }); }
        if (done + failed >= count) break;
        if (o.progress) fprintf(stderr, "@progress\t%d\t%d\t%.1f\n", done.load(), count, done / since(t0));
        else fprintf(stderr, "\r  %d/%d frames  %.1f fps   ", done.load(), count, done / since(t0));
    }
    reader.join();
    for (auto& w : workers) w.join();
    if (dn_iso_hi > 0 && !o.progress) fprintf(stderr, "\ndenoise followed each frame's ISO: %.0f to %.0f\n", dn_iso_lo, dn_iso_hi);
    double secs = since(t0);
    if (o.progress) fprintf(stderr, "@progress\t%d\t%d\t%.1f\n", done.load(), count, done / secs);
    else fprintf(stderr, "\r  %d/%d frames in %.1f s (%.1f fps)%s\n", done.load(), count, secs, done / secs, failed ? "  SOME FRAMES FAILED" : "");

    // Audio + timecode sidecar: the source MOV minus its ZRAW video track, as zraw-parser does
    const fs::path sidecar = dir / (name + ".mov");
    if (!dng_dir)
    {
        std::vector<TinyMovTrack> keep;
        for (auto& t : mov.Tracks())
        {
            auto& descs = t.Media().Info().DescriptionTable().VideoDescriptionTable();
            bool is_zraw = t.Media().Type() == TinyMovTrackMedia::Type_t::Video && descs.size() == 1 &&
                           (descs[0].DataFormat() == MKTAG('z', 'r', 'a', 'w') || descs[0].DataFormat() == MKTAG('C', 'F', 'H', 'D'));
            // Other tracks TinyMovFile doesn't know, like the gyro's metadata track, come out unreadable; the gyro goes in the .gcsv below
            if (!is_zraw && t.Media().Type() != TinyMovTrackMedia::Type_t::Unknown) keep.push_back(t);
        }
        mov.Tracks() = keep;
        TinyMovFileWriter writer;
        writer.SaveMovFile(mov, sidecar.string());
    }
    GyroLog gyro;
    const fs::path gcsv = dir / (name + ".gcsv");
    // A DNG sequence's gyro is the recorder's <name>.gcsv beside its frames, which ReadGyroSidecar finds for <name>.mov there
    const fs::path gyro_source = z.dng ? clip / (z.dng->name + ".mov") : clip;
    // With the gyro, a Gyroflow project named after the first frame, so Gyroflow's plugin in Resolve can
    // stabilize the DNG sequence (gyro.hpp). Not with zraw-parser's track_<t>_<n>.dng names.
    if (write_gyro(gyro_source, gcsv, count < (int)z.sizes.size() ? count * 1e6 * z.frame_duration / z.timescale : INFINITY, o, gyro) &&
        !o.exact && count > 0 && frame_w && z.frame_duration)
    {
        uint32_t w = frame_w, h = frame_h;
        for (int i = 0; i < halvings(o); ++i) { w = (w & ~3u) / 2; h = (h & ~3u) / 2; }   // as DownscaleRawTwice
        std::string model = z.dng && !shot.model.empty() ? shot.model : "E2", crop, lens_name;   // the camera model, for matching the user's lens profiles
        if (!z.dng) for (auto& kv : ReadClipMeta(clip))
        {
            if ((kv.first == "CameraModel" || kv.first == "com.apple.quicktime.model") && !kv.second.empty()) model = kv.second;
            if (kv.first == "com.zcam.cineform.crop") crop = kv.second;
        }
        const fs::path project = dir / (dngs[0].stem().string() + ".gyroflow");
        if (!WriteGyroflowProject(project, dngs[0], gcsv, gyro, w, h, count, (double)z.timescale / z.frame_duration, model, shot.lens, shot.focal_mm,
                                  FrameSpanMm(model, frame_w, crop), lens_name))
            fprintf(stderr, "could not write %s\n", project.string().c_str());
        else if (!lens_name.empty()) fprintf(stderr, "Gyroflow project: %s, with your lens profile \"%s\"\n", project.filename().string().c_str(), lens_name.c_str());
        else fprintf(stderr, "Gyroflow project: %s%s\n", project.filename().string().c_str(), shot.focal_mm > 0 ? "" : " (no focal length recorded: pick a lens profile in Gyroflow)");
    }

    // EXPERIMENTAL: only after a complete, error-free conversion of every frame of the clip
    if (o.delete_originals)
    {
        std::string msg;
        if (dng_dir) fprintf(stderr, "  kept original: DNG folders are never deleted\n");
        else if (failed || done != (int)z.sizes.size() || o.max_frames || o.no_write)
            fprintf(stderr, "  kept original: conversion incomplete\n");
        else
        {
            DeleteOriginalAfterConversion(clip, sidecar, dngs, written, clip_size, o.delete_permanently, msg);
            fprintf(stderr, "  %s\n", msg.c_str());
        }
    }
    if (o.progress) fprintf(stderr, "@done\t%s\t%d\t%d\t%.1f\t%.1f\n", clip.string().c_str(), failed == 0 ? 1 : 0, failed.load(), secs, done / secs);
    return failed == 0;
}

static int cmd_convert(int argc, char** argv)
{
    Options o;
    std::vector<fs::path> inputs;
    bool lossy_given = false, lossless = false;
    std::vector<int> gpu_list;
    for (int i = 2; i < argc; ++i)
    {
        std::string a = argv[i];
        if (a == "-o" && i + 1 < argc) o.out = argv[++i];
        else if (a == "-j" && i + 1 < argc) o.threads = atoi(argv[++i]);
        else if (a == "--uncompressed") o.storage = DngStorage::Uncompressed;
        else if (a == "--pack") o.pack = true;
        else if (a == "--lossless") lossless = true;   // lossless-JPEG DNGs, what zraw-parser writes
        else if (a == "--lossy")   // optional ratio, 3 when left out
        {
            lossy_given = true;
            o.lossy = 3.0;
            if (i + 1 < argc && (isdigit((unsigned char)argv[i + 1][0]) || argv[i + 1][0] == '.')) o.lossy = atof(argv[++i]);
        }
        else if (a == "--cpu") o.gpu = false;   // lossy: keep the DCT and rate control on the CPU
        else if (a == "--curve" && i + 1 < argc) { if (!strcmp(argv[++i], "bmd")) lossy::UseBlackmagicCurve(); }   // lossy: Blackmagic's log curve instead of the noise-matched one
        else if (a == "--quality" && i + 1 < argc) { o.quality = atof(argv[++i]); lossy_given = true; }   // fixed quality, e.g. 0.25 (x sensor noise)
#ifdef _WIN32
        else if (a == "--denoise")   // temporal raw denoise on the GPU: light (the default) or strong
        {
            o.denoise = true;
            if (i + 1 < argc && !strcmp(argv[i + 1], "strong")) { ++i; o.dn = {3, 8.0f, 1.0f}; }
            else if (i + 1 < argc && !strcmp(argv[i + 1], "light")) ++i;
        }
        else if (a == "--denoise-settings" && i + 1 < argc)   // testing: radius,temporal,spatial
        {
            o.denoise = true;
            if (sscanf(argv[++i], "%d,%f,%f", &o.dn.radius, &o.dn.temporal, &o.dn.spatial) != 3 || o.dn.radius < 1 || o.dn.radius > 3)
                { fprintf(stderr, "--denoise-settings expects radius,temporal,spatial, with radius 1 to 3\n"); return 2; }
        }
#else
        else if (a == "--denoise" || a == "--denoise-settings" || a == "--gpus" || a == "--delete-originals" || a == "--permanent")
            { fprintf(stderr, "%s works only on Windows\n", a.c_str()); return 2; }
#endif
        else if (a == "--min-ratio" && i + 1 < argc) o.min_ratio = atof(argv[++i]);   // fixed quality: never bigger than this ratio
        else if (a == "--max-ratio" && i + 1 < argc) o.max_ratio = atof(argv[++i]);   // fixed quality: never smaller than this ratio
        else if (a == "--camera-color") o.color = ColorSource::Camera;            // the camera's own color matrices instead of zraw-parser's fixed ones
        else if (a == "--videosuite-color") o.color = ColorSource::VideoSuite;    // ZRAW VideoSuite's fixed matrix (white-corrected)
        else if (a == "--zcam-dng-color" || a == "--zraw-parser-color") o.color = ColorSource::Fixed;   // Z CAM firmware's DNG matrices (zraw-parser's)
        else if (a == "--row-noise") o.rows = true;             // remove the per-row readout offsets (rownoise.hpp)
        else if (a == "--zraw-parser-exact") o.exact = true;     // lossless/uncompressed: zraw-parser's bytes exactly (WhiteLevel 4095)
        else if (a == "--keep-clip-edges") o.clip_edges = false;   // CineForm RAW: leave the decode's highlight edges as they are
        else if (a == "--gpus" && i + 1 < argc)   // lossy: which GPUs, by gpuinfo number, e.g. 0,1
            for (const char* p = argv[++i]; *p; ++p) { if (isdigit((unsigned char)*p)) { gpu_list.push_back(atoi(p)); while (isdigit((unsigned char)p[1])) ++p; } }
        else if (a == "--progress") o.progress = true;   // GUI protocol: @clip, @progress, @skip, @done lines
        else if (a == "--frames" && i + 1 < argc) o.max_frames = atoi(argv[++i]);   // first N frames only (testing)
        else if (a == "--no-write") o.no_write = true;   // benchmarking: decode + encode, skip the disk
        else if (a == "--delete-originals") o.delete_originals = true;   // EXPERIMENTAL
        else if (a == "--permanent") o.delete_permanently = true;        // with --delete-originals: skip the Recycle Bin
        else if (a == "--scale" && i + 1 < argc) { std::string s = argv[++i]; o.scale = s == "half" ? DngScale::Half : s == "quarter" ? DngScale::Quarter : DngScale::Full; }
        else inputs.push_back(a);
    }
    if (o.pack) o.storage = DngStorage::Packed;   // --pack implies uncompressed
    if (o.exact) o.color = ColorSource::Fixed;    // zraw-parser's bytes include its matrices
    // Lossy 3:1 is the default; --lossless, --uncompressed and --pack switch it off
    const bool lossless_mode = lossless || o.storage != DngStorage::LosslessJpeg;
    if (lossy_given && lossless_mode) { fprintf(stderr, "--lossy cannot be combined with --lossless, --uncompressed or --pack\n"); return 2; }
    if (lossless_mode) o.lossy = 0;
    if (o.lossy > 0 && (o.lossy < 1.5 || o.lossy > 20)) { fprintf(stderr, "--lossy ratio must be between 1.5 and 20\n"); return 2; }
    if (o.quality < 0 || (o.quality > 0 && (o.min_ratio < 1.5 || o.max_ratio > 20 || o.min_ratio >= o.max_ratio)))
        { fprintf(stderr, "--quality needs a positive value and 1.5 <= --min-ratio < --max-ratio <= 20\n"); return 2; }
    if (o.lossy > 0)
    {
        char mode[96];
        if (o.quality > 0) snprintf(mode, sizeof mode, "lossy, fixed quality %.2f x noise (%.1f to %.1f:1)", o.quality, o.min_ratio, o.max_ratio);
        else snprintf(mode, sizeof mode, "lossy %.2f:1", o.lossy);
#ifdef _WIN32
        std::string why, names;
        if (gpu_list.empty()) gpu_list.push_back(0);   // the fastest GPU
        for (int g : gpu_list)
        {
            if (!o.gpu) break;
            std::string w;
            gpu_lossy::Device* d = gpu_lossy::Device::Get(g, &w);
            if (!d) { why += (why.empty() ? "" : "; ") + w; continue; }
            if (std::find(o.gpus.begin(), o.gpus.end(), d) != o.gpus.end()) continue;
            o.gpus.push_back(d);
            names += (names.empty() ? "" : " + ") + d->name;
        }
        if (!o.gpus.empty()) fprintf(stderr, "%s, DCT and rate control on %s%s%s\n", mode, names.c_str(), why.empty() ? "" : " (not used: ", why.empty() ? "" : (why + ")").c_str());
        else fprintf(stderr, "%s on the CPU%s%s\n", mode, o.gpu ? ", GPU unavailable: " : "", o.gpu ? why.c_str() : "");
#else
        fprintf(stderr, "%s on the CPU\n", mode);
#endif
    }
#ifdef _WIN32
    if (o.denoise)   // on the first lossy GPU, or the fastest one
    {
        std::string why;
        o.dn_device = !o.gpus.empty() ? o.gpus[0] : gpu_lossy::Device::Get(0, &why);
        if (!o.dn_device) { fprintf(stderr, "denoise needs a GPU (%s): converting without it\n", why.c_str()); o.denoise = false; }
        else fprintf(stderr, "denoise on %s\n", o.dn_device->name.c_str());
    }
    if (o.rows) o.rows_device = !o.gpus.empty() ? o.gpus[0] : gpu_lossy::Device::Get(0);   // the same choice; no GPU: the CPU, silently
    if (o.rows_device) gpu_rownoise::Prepare(*o.rows_device);
#endif
    if (inputs.empty() || o.out.empty() || o.threads < 1) { fprintf(stderr, "usage: %s", kConvertUsage); return 2; }

    std::vector<fs::path> clips;
    // A folder's .mov and .zraw files and its subfolders', as the app's Collect does (a card's DCIM keeps
    // clips in A001 and so on). Skipped: folders holding DNGs (earlier output), dot folders, folders we may
    // not read (a card's System Volume Information).
    std::function<void(const fs::path&)> collect = [&](const fs::path& dir) {
        std::error_code ec;
        std::vector<fs::path> files, dirs;
        for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
        {
            const fs::path& p = it->path();
            const std::string ext = p.extension().string();
            if (it->is_directory(ec)) { if (p.filename().string()[0] != '.') dirs.push_back(p); }
            else if (!_stricmp(ext.c_str(), ".dng")) { if (IsRecorderDng(p)) clips.push_back(dir); return; }   // a recorder clip, or converted output
            else if (!_stricmp(ext.c_str(), ".mov") || !_stricmp(ext.c_str(), ".zraw")) files.push_back(p);
        }
        std::sort(files.begin(), files.end());
        std::sort(dirs.begin(), dirs.end());
        clips.insert(clips.end(), files.begin(), files.end());
        for (auto& d : dirs) collect(d);
    };
    for (auto& in : inputs)
        if (fs::is_directory(in)) collect(in);
        else if (!_stricmp(in.extension().string().c_str(), ".dng") && IsRecorderDng(in)) clips.push_back(in.parent_path());   // one frame stands for its clip
        else clips.push_back(in);
    std::sort(clips.begin(), clips.end());
    clips.erase(std::unique(clips.begin(), clips.end()), clips.end());

    if (o.delete_permanently && !o.delete_originals) { fprintf(stderr, "--permanent requires --delete-originals\n"); return 2; }
    if (o.delete_originals)
        fprintf(stderr, "EXPERIMENTAL: --delete-originals is on. Each source clip is %s after its conversion is complete and verified%s.\n",
                o.delete_permanently ? "PERMANENTLY DELETED" : "moved to the Recycle Bin",
                o.lossy > 0 ? " (the converted copies are lossy)" : "");

    silence_stdout();
    bool ok = true;
    for (auto& c : clips) ok &= convert_clip(c, o);
    return ok ? 0 : 1;
}

static int cmd_hash(int argc, char** argv)
{
    if (argc < 4) { fprintf(stderr, "usage: zrawdng hash <clip.MOV> <out.txt> [threads] [first] [count]\n"); return 2; }
    silence_stdout();
    std::string clip = argv[2];
    int threads = argc > 4 ? atoi(argv[4]) : (int)std::thread::hardware_concurrency();

    TinyMovFileReader mov_reader;
    auto mov = mov_reader.OpenMovFile(clip);
    auto z = find_track(clip, mov);
    if (!is_true_raw(z)) { fprintf(stderr, "no true-RAW ZRAW or CineForm RAW track (version 0x%X)\n", z.version); return 1; }

    int first = argc > 5 ? atoi(argv[5]) : 0;
    int count = argc > 6 ? atoi(argv[6]) : (int)z.sizes.size() - first;
    std::vector<uint64_t> hash(count);
    std::vector<int> ww(count), hh(count);
    std::atomic<int> next(0), failed(0);

    auto t0 = clk::now();
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; ++t)
        pool.emplace_back([&] {
            std::ifstream f(clip, std::ios::binary);
            std::vector<uint8_t> data;
            std::vector<uint16_t> cfa;
            int k;
            while ((k = next++) < count)
            {
                int i = first + k;
                ZrawFrame fr;
                std::string err;
                if (!read_frame(f, z, i, data) || !decode_frame(z, data, fr, cfa, err)) { fprintf(stderr, "frame %d: %s\n", i, err.c_str()); ++failed; continue; }
                hash[k] = fnv1a(cfa.data(), cfa.size() * 2);
                ww[k] = (int)fr.width; hh[k] = (int)fr.height;
            }
        });
    for (auto& t : pool) t.join();
    double s = since(t0);

    FILE* out = fopen(argv[3], "w");
    for (int k = 0; k < count; ++k) fprintf(out, "%d %016llx %dx%d\n", first + k, (unsigned long long)hash[k], ww[k], hh[k]);
    fclose(out);
    fprintf(stderr, "%d frames in %.2f s (%.1f fps, %d threads)\n", count, s, count / s, threads);
    return failed ? 1 : 0;
}

// Single-thread time per stage, to see where a frame's time goes.
static int cmd_bench(int argc, char** argv)
{
    if (argc < 3) { fprintf(stderr, "usage: zrawdng bench <clip.MOV> [frames] [scratch.dng]\n"); return 2; }
    silence_stdout();
    std::string clip = argv[2];
    TinyMovFileReader mov_reader;
    auto mov = mov_reader.OpenMovFile(clip);
    auto z = find_track(clip, mov);
    if (!is_true_raw(z)) { fprintf(stderr, "no true-RAW ZRAW or CineForm RAW track\n"); return 1; }
    int frames = argc > 3 ? atoi(argv[3]) : 20;
    if (frames > (int)z.sizes.size()) frames = (int)z.sizes.size();

    std::ifstream f(clip, std::ios::binary);
    std::vector<uint8_t> data;
    std::vector<uint16_t> cfa;
    const uint8_t* jpeg;
    size_t jpeg_len;
    double t_read = 0, t_decode = 0, t_lj92 = 0, t_dng = 0;
    std::string scratch = argc > 4 ? argv[4] : "";   // optional file path: also time a full DNG write there
    for (int i = 0; i < frames; ++i)
    {
        auto t = clk::now();
        read_frame(f, z, i, data);
        t_read += since(t); t = clk::now();
        ZrawFrame fr;
        std::string err;
        if (!decode_frame(z, data, fr, cfa, err)) { fprintf(stderr, "frame %d: %s\n", i, err.c_str()); return 1; }
        if (i == 0) fprintf(stderr, "%ux%u, %d-bit, lossless flag %u, bayer mode %u\n", fr.width, fr.height, fr.bits(), fr.is_lossless, fr.bayer_mode);
        t_decode += since(t); t = clk::now();
        FastLj92Encode(cfa.data(), (int)fr.width * 2, (int)fr.height / 2, fr.bits(), jpeg, jpeg_len);
        t_lj92 += since(t); t = clk::now();
        if (!scratch.empty()) WriteDng(scratch, fr, cfa, DngStorage::LosslessJpeg, DngScale::Full, err);
        t_dng += since(t);
    }
    fprintf(stderr, "per frame, 1 thread, %d frames: read %.1f ms, decode %.1f ms, lossless JPEG %.1f ms\n",
            frames, 1000 * t_read / frames, 1000 * t_decode / frames, 1000 * t_lj92 / frames);
    if (!scratch.empty()) fprintf(stderr, "full DNG write (encode again + assemble + file): %.1f ms\n", 1000 * t_dng / frames);
#ifdef ZRAW_PROFILE
    double total = (double)(g_prof[0] + g_prof[1] + g_prof[2] + g_prof[3]);
    fprintf(stderr, "decode split: main loop %.0f%%, output copy %.0f%%, smoothing %.0f%%, bayer reorder %.0f%%\n",
            100 * g_prof[0] / total, 100 * g_prof[1] / total, 100 * g_prof[2] / total, 100 * g_prof[3] / total);
    fprintf(stderr, "coverage: lines at noise 0/1/2 = %llu/%llu/%llu, raw blocks %llu, VL blocks %llu, blocks with diff>0 %llu, lossless frames %llu of %llu\n",
            g_cov[0], g_cov[1], g_cov[2], g_cov[3], g_cov[4], g_cov[5], g_cov[6], g_cov[7]);
#endif
    return 0;
}

#ifdef _WIN32
// Plays a clip in libmpv (mpv's own window) with full seeking, scrubbing and frame stepping.
static int cmd_play(int argc, char** argv)
{
    std::string clip, still;
    int start = 0, threads = 6;
    PreviewSettings settings;
    for (int i = 2; i < argc; ++i)
    {
        std::string a = argv[i];
        if (a == "--start" && i + 1 < argc) start = atoi(argv[++i]);
        else if (a == "--exposure" && i + 1 < argc) settings.exposure = atof(argv[++i]);
        else if (a == "-j" && i + 1 < argc) threads = atoi(argv[++i]);
        else if (a == "--still" && i + 1 < argc) still = argv[++i];
        else if (a == "--half") settings.full_res = false;
        else clip = a;
    }
    if (clip.empty()) { fprintf(stderr, "usage: zrawdng play <clip.MOV | clip.ZRAW> [--start frame] [--exposure stops] [--half] [-j threads] [--still out.ppm]\n"); return 2; }
    silence_stdout();

    if (!still.empty())   // render one frame to a PPM and stop, for checking the look
    {
        ZrawClip c;
        std::string err;
        std::vector<uint8_t> data;
        std::vector<uint16_t> cfa;
        ZrawFrame f;
        if (!c.Open(clip, err) || !c.Decode(start, data, f, cfa, err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
        std::vector<uint8_t> rgb((size_t)(c.width / 2) * (c.height / 2) * 3);
        RepairDefects(cfa.data(), c.width, c.height, BuildDefectMap(c));   // as the player does
        float m[9];
        PreviewMatrix(f, settings.matrix, m);
        PreviewLook(settings, m).Render(f, cfa.data(), rgb.data());
        FILE* o = fopen(still.c_str(), "wb");
        if (!o) { fprintf(stderr, "cannot write %s\n", still.c_str()); return 1; }
        fprintf(o, "P6\n%d %d\n255\n", c.width / 2, c.height / 2);
        fwrite(rgb.data(), 1, rgb.size(), o);
        fclose(o);
        return 0;
    }

    ZrawPlayer player(threads);
    std::string err;
    if (!player.Create(nullptr, err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
    player.SetSettings(settings);
    if (!player.Open(clip, err, start)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
    fprintf(stderr, "playing %s. Seek with the arrow keys or the on-screen bar; Ctrl+Up/Down exposure (Ctrl+Shift finer), Ctrl+Left/Right warmth, Ctrl+0 reset.\n", clip.c_str());
    player.WaitUntilClosed();
    return 0;
}

// For GUIs: "@gpu\t<number>\t<name>\t<why not usable>" per GPU, fastest first
static int cmd_gpuinfo()
{
    auto adapters = gpu_lossy::Device::Adapters();
    int usable = 0;
    for (int i = 0; i < (int)adapters.size(); ++i)
    {
        std::string why;
        bool ok = gpu_lossy::Device::Get(i, &why) != nullptr;
        usable += ok;
        fprintf(stderr, "@gpu\t%d\t%s\t%s\n", i, gpu_lossy::Device::Name(adapters[i].Get()).c_str(), ok ? "" : why.c_str());
    }
    if (adapters.empty()) fprintf(stderr, "@gpu\t-1\t\tno hardware GPU\n");
    return usable ? 0 : 1;
}
#endif

// Study of fixed quality against fixed ratio: writes a CSV of the fixed-quality measure and the exact
// entropy-coded size against the quantization scale, for 8 frames spread through each true-RAW clip.
// Each row also holds the measure per brightness band (b0..b9, see lossy::NoiseMap) and each band's
// share of the frame (n0..n9). --curve bmd: Blackmagic's curve instead of the noise-matched one.
//   zrawdng qstudy <out.csv> <clip.MOV>... [-j threads] [--curve bmd]
static int cmd_qstudy(int argc, char** argv)
{
    if (argc < 4) { fprintf(stderr, "usage: zrawdng qstudy <out.csv> <clip.MOV>... [-j threads] [--curve bmd]\n"); return 2; }
    int threads = (int)std::thread::hardware_concurrency();
    std::vector<fs::path> clips;
    for (int i = 3; i < argc; ++i)
        if (!strcmp(argv[i], "-j") && i + 1 < argc) threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--curve") && i + 1 < argc) { if (!strcmp(argv[++i], "bmd")) lossy::UseBlackmagicCurve(); }
        else clips.push_back(argv[i]);
    struct Job { size_t clip; int frame; };
    std::vector<Job> jobs;
    std::vector<MovZraw> movs(clips.size());
    std::vector<double> isos(clips.size(), 0);
    std::vector<std::string> models(clips.size(), "E2");
    for (size_t c = 0; c < clips.size(); ++c)
    {
        std::string err;
        if (!ParseZrawMov(clips[c], movs[c], err) || movs[c].version != 0x12EA78D2) { fprintf(stderr, "skip %s\n", clips[c].filename().string().c_str()); continue; }
        for (auto& kv : ReadClipMeta(clips[c]))
        {
            if (kv.first == "iso") isos[c] = atof(kv.second.c_str());
            if ((kv.first == "CameraModel" || kv.first == "com.apple.quicktime.model") && !kv.second.empty()) models[c] = kv.second;
        }
        const int count = (int)movs[c].offsets.size(), n = std::min(8, count);
        for (int i = 0; i < n; ++i) jobs.push_back({c, (int)((2 * i + 1) * (int64_t)count / (2 * n))});
    }
    std::vector<std::string> rows(jobs.size());
    std::atomic<int> next(0);
    std::vector<std::thread> ts;
    for (int t = 0; t < threads; ++t)
        ts.emplace_back([&] {
            std::vector<uint8_t> data;
            std::vector<uint16_t> cfa;
            lossy::Coefficients co;
            lossy::NoiseMap nm;
            for (int j; (j = next++) < (int)jobs.size();)
            {
                const Job& job = jobs[j];
                const MovZraw& m = movs[job.clip];
                FrameReader f(clips[job.clip]);
                ZrawFrame fr;
                std::string err;
                if (!f.read(m.offsets[job.frame], m.sizes[job.frame], data) || !ParseZrawFrame(data.data(), data.size() - 16, fr, err)) continue;
                cfa.resize((size_t)fr.width * fr.height);
                DecodeZrawFrame(fr, cfa.data());
                lossy::Transform(cfa.data(), (int)fr.width, (int)fr.height, fr.bits(), co);
                const double black = lossy::Black12(fr);
                lossy::NoiseWeights(co, lossy::CameraNoise(models[job.clip], isos[job.clip], fr.bits()), black, 1.0, nm);
                std::string shares;
                for (int b = 0; b < lossy::kBands; ++b) shares += "," + std::to_string(nm.band_n[b] / (double)nm.w.size()).substr(0, 7);
                char line[512];
                for (int k = 0; k < 40; ++k)
                {
                    const double s = 0.7 * std::pow(400 / 0.7, k / 39.0);
                    const double bytes = lossy::CountBits(co, s) / 8.0 * 1.004 + 4 * 660;   // + headers; stuffing as at 3:1
                    double bands[lossy::kBands];
                    const double frame = lossy::NoiseRatio(co, nm, s, bands);
                    int n = snprintf(line, sizeof line, "%s,%.0f,%d,%u,%u,%.1f,%.4f,%.0f,%.5f", clips[job.clip].stem().string().c_str(), isos[job.clip], job.frame,
                                     fr.width, fr.height, black, s, bytes, frame);
                    for (int b = 0; b < lossy::kBands; ++b) n += snprintf(line + n, sizeof line - n, ",%.5f", bands[b]);
                    rows[j] += line + shares + "\n";
                }
                fprintf(stderr, "\r  %d/%d frames ", j + 1, (int)jobs.size());
            }
        });
    for (auto& t : ts) t.join();
    FILE* o = fopen(argv[2], "w");
    if (!o) { fprintf(stderr, "cannot write %s\n", argv[2]); return 1; }
    fprintf(o, "clip,iso,frame,width,height,black,scale,bytes,measure");
    for (int b = 0; b < lossy::kBands; ++b) fprintf(o, ",b%d", b);
    for (int b = 0; b < lossy::kBands; ++b) fprintf(o, ",n%d", b);
    fprintf(o, "\n");
    for (auto& r : rows) fputs(r.c_str(), o);
    fclose(o);
    fprintf(stderr, "\n%d frames from %d clips -> %s\n", (int)jobs.size(), (int)clips.size(), argv[2]);
    return 0;
}

int main(int argc, char** argv)
{
    if (argc >= 2 && !strcmp(argv[1], "qstudy")) return cmd_qstudy(argc, argv);
#ifdef _WIN32
    if (argc >= 2 && !strcmp(argv[1], "play")) return cmd_play(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "gpuinfo")) return cmd_gpuinfo();
#else
    if (argc >= 2 && (!strcmp(argv[1], "play") || !strcmp(argv[1], "gpuinfo")))
        { fprintf(stderr, "zrawdng %s works only on Windows\n", argv[1]); return 2; }
#endif
    if (argc >= 2 && !strcmp(argv[1], "bench")) return cmd_bench(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "convert")) return cmd_convert(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "hash")) return cmd_hash(argc, argv);
    fprintf(stderr, "%s"
#ifdef _WIN32
        "zrawdng play <clip.MOV> [--start frame] [--exposure stops] [--half] [-j threads]\n"
#endif
        "zrawdng hash <clip.MOV> <out.txt> [threads] [first] [count]\n", kConvertUsage);
    return 2;
}
