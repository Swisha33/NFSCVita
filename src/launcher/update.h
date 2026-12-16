// Update check in the launcher: the newest GitHub release of Swisha33/NFSCVita, downloaded VPK, installed by
// replacing the app's files in ux0:app/NFSCVITA0 (update.cpp).
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace updater
{

struct Release
{
    std::string tag;            // "v0.8.2"
    std::string name;           // "v0.8.2 — ..."
    std::string vpkUrl;
    std::string vpkSha256;      // from the API's asset "digest" (fetched with all certificate checks)
};

// Starts the network libraries; false when there is no Wi-Fi connection (no waiting).
bool netStart();

// Newest release (pre-releases included). False on any network or parse error.
bool latestRelease(Release& release);

// Downloads url into out; progress(done, total) is called while reading (total 0 when unknown).
// pinned: the caller checks the content's SHA-256, so a redirect to GitHub's asset host may use plain HTTP (the
// Vita's TLS cannot talk to that host).
bool download(const std::string& url, std::vector<uint8_t>& out,
              const std::function<void(uint64_t, uint64_t)>& progress, bool pinned = false);

// The unpacked update, installed by the updater app.
const char* const PackageFolder = "ux0:temp/nfscvita_update";

// Checks the VPK against the release's SHA-256, saves it to ux0:data/NFSCVITA/update/, unpacks it into PackageFolder
// and deletes the VPK. error says what failed.
bool unpack(const std::vector<uint8_t>& vpk, const std::string& sha256, std::string& error,
            const std::function<void(const std::string&)>& status);

void removeTree(const std::string& path);
bool copyFile(const std::string& from, const std::string& to);

}
