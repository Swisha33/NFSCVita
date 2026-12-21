// SHA-256 (FIPS 180-4), inflate (RFC 1951) and a ZIP reader, written for the updater (unzip.h).

#include "unzip.h"
#include <cstring>

namespace updater
{

// ---- SHA-256 ----

namespace
{

const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };

inline uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

void block(uint32_t h[8], const uint8_t* p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = uint32_t(p[4 * i]) << 24 | uint32_t(p[4 * i + 1]) << 16 | uint32_t(p[4 * i + 2]) << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; ++i)
    {
        const uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
    for (int i = 0; i < 64; ++i)
    {
        const uint32_t t1 = k + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        const uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
}

}

std::string sha256Hex(const uint8_t* data, size_t size)
{
    uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    size_t i = 0;
    for (; i + 64 <= size; i += 64)
        block(h, data + i);
    uint8_t tail[128] = {};
    const size_t rest = size - i;
    memcpy(tail, data + i, rest);
    tail[rest] = 0x80;
    const size_t total = rest + 9 <= 64 ? 64 : 128;
    const uint64_t bits = uint64_t(size) * 8;
    for (int j = 0; j < 8; ++j)
        tail[total - 1 - j] = uint8_t(bits >> (8 * j));
    block(h, tail);
    if (total == 128)
        block(h, tail + 64);
    static const char Hex[] = "0123456789abcdef";
    std::string out;
    for (int j = 0; j < 8; ++j)
        for (int s = 28; s >= 0; s -= 4)
            out += Hex[(h[j] >> s) & 15];
    return out;
}

// ---- inflate ----

namespace
{

struct Bits
{
    const uint8_t* p;
    size_t size, pos = 0;
    uint32_t buf = 0;
    int count = 0;
    bool bad = false;

    uint32_t get(int n)
    {
        while (count < n)
        {
            if (pos >= size)
            {
                bad = true;
                return 0;
            }
            buf |= uint32_t(p[pos++]) << count;
            count += 8;
        }
        const uint32_t v = buf & ((1u << n) - 1);
        buf >>= n;
        count -= n;
        return v;
    }
};

// Canonical Huffman table: counts per length and symbols sorted by code.
struct Huffman
{
    uint16_t counts[16];
    uint16_t symbols[320];

    bool build(const uint8_t* lengths, int n)
    {
        memset(counts, 0, sizeof(counts));
        for (int i = 0; i < n; ++i)
            ++counts[lengths[i]];
        counts[0] = 0;
        uint16_t offsets[16];
        offsets[1] = 0;
        for (int i = 1; i < 15; ++i)
            offsets[i + 1] = offsets[i] + counts[i];
        for (int i = 0; i < n; ++i)
            if (lengths[i])
                symbols[offsets[lengths[i]]++] = uint16_t(i);
        return true;
    }

    int decode(Bits& b) const
    {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len < 16; ++len)
        {
            code |= int(b.get(1));
            if (b.bad)
                return -1;
            const int count = counts[len];
            if (code - count < first)
                return symbols[index + (code - first)];
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        return -1;
    }
};

const uint16_t LenBase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99,
                               115, 131, 163, 195, 227, 258 };
const uint8_t LenExtra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
const uint16_t DistBase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025,
                                1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
const uint8_t DistExtra[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12,
                                12, 13, 13 };

// limit: the entry's unpacked size from the directory; data that unpacks to more is refused before it grows.
bool codes(Bits& b, std::vector<uint8_t>& out, const Huffman& lit, const Huffman& dist, size_t limit)
{
    for (;;)
    {
        const int sym = lit.decode(b);
        if (sym < 0)
            return false;
        if (sym < 256)
        {
            if (out.size() >= limit)
                return false;
            out.push_back(uint8_t(sym));
        }
        else if (sym == 256)
            return true;
        else
        {
            const int l = sym - 257;
            if (l >= 29)
                return false;
            const size_t len = LenBase[l] + b.get(LenExtra[l]);
            const int d = dist.decode(b);
            if (d < 0 || d >= 30)
                return false;
            const size_t back = DistBase[d] + b.get(DistExtra[d]);
            if (b.bad || back > out.size() || len > limit - out.size())
                return false;
            const size_t from = out.size() - back;
            for (size_t i = 0; i < len; ++i)
                out.push_back(out[from + i]);
        }
    }
}

}

