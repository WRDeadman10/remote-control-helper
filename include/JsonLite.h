#pragma once

#include <string>
#include <vector>

namespace RemoteControl {
namespace JsonLite {

// Minimal flat-JSON helpers shared by the native sender, the persisted host config and the unit tests.

inline std::string EscapeString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\r': out += "\\r"; break;
            case '\n': out += "\\n"; break;
            case '\t': out += "\\t"; break;
            default: out += c; break;
        }
    }
    return out;
}

inline std::string ExtractString(const std::string& json, const std::string& key) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return "";
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return "";
    size_t start = json.find('"', pos + 1);
    if (start == std::string::npos) return "";
    ++start;
    std::string val;
    for (size_t i = start; i < json.size(); ++i) {
        if (json[i] == '\\' && i + 1 < json.size()) {
            char n = json[++i];
            if (n == 'r') val += '\r';
            else if (n == 'n') val += '\n';
            else if (n == 't') val += '\t';
            else val += n;
        } else if (json[i] == '"') {
            break;
        } else {
            val += json[i];
        }
    }
    return val;
}

inline float ExtractFloat(const std::string& json, const std::string& key, float def = 0.0f) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return def;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return def;
    try {
        return std::stof(json.substr(pos + 1));
    } catch (...) {
        return def;
    }
}

inline int ExtractInt(const std::string& json, const std::string& key, int def = 0) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return def;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return def;
    try {
        return std::stoi(json.substr(pos + 1));
    } catch (...) {
        return def;
    }
}

inline bool ExtractBool(const std::string& json, const std::string& key, bool def = false) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return def;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return def;
    size_t t = json.find("true", pos + 1);
    size_t f = json.find("false", pos + 1);
    if (t != std::string::npos && (f == std::string::npos || t < f) && t - pos < 10) return true;
    if (f != std::string::npos && f - pos < 10) return false;
    return def;
}

inline std::vector<std::string> ExtractStringArray(const std::string& json, const std::string& key) {
    std::vector<std::string> result;
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return result;
    size_t arrStart = json.find('[', pos + needle.size());
    if (arrStart == std::string::npos) return result;
    size_t arrEnd = json.find(']', arrStart);
    if (arrEnd == std::string::npos) return result;
    std::string sub = json.substr(arrStart + 1, arrEnd - arrStart - 1);
    size_t cur = 0;
    while (cur < sub.size()) {
        size_t q1 = sub.find('"', cur);
        if (q1 == std::string::npos) break;
        size_t q2 = sub.find('"', q1 + 1);
        if (q2 == std::string::npos) break;
        result.push_back(sub.substr(q1 + 1, q2 - q1 - 1));
        cur = q2 + 1;
    }
    return result;
}

} // namespace JsonLite
} // namespace RemoteControl
