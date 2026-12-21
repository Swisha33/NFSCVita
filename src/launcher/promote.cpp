// System package installer for unpacked VPK folders (promote.h).

#include "promote.h"
#include "head_template.h"
#include <platform/log.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/promoterutil.h>
#include <psp2/sysmodule.h>
#include <psp2/kernel/threadmgr.h>
#include <cstdio>
#include <cstring>
#include <vector>

namespace promote
{

namespace
{

// ---- SHA-1 (FIPS 180-4) ----
inline uint32_t rol(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

void sha1(const uint8_t* data, size_t size, uint8_t out[20])
{
    uint32_t h[5] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 };
    std::vector<uint8_t> m(data, data + size);
    m.push_back(0x80);
    while (m.size() % 64 != 56)
        m.push_back(0);
    const uint64_t bits = uint64_t(size) * 8;
    for (int i = 7; i >= 0; --i)
        m.push_back(uint8_t(bits >> (8 * i)));
    for (size_t off = 0; off < m.size(); off += 64)
    {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i)
            w[i] = uint32_t(m[off + 4 * i]) << 24 | uint32_t(m[off + 4 * i + 1]) << 16 |
                   uint32_t(m[off + 4 * i + 2]) << 8 | m[off + 4 * i + 3];
        for (int i = 16; i < 80; ++i)
            w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i)
        {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5a827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ed9eba1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdc; }
            else { f = b ^ c ^ d; k = 0xca62c1d6; }
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    for (int i = 0; i < 5; ++i)
        for (int j = 0; j < 4; ++j)
            out[4 * i + j] = uint8_t(h[i] >> (24 - 8 * j));
}

// The package digest the installer checks (fpkg_hmac in vitacompanion / VitaDeploy).
void fpkgHmac(const uint8_t* data, size_t length, uint8_t hmac[16])
{
    uint8_t digest[20], block[64] = {};
    sha1(data, length, digest);
    memcpy(block, digest + 4, 8);
    memcpy(block + 8, digest + 4, 8);
    memcpy(block + 16, digest + 12, 4);
    block[20] = digest[16];
    memcpy(block + 21, digest + 1, 3);
    memcpy(block + 24, block + 16, 8);
    sha1(block, sizeof(block), digest);
    memcpy(hmac, digest, 16);
}

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }

bool readFile(const std::string& path, std::vector<uint8_t>& out)
{
    const SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0)
        return false;
    out.clear();
    uint8_t buffer[4096];
    int n;
    while ((n = sceIoRead(fd, buffer, sizeof(buffer))) > 0)
        out.insert(out.end(), buffer, buffer + n);
    sceIoClose(fd);
    return n == 0;
}

// A string value of param.sfo, empty if missing.
std::string sfoString(const std::vector<uint8_t>& sfo, const char* key)
{
    if (sfo.size() < 20 || le32(&sfo[0]) != 0x46535000)
        return std::string();
    const uint32_t keys = le32(&sfo[8]), values = le32(&sfo[12]), count = le32(&sfo[16]);
    for (uint32_t i = 0; i < count && 20 + 16 * (i + 1) <= sfo.size(); ++i)
    {
        const uint8_t* e = &sfo[20 + 16 * i];
        const uint32_t name = keys + (e[0] | e[1] << 8), len = le32(e + 4), at = values + le32(e + 12);
        if (name >= sfo.size() || at + len > sfo.size() || e[3] != 2)
            continue;
        if (strcmp(reinterpret_cast<const char*>(&sfo[name]), key) == 0)
            return std::string(reinterpret_cast<const char*>(&sfo[at]), strnlen(reinterpret_cast<const char*>(&sfo[at]), len));
    }
    return std::string();
}

