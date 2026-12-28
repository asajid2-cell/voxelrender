#pragma once

// =============================================================================
// VENPOD shader-file hash guard (header-only, read-only).
//
// Hashes every file under the runtime shader root (assets/shaders in build/bin,
// the tree the engine actually compiles) with FNV-1a 64 over
//   relative-path + '\0' + file bytes
// sorted by relative path, plus an aggregate over (path, hash) pairs. Recorded
// in bridge state at startup so an A/B run with different shader files is
// detected/invalidated. Does not compile or modify anything.
// =============================================================================

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace VENPOD::Tools::ShaderGuard {

constexpr uint64_t kFnvOffset = 14695981039346656037ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

inline uint64_t Fnv1aAppend(uint64_t hash, const void* data, size_t size) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < size; ++i) {
        hash ^= static_cast<uint64_t>(bytes[i]);
        hash *= kFnvPrime;
    }
    return hash;
}

inline uint64_t Fnv1a(const void* data, size_t size) {
    return Fnv1aAppend(kFnvOffset, data, size);
}

inline std::string Hex16(uint64_t value) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(value));
    return std::string(buf);
}

inline std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

inline bool ReadFileBytes(const std::filesystem::path& path, std::string& out) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > (512ull << 20)) return false;
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.resize(static_cast<size_t>(size));
    if (size > 0 && !f.read(out.data(), static_cast<std::streamsize>(size))) return false;
    return true;
}

inline std::string SnapshotJson(const std::string& rootUtf8) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path root(rootUtf8);
    const bool exists = fs::exists(root, ec) && fs::is_directory(root, ec);
    std::vector<std::pair<std::string, uint64_t>> fileHashes;
    uint64_t totalBytes = 0;
    std::vector<std::string> errors;
    if (exists) {
        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
             it != end && !ec; it.increment(ec)) {
            std::error_code e2;
            if (!it->is_regular_file(e2)) continue;
            const fs::path rel = fs::relative(it->path(), root, e2);
            if (e2) continue;
            std::string relStr = rel.generic_string();
            std::string bytes;
            if (!ReadFileBytes(it->path(), bytes)) {
                errors.push_back(relStr);
                continue;
            }
            totalBytes += bytes.size();
            uint64_t h = kFnvOffset;
            h = Fnv1aAppend(h, relStr.data(), relStr.size());
            const char nul = '\0';
            h = Fnv1aAppend(h, &nul, 1);
            if (!bytes.empty()) h = Fnv1aAppend(h, bytes.data(), bytes.size());
            fileHashes.emplace_back(std::move(relStr), h);
        }
    }
    std::sort(fileHashes.begin(), fileHashes.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    uint64_t aggregate = kFnvOffset;
    for (const auto& fh : fileHashes) {
        const std::string hex = Hex16(fh.second);
        aggregate = Fnv1aAppend(aggregate, fh.first.data(), fh.first.size());
        const char nul = '\0';
        aggregate = Fnv1aAppend(aggregate, &nul, 1);
        aggregate = Fnv1aAppend(aggregate, hex.data(), hex.size());
        const char nl = '\n';
        aggregate = Fnv1aAppend(aggregate, &nl, 1);
    }
    std::string raymarchFile;
    uint64_t raymarchHash = 0;
    for (const auto& fh : fileHashes) {
        if (fh.first.size() >= 17 &&
            fh.first.compare(fh.first.size() - 17, 17, "PS_Raymarch.hlsl") == 0) {
            raymarchFile = fh.first;
            raymarchHash = fh.second;
            break;
        }
    }
    std::string j = "{";
    j += "\"root\":\"" + JsonEscape(rootUtf8) + "\",";
    j += std::string("\"exists\":") + (exists ? "true" : "false") + ",";
    j += "\"file_count\":" + std::to_string(fileHashes.size()) + ",";
    j += "\"total_bytes\":" + std::to_string(totalBytes) + ",";
    j += "\"aggregate\":\"" + Hex16(aggregate) + "\",";
    j += "\"raymarch\":{\"file\":\"" + JsonEscape(raymarchFile) + "\",\"hash\":\"" +
         Hex16(raymarchHash) + "\"},";
    j += "\"files\":{";
    bool first = true;
    for (const auto& fh : fileHashes) {
        if (!first) j += ",";
        first = false;
        j += "\"" + JsonEscape(fh.first) + "\":\"" + Hex16(fh.second) + "\"";
    }
    j += "},\"errors\":[";
    first = true;
    for (const auto& e : errors) {
        if (!first) j += ",";
        first = false;
        j += "\"" + JsonEscape(e) + "\"";
    }
    j += "]}";
    return j;
}

}  // namespace VENPOD::Tools::ShaderGuard
