// Update check: GitHub's release list over sceHttp (HTTPS, two bundled roots), the VPK checked against the SHA-256
// GitHub lists for it, then unpacked over ux0:app/NFSCVITA0 (each file written beside its target first and
// unpacked into ux0:temp/nfscvita_update; the updater app (src/updater) installs that folder with the system's package
// installer, because an app cannot write into its own ux0:app folder.

#include "update.h"
#include "unzip.h"
#include "github_roots.h"
#include <platform/log.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/io/dirent.h>
#include <psp2/net/http.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/libssl.h>
#include <psp2/sysmodule.h>
#include <cstdlib>
#include <cstring>

namespace updater
{

namespace
{

const char* const ReleasesUrl = "https://api.github.com/repos/Swisha33/NFSCVita/releases?per_page=5";
const char* const UpdateFolder = "ux0:data/NFSCVITA/update";
int s_template = -1;

// The first "key": "value" string after position from.
std::string jsonString(const std::string& json, const std::string& key, size_t from, size_t* at = nullptr)
{
    const std::string needle = "\"" + key + "\"";
    size_t p = json.find(needle, from);
    if (p == std::string::npos)
        return std::string();
    p = json.find(':', p + needle.size());
    if (p == std::string::npos)
        return std::string();
    p = json.find('"', p);
    if (p == std::string::npos)
        return std::string();
    std::string out;
    for (++p; p < json.size() && json[p] != '"'; ++p)
    {
        if (json[p] == '\\' && p + 1 < json.size())
            ++p;
        out += json[p];
    }
    if (at)
        *at = p;
    return out;
}

bool writeFile(const std::string& path, const uint8_t* data, size_t size)
{
    const SceUID fd = sceIoOpen(path.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0)
        return false;
    size_t done = 0;
    while (done < size)
    {
        const int n = sceIoWrite(fd, data + done, size - done > 1024 * 1024 ? 1024 * 1024 : size - done);
        if (n <= 0)
            break;
        done += size_t(n);
    }
    sceIoClose(fd);
    return done == size;
}

void makeParents(const std::string& path)
{
    for (size_t p = path.find('/', strlen("ux0:")); p != std::string::npos; p = path.find('/', p + 1))
        sceIoMkdir(path.substr(0, p).c_str(), 0777);
}

}

bool netStart()
{
    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    sceSysmoduleLoadModule(SCE_SYSMODULE_SSL);
    sceSysmoduleLoadModule(SCE_SYSMODULE_HTTPS);
    static void* memory = malloc(1024 * 1024);
    SceNetInitParam param;
    param.memory = memory;
    param.size = 1024 * 1024;
    param.flags = 0;
    sceNetInit(&param);
    sceNetCtlInit();
    int state = 0;
    if (sceNetCtlInetGetState(&state) < 0 || state != SCE_NETCTL_STATE_CONNECTED)
    {
        pf::logInfo("update: no network connection (state %d), check skipped", state);
        return false;
    }
    sceSslInit(300 * 1024);
    sceHttpInit(1024 * 1024);
    // GitHub's roots (USERTrust RSA for the API, ISRG Root X1 for the downloads) are newer than the Vita's CA list.
    // PEM first, DER if the firmware refuses that.
    {
        static SceHttpsData pem[2] = { { const_cast<char*>(Pem_usertrust_rsa), sizeof(Pem_usertrust_rsa) },
                                       { const_cast<char*>(Pem_isrg_x1), sizeof(Pem_isrg_x1) } };
        static SceHttpsData der[2] = { { (char*)Cert_usertrust_rsa, sizeof(Cert_usertrust_rsa) },
                                       { (char*)Cert_isrg_x1, sizeof(Cert_isrg_x1) } };
        static const SceHttpsData* pemList[2] = { &pem[0], &pem[1] };
        static const SceHttpsData* derList[2] = { &der[0], &der[1] };
        int r = sceHttpsLoadCert(2, pemList, nullptr, nullptr);
        if (r < 0)
        {
            pf::logInfo("update: sceHttpsLoadCert PEM 0x%08x, trying DER", unsigned(r));
            r = sceHttpsLoadCert(2, derList, nullptr, nullptr);
        }
        pf::logInfo("update: GitHub root certificates loaded: 0x%08x", unsigned(r));
    }
    s_template = sceHttpCreateTemplate("NFSCVita-updater", SCE_HTTP_VERSION_1_1, SCE_TRUE);
    if (s_template < 0)
    {
        pf::logError("update: sceHttpCreateTemplate 0x%08x", unsigned(s_template));
        return false;
    }
    sceHttpSetResolveTimeOut(s_template, 3 * 1000 * 1000);
    sceHttpSetConnectTimeOut(s_template, 3 * 1000 * 1000);
    sceHttpSetSendTimeOut(s_template, 5 * 1000 * 1000);
    sceHttpSetRecvTimeOut(s_template, 10 * 1000 * 1000);
    // github.com answers with ~6 KB of headers (content security policy), above the default limit.
    sceHttpSetResponseHeaderMaxSize(s_template, 64 * 1024);
    sceHttpSetAutoRedirect(s_template, SCE_FALSE);   // redirects to another host: followed in download()
    return true;
}

bool download(const std::string& firstUrl, std::vector<uint8_t>& out,
              const std::function<void(uint64_t, uint64_t)>& progress, bool pinned)
{
    std::string url = firstUrl;
  for (int hop = 0; hop < 5; ++hop)
  {
    out.clear();
    std::string location;
    if (s_template < 0)
        return false;
    const int conn = sceHttpCreateConnectionWithURL(s_template, url.c_str(), SCE_TRUE);
    if (conn < 0)
    {
        pf::logError("update: connection to %s failed 0x%08x", url.c_str(), unsigned(conn));
        return false;
    }
    const int req = sceHttpCreateRequestWithURL(conn, SCE_HTTP_METHOD_GET, url.c_str(), 0);
    bool ok = false;
    if (req >= 0)
    {
        sceHttpAddRequestHeader(req, "Accept", "*/*", SCE_HTTP_HEADER_ADD);
        int status = 0;
        int result = sceHttpSendRequest(req, nullptr, 0);
        if (result >= 0)
            result = sceHttpGetStatusCode(req, &status);
        if (result >= 0 && status >= 300 && status < 400)
        {
            char* headers = nullptr;
            unsigned int size = 0;
            const char* value = nullptr;
            unsigned int valueSize = 0;
            if (sceHttpGetAllResponseHeaders(req, &headers, &size) >= 0 &&
                sceHttpParseResponseHeader(headers, size, "Location", &value, &valueSize) >= 0 && value)
                location.assign(value, valueSize);
            if (location.empty())
                pf::logError("update: redirect %d from %s without Location", status, url.c_str());
        }
        else if (result < 0 || status != 200)
        {
            int ssl = 0;
            unsigned detail = 0;
            sceHttpsGetSslError(req, &ssl, &detail);
            pf::logError("update: GET %s: result 0x%08x status %d ssl 0x%08x/0x%08x", url.c_str(), unsigned(result),
                         status, unsigned(ssl), detail);
        }
        else
        {
            uint64_t total = 0;
            if (sceHttpGetResponseContentLength(req, &total) < 0)
                total = 0;
            if (total)
                out.reserve(size_t(total));
            uint8_t buffer[64 * 1024];
            for (;;)
            {
                const int n = sceHttpReadData(req, buffer, sizeof(buffer));
                if (n < 0)
                {
                    pf::logError("update: read failed 0x%08x after %u bytes", unsigned(n), unsigned(out.size()));
                    break;
                }
                if (n == 0)
                {
                    ok = !total || out.size() == total;
                    break;
                }
                out.insert(out.end(), buffer, buffer + n);
                if (progress)
                    progress(out.size(), total);
            }
        }
        sceHttpDeleteRequest(req);
    }
    sceHttpDeleteConnection(conn);
    if (location.empty())
        return ok;
    url = location;
    // The Vita's TLS fails the handshake with GitHub's asset host (SCE_HTTPS_ERROR_HANDSHAKE, also with checks off);
    // that host serves the same signed URL over plain HTTP. Only for pinned downloads: the caller checks the SHA-256
    // that came from api.github.com over verified HTTPS.
    if (pinned && url.compare(0, 8, "https://") == 0 && url.find(".githubusercontent.com/") != std::string::npos)
        url = "http://" + url.substr(8);
  }
    pf::logError("update: too many redirects for %s", firstUrl.c_str());
    return false;
}

bool latestRelease(Release& release)
{
    std::vector<uint8_t> body;
    if (!download(ReleasesUrl, body, nullptr))
        return false;
    const std::string json(body.begin(), body.end());
    // The list is newest first; drafts are not listed without a token.
    size_t at = 0;
    release.tag = jsonString(json, "tag_name", 0, &at);
    if (release.tag.empty())
    {
        pf::logError("update: no tag_name in the release list (%u bytes)", unsigned(json.size()));
        return false;
    }
    release.name = jsonString(json, "name", at);
    // The assets of this release come before the next release's "tag_name".
    const size_t next = json.find("\"tag_name\"", at);
    for (size_t p = at;;)
    {
        size_t end = 0;
        const std::string url = jsonString(json, "browser_download_url", p, &end);
        if (url.empty() || (next != std::string::npos && end > next))
            break;
        if (url.size() >= 13 && url.compare(url.size() - 13, 13, "/NFSCVita.vpk") == 0)
        {
            release.vpkUrl = url;
            // This asset's "digest" comes before its download URL; search back from the URL to the asset's start.
            const size_t start = json.rfind("\"name\"", end);
            const size_t asset = json.rfind("\"url\"", start);
            const std::string digest = jsonString(json, "digest", asset == std::string::npos ? at : asset);
            if (digest.compare(0, 7, "sha256:") == 0 && digest.size() == 71)
                release.vpkSha256 = digest.substr(7);
        }
        p = end;
    }
    pf::logInfo("update: newest release %s, vpk %s", release.tag.c_str(), release.vpkUrl.empty() ? "missing" : "found");
    if (!release.vpkUrl.empty() && release.vpkSha256.empty())
        pf::logError("update: no sha256 digest for NFSCVita.vpk in the release list");
    return !release.vpkUrl.empty() && !release.vpkSha256.empty();
}

bool unpack(const std::vector<uint8_t>& vpk, const std::string& expected, std::string& error,
            const std::function<void(const std::string&)>& status)
{
    status("Checking the download...");
    const std::string hash = sha256Hex(vpk.data(), vpk.size());
    if (hash != expected)
    {
        error = "The download is damaged (SHA-256 does not match).";
        pf::logError("update: VPK sha256 %s, release says %s", hash.c_str(), expected.c_str());
        return false;
    }
    pf::logInfo("update: sha256 OK, saving the VPK (%u bytes)", unsigned(vpk.size()));
    sceIoMkdir(UpdateFolder, 0777);
    const std::string saved = std::string(UpdateFolder) + "/NFSCVita.vpk";
    if (!writeFile(saved, vpk.data(), vpk.size()))
    {
        error = "Could not save the VPK to " + saved + ".";
        return false;
    }
    std::vector<ZipEntry> entries;
    bool ok = zipEntries(vpk, entries);
    if (!ok)
        error = "The VPK could not be read.";
    removeTree(PackageFolder);
    sceIoMkdir("ux0:temp", 0777);
    sceIoMkdir(PackageFolder, 0777);
    std::vector<uint8_t> data;
    for (size_t i = 0; ok && i < entries.size(); ++i)
    {
        const ZipEntry& e = entries[i];
        if (e.name.empty() || e.name.back() == '/' || e.name.find("..") != std::string::npos)
            continue;
        status("Unpacking " + e.name + "...");
        const std::string target = std::string(PackageFolder) + "/" + e.name;
        makeParents(target);
        const bool unpacked = zipExtract(vpk, e, data);
        if (!unpacked || !writeFile(target, data.data(), data.size()))
        {
            error = "Could not unpack " + e.name + ".";
            pf::logError("update: unpacking %s failed: %s", e.name.c_str(), unpacked ? "write" : "decode");
            ok = false;
        }
    }
    // The downloaded VPK is not needed any more (the unpacked folder is what gets installed).
    sceIoRemove(saved.c_str());
    sceIoRmdir(UpdateFolder);
    if (!ok)
        removeTree(PackageFolder);
    pf::logInfo("update: unpack %s (%u entries) into %s", ok ? "done" : "FAILED", unsigned(entries.size()), PackageFolder);
    return ok;
}

void removeTree(const std::string& path)
{
    const SceUID dir = sceIoDopen(path.c_str());
    if (dir >= 0)
    {
        SceIoDirent entry;
        while (sceIoDread(dir, &entry) > 0)
        {
            if (!strcmp(entry.d_name, ".") || !strcmp(entry.d_name, ".."))
                continue;
            const std::string child = path + "/" + entry.d_name;
            if (SCE_S_ISDIR(entry.d_stat.st_mode))
                removeTree(child);
            else
                sceIoRemove(child.c_str());
        }
        sceIoDclose(dir);
    }
    sceIoRmdir(path.c_str());
}

bool copyFile(const std::string& from, const std::string& to)
{
    const SceUID in = sceIoOpen(from.c_str(), SCE_O_RDONLY, 0);
    if (in < 0)
        return false;
    makeParents(to);
    const SceUID out = sceIoOpen(to.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    bool ok = out >= 0;
    static uint8_t buffer[64 * 1024];
    int n;
    while (ok && (n = sceIoRead(in, buffer, sizeof(buffer))) > 0)
        ok = sceIoWrite(out, buffer, n) == n;
    sceIoClose(in);
    if (out >= 0)
        sceIoClose(out);
    return ok;
}

}
