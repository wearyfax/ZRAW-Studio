// A ZRAW or CineForm RAW clip opened for random access: frame table, frame rate, geometry, and thread-safe reads.
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "movparse.hpp"
#include "zraw.hpp"
#include "cineform.hpp"

class ZrawClip
{
    HANDLE file_ = INVALID_HANDLE_VALUE;
    MovZraw track_;
    std::unique_ptr<CineformClip> cf_;   // set for CineForm RAW clips

public:
    std::filesystem::path path;
    int frames = 0;
    double fps = 0;
    int width = 0, height = 0, bits = 0;   // from the first frame's header
    int rotation = 0;                      // clockwise degrees that show it upright (ReadRotation: a vertical clip's display matrix)

    ZrawClip() = default;
    ZrawClip(const ZrawClip&) = delete;
    ZrawClip& operator=(const ZrawClip&) = delete;
    ~ZrawClip() { if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_); }

    bool Open(const std::filesystem::path& p, std::string& err)
    {
        path = p;
        if (!ParseZrawMov(p, track_, err))
        {
            auto cf = std::make_unique<CineformClip>();
            std::string cf_err;
            if (!OpenCineform(p, track_, *cf, cf_err)) { if (track_.track_index >= 0 || err.empty()) err = cf_err; return false; }
            cf_ = std::move(cf);
        }
        else if (track_.version != 0x12EA78D2) { err = "only true-RAW ZRAW (firmware before 0.94) is supported"; return false; }
        frames = (int)track_.sizes.size();
        fps = track_.fps() > 0 ? track_.fps() : 29.97;
        rotation = ReadRotation(p);
        file_ = CreateFileW(p.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) { err = "cannot open file"; return false; }

        std::vector<uint8_t> data;
        ZrawFrame f;
        std::vector<uint16_t> cfa;
        if (!frames || (cf_ ? !Decode(0, data, f, cfa, err) : !Read(0, data) || !ParseZrawFrame(data.data(), data.size() - 16, f, err))) { if (err.empty()) err = "cannot read the first frame"; return false; }
        width = (int)f.width; height = (int)f.height; bits = f.bits();
        return true;
    }

    const CineformClip* Cineform() const { return cf_.get(); }

    // Positional read, safe to call from several threads at once. Adds the 16 zero bytes the decoder needs.
    bool Read(int i, std::vector<uint8_t>& data) const
    {
        if (i < 0 || i >= frames) return false;
        const uint64_t size = track_.sizes[i];
        data.assign((size_t)size + 16, 0);
        OVERLAPPED ov = {};
        ov.Offset = (DWORD)track_.offsets[i];
        ov.OffsetHigh = (DWORD)(track_.offsets[i] >> 32);
        DWORD got = 0;
        return ReadFile(file_, data.data(), (DWORD)size, &got, &ov) && got == size;
    }

    // Reads, parses and decodes frame i into cfa (width * height). `f` keeps pointers into `data`.
    bool Decode(int i, std::vector<uint8_t>& data, ZrawFrame& f, std::vector<uint16_t>& cfa, std::string& err) const
    {
        if (!Read(i, data)) { err = "read failed"; return false; }
        if (cf_)
        {
            if (!DecodeCineformFrame(*cf_, data.data(), data.size() - 16, f, cfa, err)) return false;
            if (width && ((int)f.width != width || (int)f.height != height)) { err = "frame size changed mid-clip"; return false; }
            return true;
        }
        if (!ParseZrawFrame(data.data(), data.size() - 16, f, err)) return false;
        if ((int)f.width != width || (int)f.height != height) { err = "frame size changed mid-clip"; return false; }
        cfa.resize((size_t)f.width * f.height);
        DecodeZrawFrame(f, cfa.data());
        return true;
    }
};
