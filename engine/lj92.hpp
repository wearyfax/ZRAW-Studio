// Lossless JPEG (predictor 6) encoder. Residuals are computed once, and whole codes go through
// JpegBitWriter's 64-bit accumulator. With `exact` it uses tinydngwriter's createEncodeTable and
// writes the same bytes as its lj92_encode, which zraw-parser uses; otherwise an optimal table.
#pragma once
#include "bitwriter.hpp"
#include <climits>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>
#include "portable.hpp"
// Needs tiny_dng_writer.h included first (dng.hpp does it); its implementation section has no include guard.

// Optimal Huffman table, as libjpeg's jpeg_gen_optimal_table builds it (T.81 K.2 and K.3). Fills
// bits/huffval for the DHT and code/len per size class. createEncodeTable gives size class 0 the
// longest code, all ones, so zero residuals also cost stuffed bytes: dark frames came out bigger
// than packed, and normal ones 9 to 29% bigger than with this table.
inline void OptimalLj92Table(tinydngwriter::lje& self, uint32_t code[17], uint32_t len[17])
{
    long long freq[18];
    int codesize[18] = {}, others[18], bits[33] = {};
    for (int i = 0; i < 17; ++i) freq[i] = self.hist[i];
    freq[17] = 1;   // reserved symbol: takes the all-ones code so no real one does
    for (int i = 0; i < 18; ++i) others[i] = -1;
    for (;;)
    {
        int c1 = -1, c2 = -1;
        long long v = LLONG_MAX;
        for (int i = 0; i < 18; ++i) if (freq[i] && freq[i] <= v) { v = freq[i]; c1 = i; }
        v = LLONG_MAX;
        for (int i = 0; i < 18; ++i) if (freq[i] && freq[i] <= v && i != c1) { v = freq[i]; c2 = i; }
        if (c2 < 0) break;
        freq[c1] += freq[c2];
        freq[c2] = 0;
        ++codesize[c1];
        while (others[c1] >= 0) ++codesize[c1 = others[c1]];
        others[c1] = c2;
        ++codesize[c2];
        while (others[c2] >= 0) ++codesize[c2 = others[c2]];
    }
    for (int i = 0; i < 18; ++i) if (codesize[i]) ++bits[codesize[i]];
    for (int i = 32; i > 16; --i)   // limit to 16 bits
        while (bits[i] > 0)
        {
            int j = i - 2;
            while (bits[j] == 0) --j;
            bits[i] -= 2; ++bits[i - 1]; bits[j + 1] += 2; --bits[j];
        }
    int top = 16;
    while (bits[top] == 0) --top;
    --bits[top];   // drop the reserved symbol's code
    int k = 0;
    for (int l = 1; l <= 32; ++l)
        for (int s = 0; s < 17; ++s)
            if (codesize[s] == l) self.huffval[k++] = s;
    for (int l = 0; l < 17; ++l) self.bits[l] = bits[l];
    uint32_t c = 0;
    k = 0;
    for (int l = 1; l <= 16; ++l, c <<= 1)
        for (int n = 0; n < bits[l]; ++n, ++c)
        {
            int s = self.huffval[k++];
            code[s] = c << s;
            len[s] = l + s;
        }
}

