#pragma once

#include <Windows.h>

#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <string>

namespace d3d12on11::diag_config {

namespace {

inline bool ParseHex64(const std::string& text, uint64_t& out) {
    if (text.empty() || text.size() > 16) return false;
    for (char c : text) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
    }
    errno = 0;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text.c_str(), &end, 16);
    if (errno == ERANGE || !end || *end != '\0') return false;
    out = static_cast<uint64_t>(value);
    return true;
}

} // namespace

inline bool ParseDiagTargetTrio(const std::string& text, uint64_t& vs,
    uint64_t& ps0, uint64_t& ps1) {
    const auto sep1 = text.find(':');
    if (sep1 == std::string::npos) return false;
    const auto sep2 = text.find(':', sep1 + 1);
    if (sep2 == std::string::npos) return false;

    uint64_t parsedVs = 0;
    uint64_t parsedPs0 = 0;
    uint64_t parsedPs1 = 0;
    if (!ParseHex64(text.substr(0, sep1), parsedVs) ||
        !ParseHex64(text.substr(sep1 + 1, sep2 - sep1 - 1), parsedPs0) ||
        !ParseHex64(text.substr(sep2 + 1), parsedPs1))
        return false;

    vs = parsedVs;
    ps0 = parsedPs0;
    ps1 = parsedPs1;
    return true;
}

inline bool ParseDiagAuditCap(const std::string& text, UINT& cap) {
    if (text.empty()) return false;
    for (char c : text) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    }
    errno = 0;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(text.c_str(), &end, 10);
    if (errno == ERANGE || !end || *end != '\0' || parsed == 0 || parsed > 4096)
        return false;
    cap = static_cast<UINT>(parsed);
    return true;
}

} // namespace d3d12on11::diag_config
