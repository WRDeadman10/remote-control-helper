#pragma once

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>
#include <vector>

namespace RemoteControl {
namespace JsonLite {

// Minimal flat-JSON helpers shared by the loopback server, the native sender, the persisted host config and the unit tests.
// Keys are matched only where they really are object keys (never inside a string value), values are read from the
// position right after the colon, and strings are unescaped, so untrusted input cannot confuse one field with another.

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
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    static const char hex[] = "0123456789abcdef";
                    out += "\\u00";
                    out += hex[(static_cast<unsigned char>(c) >> 4) & 0xF];
                    out += hex[static_cast<unsigned char>(c) & 0xF];
                } else {
                    out += c;
                }
                break;
        }
    }
    return out;
}

namespace Detail {

inline bool IsSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline void AppendUtf8(std::string& out, unsigned int codePoint) {
    if (codePoint < 0x80) {
        out += static_cast<char>(codePoint);
    } else if (codePoint < 0x800) {
        out += static_cast<char>(0xC0 | (codePoint >> 6));
        out += static_cast<char>(0x80 | (codePoint & 0x3F));
    } else if (codePoint < 0x10000) {
        out += static_cast<char>(0xE0 | (codePoint >> 12));
        out += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (codePoint & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (codePoint >> 18));
        out += static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (codePoint & 0x3F));
    }
}

inline bool ParseHex4(const std::string& json, size_t pos, unsigned int& value) {
    if (pos + 4 > json.size()) {
        return false;
    }
    value = 0;
    for (size_t i = 0; i < 4; ++i) {
        char c = json[pos + i];
        value <<= 4;
        if (c >= '0' && c <= '9') value |= static_cast<unsigned int>(c - '0');
        else if (c >= 'a' && c <= 'f') value |= static_cast<unsigned int>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') value |= static_cast<unsigned int>(c - 'A' + 10);
        else return false;
    }
    return true;
}

// Reads the JSON string whose opening quote is at json[pos]. On success returns true, stores the unescaped UTF-8 value
// and sets end to the index just after the closing quote.
inline bool ParseString(const std::string& json, size_t pos, std::string& value, size_t& end) {
    if (pos >= json.size() || json[pos] != '"') {
        return false;
    }
    value.clear();
    size_t i = pos + 1;
    while (i < json.size()) {
        char c = json[i];
        if (c == '"') {
            end = i + 1;
            return true;
        }
        if (c != '\\') {
            value += c;
            ++i;
            continue;
        }
        if (i + 1 >= json.size()) {
            return false;
        }
        char n = json[i + 1];
        i += 2;
        switch (n) {
            case 'n': value += '\n'; break;
            case 'r': value += '\r'; break;
            case 't': value += '\t'; break;
            case 'b': value += '\b'; break;
            case 'f': value += '\f'; break;
            case '/': value += '/'; break;
            case '\\': value += '\\'; break;
            case '"': value += '"'; break;
            case 'u': {
                unsigned int code = 0;
                if (!ParseHex4(json, i, code)) {
                    return false;
                }
                i += 4;
                if (code >= 0xD800 && code <= 0xDBFF && i + 6 <= json.size() && json[i] == '\\' && json[i + 1] == 'u') {
                    unsigned int low = 0;
                    if (ParseHex4(json, i + 2, low) && low >= 0xDC00 && low <= 0xDFFF) {
                        code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                        i += 6;
                    }
                }
                AppendUtf8(value, code);
                break;
            }
            default: value += n; break;
        }
    }
    return false;
}

// Index of the first character of the value that belongs to the object key "key", or npos.
inline size_t FindValueStart(const std::string& json, const std::string& key) {
    size_t i = 0;
    while (i < json.size()) {
        if (json[i] != '"') {
            ++i;
            continue;
        }
        std::string token;
        size_t end = 0;
        if (!ParseString(json, i, token, end)) {
            return std::string::npos;
        }
        size_t k = end;
        while (k < json.size() && IsSpace(json[k])) ++k;
        if (k < json.size() && json[k] == ':' && token == key) {
            ++k;
            while (k < json.size() && IsSpace(json[k])) ++k;
            return k;
        }
        i = end;
    }
    return std::string::npos;
}

inline bool StartsWithWord(const std::string& json, size_t pos, const char* word) {
    size_t length = std::char_traits<char>::length(word);
    if (json.compare(pos, length, word) != 0) {
        return false;
    }
    size_t after = pos + length;
    return after >= json.size() || json[after] == ',' || json[after] == '}' || json[after] == ']' || IsSpace(json[after]);
}

} // namespace Detail

inline std::string ExtractString(const std::string& json, const std::string& key) {
    size_t pos = Detail::FindValueStart(json, key);
    if (pos == std::string::npos) return "";
    std::string value;
    size_t end = 0;
    if (!Detail::ParseString(json, pos, value, end)) return "";
    return value;
}

inline float ExtractFloat(const std::string& json, const std::string& key, float def = 0.0f) {
    size_t pos = Detail::FindValueStart(json, key);
    if (pos == std::string::npos || pos >= json.size()) return def;
    char first = json[pos];
    if (!(std::isdigit(static_cast<unsigned char>(first)) || first == '-' || first == '.')) return def;
    const char* begin = json.c_str() + pos;
    char* end = nullptr;
    double parsed = std::strtod(begin, &end);
    if (end == begin || !std::isfinite(parsed)) return def;
    if (parsed > 3.0e38) parsed = 3.0e38;
    if (parsed < -3.0e38) parsed = -3.0e38;
    return static_cast<float>(parsed);
}

inline int ExtractInt(const std::string& json, const std::string& key, int def = 0) {
    size_t pos = Detail::FindValueStart(json, key);
    if (pos == std::string::npos || pos >= json.size()) return def;
    char first = json[pos];
    if (!(std::isdigit(static_cast<unsigned char>(first)) || first == '-' || first == '.')) return def;
    const char* begin = json.c_str() + pos;
    char* end = nullptr;
    double parsed = std::strtod(begin, &end);
    if (end == begin || !std::isfinite(parsed)) return def;
    // Casting an out-of-range double to int is undefined behaviour: clamp first.
    if (parsed >= static_cast<double>(std::numeric_limits<int>::max())) return std::numeric_limits<int>::max();
    if (parsed <= static_cast<double>(std::numeric_limits<int>::min())) return std::numeric_limits<int>::min();
    return static_cast<int>(parsed);
}

inline bool ExtractBool(const std::string& json, const std::string& key, bool def = false) {
    size_t pos = Detail::FindValueStart(json, key);
    if (pos == std::string::npos || pos >= json.size()) return def;
    if (Detail::StartsWithWord(json, pos, "true")) return true;
    if (Detail::StartsWithWord(json, pos, "false")) return false;
    return def;
}

inline std::vector<std::string> ExtractStringArray(const std::string& json, const std::string& key) {
    std::vector<std::string> result;
    size_t pos = Detail::FindValueStart(json, key);
    if (pos == std::string::npos || pos >= json.size() || json[pos] != '[') return result;
    ++pos;
    while (pos < json.size()) {
        while (pos < json.size() && (Detail::IsSpace(json[pos]) || json[pos] == ',')) ++pos;
        if (pos >= json.size() || json[pos] == ']') break;
        std::string item;
        size_t end = 0;
        if (!Detail::ParseString(json, pos, item, end)) break;
        result.push_back(item);
        pos = end;
    }
    return result;
}

} // namespace JsonLite
} // namespace RemoteControl