// Encodes `image` (width x height, row-major). On success `out`/`out_len` point at a per-thread
// buffer that stays valid until this thread encodes again. `exact` keeps createEncodeTable's table,
// so files match zraw-parser byte for byte.
inline bool FastLj92Encode(const uint16_t* image, int width, int height, int bitdepth, const uint8_t*& out, size_t& out_len, bool exact = false)
{
    thread_local std::vector<int16_t> res;   // residuals, reused across frames
    res.resize((size_t)width * height);
    tinydngwriter::lje self = {};
    self.width = width;
    self.height = height;
    self.bitdepth = bitdepth;

    // Predictor 6 residuals: row 0 predicts from the left, column 0 from above. AVX2 on 16-bit lanes:
    // every intermediate fits int16 for data up to 15 bits, and the arithmetic shift matches C's >> on int.
    const int maxval = 1 << bitdepth;
    __m256i top_v = _mm256_setzero_si256();
    for (int y = 0; y < height; ++y)
    {
        const uint16_t* row = image + (size_t)y * width;
        int16_t* r = res.data() + (size_t)y * width;
        int x = 1;
        uint16_t top_tail = row[0];
        if (y == 0)
        {
            r[0] = (int16_t)(row[0] - (1 << (bitdepth - 1)));
            for (; x + 16 <= width; x += 16)
            {
                __m256i c = _mm256_loadu_si256((const __m256i*)(row + x));
                top_v = _mm256_or_si256(top_v, c);
                _mm256_storeu_si256((__m256i*)(r + x), _mm256_sub_epi16(c, _mm256_loadu_si256((const __m256i*)(row + x - 1))));
            }
            for (; x < width; ++x) { top_tail |= row[x]; r[x] = (int16_t)(row[x] - row[x - 1]); }
        }
        else
        {
            const uint16_t* up = row - width;
            r[0] = (int16_t)(row[0] - up[0]);
            for (; x + 16 <= width; x += 16)
            {
                __m256i c = _mm256_loadu_si256((const __m256i*)(row + x)), u = _mm256_loadu_si256((const __m256i*)(up + x));
                __m256i cl = _mm256_loadu_si256((const __m256i*)(row + x - 1)), ul = _mm256_loadu_si256((const __m256i*)(up + x - 1));
                top_v = _mm256_or_si256(top_v, c);
                __m256i pred = _mm256_add_epi16(u, _mm256_srai_epi16(_mm256_sub_epi16(cl, ul), 1));
                _mm256_storeu_si256((__m256i*)(r + x), _mm256_sub_epi16(c, pred));
            }
            for (; x < width; ++x) { top_tail |= row[x]; r[x] = (int16_t)(row[x] - (up[x] + ((row[x - 1] - up[x - 1]) >> 1))); }
        }
        if (top_tail >= maxval) return false;
    }
    {
        alignas(32) uint16_t t[16];
        _mm256_store_si256((__m256i*)t, top_v);
        uint16_t top = 0;
        for (int k = 0; k < 16; ++k) top |= t[k];
        if (top >= maxval) return false;
    }
    auto ssss = [](int d) { return 32 - (int)__lzcnt((unsigned)(d < 0 ? -d : d)); };
    {
        int h[4][17] = {};
        const int16_t* q = res.data();
        size_t i = 0, nres = res.size();
        for (; i + 4 <= nres; i += 4) { ++h[0][ssss(q[i])]; ++h[1][ssss(q[i + 1])]; ++h[2][ssss(q[i + 2])]; ++h[3][ssss(q[i + 3])]; }
        for (; i < nres; ++i) ++h[0][ssss(q[i])];
        for (int s = 0; s < 17; ++s) self.hist[s] += h[0][s] + h[1][s] + h[2][s] + h[3][s];
    }
    // Per size class: Huffman code shifted above the magnitude bits, and total length
    uint32_t code[17] = {}, len[17] = {};
    if (exact)
    {
        tinydngwriter::createEncodeTable(&self);
        for (int s = 0; s < 17; ++s) { int h = self.huffsym[s]; code[s] = (uint32_t)self.huffenc[h] << s; len[s] = self.huffbits[h] + s; }
    }
    else
        OptimalLj92Table(self, code, len);

    uint8_t header[128];
    self.encoded = header;
    self.encodedWritten = 0;
    tinydngwriter::writeHeader(&self);

    // Worst-case size, same bound as the original. Allocated once per thread, never zero-filled.
    thread_local std::unique_ptr<uint8_t[]> buf;
    thread_local size_t cap = 0;
    const size_t need = (size_t)width * height * 3 + 256;
    if (cap < need) { buf.reset(new uint8_t[need]); cap = need; }
    memcpy(buf.get(), header, self.encodedWritten);
    uint8_t* w = buf.get() + self.encodedWritten;

    JpegBitWriter bw{w};
    for (size_t i = 0; i < res.size(); ++i)
    {
        int d = res[i];
        int s = ssss(d);
        uint32_t mag = (uint32_t)(d - (d < 0)) & ((1u << s) - 1);   // negatives as d + 2^s - 1, JPEG style
        bw.put(code[s] | mag, len[s]);
    }
    bw.flush(false);   // pad with zero bits, as the original does
    w = bw.w;
    *w++ = 0xFF;
    *w++ = 0xD9;   // EOI
    out = buf.get();
    out_len = (size_t)(w - buf.get());
    return true;
}
