#pragma once

// =============================================================================
// VENPOD effective-flag registry (header-only).
//
// Every environment read that goes through ReadUIntEnv/ReadIntEnv/ReadFloatEnv/
// ReadLowerEnvString in main_launcher.cpp is delegated here, which records the
// resolved value (env or default), the raw env string, the call-site default and
// the parse status. Snapshot() returns every flag actually resolved by the
// engine, so the A/B harness can prove an override took effect. Thread-safe
// (mutex); call sites are startup + a small number of per-frame re-reads.
// =============================================================================

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace VENPOD::Tools {

class EffectiveFlags {
public:
    struct Entry {
        std::string name;
        std::string type;          // "uint" | "int" | "float" | "string"
        std::string rawEnv;        // raw env string, empty when unset/empty
        std::string defaultValue;  // first-seen call-site default
        std::string resolved;      // canonical value the engine used (env or default)
        std::string effective;     // optional post-gating value; empty => resolved
        bool envSet = false;
        bool parsedOk = true;
        uint32_t reads = 0;
        std::vector<std::string> defaultsSeen;
    };

    static EffectiveFlags& Instance() {
        static EffectiveFlags instance;
        return instance;
    }

    uint32_t ReadUInt(const char* name, uint32_t fallback) {
        const char* value = std::getenv(name);
        const bool envSet = value != nullptr && value[0] != '\0';
        uint32_t parsed = fallback;
        bool ok = true;
        if (envSet) {
            char* end = nullptr;
            errno = 0;
            const unsigned long p = std::strtoul(value, &end, 10);
            if (end == value || errno == ERANGE || p > UINT32_MAX) {
                ok = false;
            } else {
                while (*end != '\0') {
                    if (!std::isspace(static_cast<unsigned char>(*end))) { ok = false; break; }
                    ++end;
                }
                if (value[0] == '-') ok = false;
                if (ok) parsed = static_cast<uint32_t>(p);
            }
        }
        Record(name, "uint", envSet ? value : "", envSet, std::to_string(fallback),
               std::to_string(parsed), ok);
        return parsed;
    }

    int32_t ReadInt(const char* name, int32_t fallback) {
        const char* value = std::getenv(name);
        const bool envSet = value != nullptr && value[0] != '\0';
        int32_t parsed = fallback;
        bool ok = true;
        if (envSet) {
            char* end = nullptr;
            errno = 0;
            const long p = std::strtol(value, &end, 10);
            if (end == value || errno == ERANGE ||
                p < static_cast<long>(INT32_MIN) || p > static_cast<long>(INT32_MAX)) {
                ok = false;
            } else {
                while (*end != '\0') {
                    if (!std::isspace(static_cast<unsigned char>(*end))) { ok = false; break; }
                    ++end;
                }
                if (ok) parsed = static_cast<int32_t>(p);
            }
        }
        Record(name, "int", envSet ? value : "", envSet, std::to_string(fallback),
               std::to_string(parsed), ok);
        return parsed;
    }

    float ReadFloat(const char* name, float fallback) {
        const char* value = std::getenv(name);
        const bool envSet = value != nullptr && value[0] != '\0';
        float parsed = fallback;
        bool ok = true;
        if (envSet) {
            char* end = nullptr;
            errno = 0;
            const float p = std::strtof(value, &end);
            if (end == value || errno == ERANGE || !std::isfinite(p)) {
                ok = false;
            } else {
                while (*end != '\0') {
                    if (!std::isspace(static_cast<unsigned char>(*end))) { ok = false; break; }
                    ++end;
                }
                if (ok) parsed = p;
            }
        }
        Record(name, "float", envSet ? value : "", envSet, FormatFloat(fallback),
               FormatFloat(parsed), ok);
        return parsed;
    }

    std::string ReadLowerString(const char* name, const char* fallbackValue) {
        const char* value = std::getenv(name);
        const bool envSet = value != nullptr && value[0] != '\0';
        std::string result = (envSet && value)
            ? std::string(value)
            : std::string(fallbackValue ? fallbackValue : "");
        std::transform(result.begin(), result.end(), result.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        Record(name, "string", envSet ? value : "", envSet,
               std::string(fallbackValue ? fallbackValue : ""), result, true);
        return result;
    }

    // Override the effective value after engine-side gating (e.g. a flag ANDed
    // with sparseBackendRequested). Harness asserts on `effective` when present.
    void NoteEffective(const char* name, const std::string& value) {
        std::lock_guard<std::mutex> lock(m_mutex);
        Entry& e = m_entries[name];
        if (e.name.empty()) {
            e.name = name;
            e.type = "effective";
        }
        e.effective = value;
        if (e.resolved.empty()) e.resolved = value;
    }

    std::vector<Entry> Snapshot() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::vector<Entry> out;
        out.reserve(m_entries.size());
        for (const auto& kv : m_entries) out.push_back(kv.second);
        std::sort(out.begin(), out.end(),
                  [](const Entry& a, const Entry& b) { return a.name < b.name; });
        return out;
    }

private:
    static std::string FormatFloat(float v) {
        std::ostringstream ss;
        ss << std::setprecision(9) << v;
        return ss.str();
    }

    void Record(const char* name, const char* type, const std::string& raw, bool envSet,
                const std::string& defaultStr, const std::string& resolved, bool parsedOk) {
        std::lock_guard<std::mutex> lock(m_mutex);
        Entry& e = m_entries[name];
        if (e.name.empty()) {
            e.name = name;
            e.defaultValue = defaultStr;
        }
        e.type = type;
        e.rawEnv = raw;
        e.envSet = envSet;
        e.resolved = resolved;
        e.parsedOk = parsedOk;
        ++e.reads;
        if (std::find(e.defaultsSeen.begin(), e.defaultsSeen.end(), defaultStr) ==
            e.defaultsSeen.end()) {
            e.defaultsSeen.push_back(defaultStr);
        }
    }

    mutable std::mutex m_mutex;
    std::unordered_map<std::string, Entry> m_entries;
};

}  // namespace VENPOD::Tools