bool inflate(const uint8_t* in, size_t inSize, std::vector<uint8_t>& out, size_t expected)
{
    out.clear();
    out.reserve(expected);
    Bits b{ in, inSize };
    int last;
    do
    {
        last = int(b.get(1));
        const uint32_t type = b.get(2);
        if (b.bad)
            return false;
        if (type == 0)
        {
            b.buf = 0;
            b.count = 0;
            if (b.pos + 4 > inSize)
                return false;
            const uint32_t len = in[b.pos] | in[b.pos + 1] << 8;
            b.pos += 4;
            if (b.pos + len > inSize || len > expected - out.size())
                return false;
            out.insert(out.end(), in + b.pos, in + b.pos + len);
            b.pos += len;
        }
        else if (type == 1)
        {
            static Huffman fixedLit, fixedDist;
            static bool built = false;
            if (!built)
            {
                uint8_t l[288];
                for (int i = 0; i < 288; ++i)
                    l[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
                fixedLit.build(l, 288);
                uint8_t d[30];
                memset(d, 5, sizeof(d));
                fixedDist.build(d, 30);
                built = true;
            }
            if (!codes(b, out, fixedLit, fixedDist, expected))
                return false;
        }
        else if (type == 2)
        {
            const int hlit = int(b.get(5)) + 257, hdist = int(b.get(5)) + 1, hclen = int(b.get(4)) + 4;
            static const uint8_t Order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
            uint8_t lengths[320] = {};
            for (int i = 0; i < hclen; ++i)
                lengths[Order[i]] = uint8_t(b.get(3));
            Huffman lencode;
            lencode.build(lengths, 19);
            memset(lengths, 0, sizeof(lengths));
            int i = 0;
            while (i < hlit + hdist)
            {
                const int sym = lencode.decode(b);
                if (sym < 0)
                    return false;
                if (sym < 16)
                    lengths[i++] = uint8_t(sym);
                else
                {
                    uint8_t value = 0;
                    int repeat;
                    if (sym == 16)
                    {
                        if (i == 0)
                            return false;
                        value = lengths[i - 1];
                        repeat = 3 + int(b.get(2));
                    }
                    else if (sym == 17)
                        repeat = 3 + int(b.get(3));
                    else
                        repeat = 11 + int(b.get(7));
                    if (i + repeat > hlit + hdist)
                        return false;
                    while (repeat--)
                        lengths[i++] = value;
                }
            }
            Huffman lit, dist;
            lit.build(lengths, hlit);
            dist.build(lengths + hlit, hdist);
            if (!codes(b, out, lit, dist, expected))
                return false;
        }
        else
            return false;
    } while (!last);
    return out.size() == expected;
}

// ---- ZIP ----

namespace
{

uint32_t le16(const uint8_t* p) { return p[0] | p[1] << 8; }
uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }

uint32_t crc32(const uint8_t* p, size_t n)
{
    static uint32_t table[256];
    static bool built = false;
    if (!built)
    {
        for (uint32_t i = 0; i < 256; ++i)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        built = true;
    }
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; ++i)
        c = table[(c ^ p[i]) & 0xff] ^ (c >> 8);
    return c ^ 0xffffffffu;
}

}

bool zipEntries(const std::vector<uint8_t>& zip, std::vector<ZipEntry>& entries)
{
    entries.clear();
    const size_t n = zip.size();
    if (n < 22)
        return false;
    size_t eocd = n - 22;
    for (;; --eocd)
    {
        if (le32(&zip[eocd]) == 0x06054b50)
            break;
        if (eocd == 0 || n - eocd > 22 + 65535)
            return false;
    }
    const uint32_t count = le16(&zip[eocd + 10]);
    size_t p = le32(&zip[eocd + 16]);
    for (uint32_t i = 0; i < count; ++i)
    {
        if (p + 46 > n || le32(&zip[p]) != 0x02014b50)
            return false;
        ZipEntry e;
        e.method = le16(&zip[p + 10]);
        e.crc = le32(&zip[p + 16]);
        e.packedSize = le32(&zip[p + 20]);
        e.size = le32(&zip[p + 24]);
        const uint32_t nameLen = le16(&zip[p + 28]), extraLen = le16(&zip[p + 30]), commentLen = le16(&zip[p + 32]);
        e.localOffset = le32(&zip[p + 42]);
        if (p + 46 + nameLen > n)
            return false;
        e.name.assign(reinterpret_cast<const char*>(&zip[p + 46]), nameLen);
        entries.push_back(e);
        p += 46 + nameLen + extraLen + commentLen;
    }
    return true;
}

bool zipExtract(const std::vector<uint8_t>& zip, const ZipEntry& e, std::vector<uint8_t>& out)
{
    const size_t n = zip.size();
    const size_t h = e.localOffset;
    if (h + 30 > n || le32(&zip[h]) != 0x04034b50)
        return false;
    const size_t data = h + 30 + le16(&zip[h + 26]) + le16(&zip[h + 28]);
    if (data > n || e.packedSize > n - data)
        return false;
    if (e.method == 0)
    {
        if (e.packedSize != e.size)
            return false;
        out.assign(zip.begin() + data, zip.begin() + data + e.size);
    }
    else if (e.method == 8)
    {
        if (!inflate(&zip[data], e.packedSize, out, e.size))
            return false;
    }
    else
        return false;
    return crc32(out.data(), out.size()) == e.crc;
}

int compareVersions(const std::string& a, const std::string& b)
{
    size_t i = a.find_first_of("0123456789"), j = b.find_first_of("0123456789");
    for (int part = 0; part < 4; ++part)
    {
        long x = 0, y = 0;
        while (i < a.size() && a[i] >= '0' && a[i] <= '9')
            x = x * 10 + (a[i++] - '0');
        while (j < b.size() && b[j] >= '0' && b[j] <= '9')
            y = y * 10 + (b[j++] - '0');
        if (x != y)
            return x > y ? 1 : -1;
        if (i < a.size() && a[i] == '.')
            ++i;
        if (j < b.size() && b[j] == '.')
            ++j;
    }
    return 0;
}

}