int writeHead(const std::string& folder, std::string& detail)
{
    std::vector<uint8_t> sfo;
    if (!readFile(folder + "/sce_sys/param.sfo", sfo))
    {
        detail = "no sce_sys/param.sfo";
        return -1;
    }
    const std::string title = sfoString(sfo, "TITLE_ID");
    if (title.size() != 9)
    {
        detail = "bad TITLE_ID";
        return -1;
    }
    std::string content = sfoString(sfo, "CONTENT_ID");
    if (content.empty())
        content = "EP9000-" + title + "_00-0000000000000000";
    uint8_t head[sizeof(HeadTemplate)];
    memcpy(head, HeadTemplate, sizeof(head));
    memset(head + 0x30, 0, 48);
    memcpy(head + 0x30, content.data(), content.size() < 48 ? content.size() : 48);
    uint8_t hmac[16];
    uint32_t length = be32(head + 0xd0);
    fpkgHmac(head, length, hmac);
    memcpy(head + length, hmac, 16);
    const uint32_t offset = be32(head + 0x08), infoLength = be32(head + 0x10), output = be32(head + 0xd4);
    fpkgHmac(head + offset, infoLength - 64, hmac);
    memcpy(head + output, hmac, 16);
    length = be32(head + 0xe8);
    fpkgHmac(head, length, hmac);
    memcpy(head + length, hmac, 16);
    sceIoMkdir((folder + "/sce_sys/package").c_str(), 0777);
    const SceUID fd = sceIoOpen((folder + "/sce_sys/package/head.bin").c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0 || sceIoWrite(fd, head, sizeof(head)) != int(sizeof(head)))
    {
        if (fd >= 0)
            sceIoClose(fd);
        detail = "head.bin not written";
        return -1;
    }
    sceIoClose(fd);
    return 0;
}

bool s_ready = false;

int startPromoter()
{
    if (s_ready)
        return 0;
    // The installer needs PAF loaded in an app (VitaShell does the same).
    static uint32_t pafArgs[] = { 0x400000, 0xea60, 0x40000, 0, 0 };
    static uint32_t result[0x100] = {};
    result[1] = uint32_t(reinterpret_cast<uintptr_t>(&result[0]));
    SceSysmoduleOpt opt;
    memset(&opt, 0, sizeof(opt));
    opt.flags = 0;
    opt.result = reinterpret_cast<int*>(&result[0]);
    int r = sceSysmoduleLoadModuleInternalWithArg(SCE_SYSMODULE_INTERNAL_PAF, sizeof(pafArgs), pafArgs, &opt);
    pf::logInfo("promote: PAF load 0x%08x", unsigned(r));
    r = sceSysmoduleLoadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
    pf::logInfo("promote: PromoterUtil load 0x%08x", unsigned(r));
    r = scePromoterUtilityInit();
    pf::logInfo("promote: init 0x%08x", unsigned(r));
    if (r < 0)
        return r;
    s_ready = true;
    return 0;
}

}

bool installed(const char* titleId)
{
    SceIoStat st;
    return sceIoGetstat((std::string("ux0:app/") + titleId + "/eboot.bin").c_str(), &st) >= 0;
}

int installFolder(const std::string& folder, std::string& detail)
{
    int r = writeHead(folder, detail);
    if (r < 0)
        return r;
    r = startPromoter();
    if (r < 0)
    {
        char text[48];
        snprintf(text, sizeof(text), "installer start 0x%08x", unsigned(r));
        detail = text;
        return r;
    }
    r = scePromoterUtilityPromotePkgWithRif(folder.c_str(), 1);
    int state = 0, result = 0;
    // Up to 3 minutes (a slow card): reading the result while the installer still works gave a wrong answer.
    int polls = 0;
    for (; polls < 1800 && scePromoterUtilityGetState(&state) >= 0 && state != 0; ++polls)
        sceKernelDelayThread(100000);
    if (r >= 0 && state != 0)
    {
        pf::logError("promote: %s: the installer is still busy after %d s", folder.c_str(), polls / 10);
        detail = "the installer did not finish";
        return -1;
    }
    scePromoterUtilityGetResult(&result);
    pf::logInfo("promote: %s -> 0x%08x, result 0x%08x after %.1f s", folder.c_str(), unsigned(r), unsigned(result),
                double(polls) / 10.0);
    if (r < 0 || result < 0)
    {
        char text[64];
        snprintf(text, sizeof(text), "install 0x%08x / 0x%08x", unsigned(r), unsigned(result));
        detail = text;
        return r < 0 ? r : result;
    }
    return 0;
}

}
