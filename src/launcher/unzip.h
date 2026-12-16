// Portable pieces of the updater (no Vita calls, so they can be tested on a PC): SHA-256, raw DEFLATE (RFC 1951)
// and a ZIP reader for the release VPK.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace updater
{

// Hex SHA-256 (64 lowercase digits) of a buffer.
std::string sha256Hex(const uint8_t* data, size_t size);

// Inflates raw DEFLATE data into out (expected size known from the ZIP entry). False on corrupt input.
bool inflate(const uint8_t* in, size_t inSize, std::vector<uint8_t>& out, size_t expected);

struct ZipEntry
{
    std::string name;
    uint32_t method = 0;        // 0 stored, 8 deflate
    uint32_t crc = 0;
    uint32_t packedSize = 0;
    uint32_t size = 0;
    uint32_t localOffset = 0;
};

// Reads the central directory. False if the buffer is not a ZIP file.
bool zipEntries(const std::vector<uint8_t>& zip, std::vector<ZipEntry>& entries);

// Extracts one entry (checks the CRC-32). False on any error.
bool zipExtract(const std::vector<uint8_t>& zip, const ZipEntry& entry, std::vector<uint8_t>& out);

// "v0.8.1" / "0.8.1" -> compares numerically; >0 if a is newer than b.
int compareVersions(const std::string& a, const std::string& b);

}
