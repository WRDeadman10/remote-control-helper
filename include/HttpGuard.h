#pragma once

#include <algorithm>
#include <cctype>
#include <map>
#include <string>

namespace RemoteControl {
namespace HttpGuard {

// Pure helpers (no sockets, no Windows APIs) that decide which web pages may talk to the loopback server.
// The server only listens on 127.0.0.1, but any website open in the user's browser can still send requests there, so
// every request is checked for: a loopback Host header (blocks DNS rebinding), a well-formed Origin, and whether that
// Origin is one the user has allowed.

struct HttpRequest {
    std::string method;
    std::string path;                          // without the query string
    std::string query;
    std::map<std::string, std::string> headers; // lower-case names, trimmed values
    std::string body;

    std::string Header(const std::string& lowerName) const {
        auto it = headers.find(lowerName);
        return it == headers.end() ? std::string() : it->second;
    }
};

inline std::string ToLower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

inline std::string Trim(const std::string& value) {
    size_t begin = 0;
    size_t end = value.size();
    while (begin < end && (value[begin] == ' ' || value[begin] == '\t')) ++begin;
    while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t' || value[end - 1] == '\r')) --end;
    return value.substr(begin, end - begin);
}

// Splits "METHOD /path?query HTTP/1.1\r\nName: value\r\n...\r\n\r\nbody". Returns false for anything that is not a
// complete, well-formed request head. Header names are matched case-insensitively, as HTTP requires.
inline bool ParseHttpRequest(const std::string& raw, HttpRequest& out) {
    out = HttpRequest();
    size_t headEnd = raw.find("\r\n\r\n");
    size_t separatorLength = 4;
    if (headEnd == std::string::npos) {
        headEnd = raw.find("\n\n");
        separatorLength = 2;
    }
    if (headEnd == std::string::npos) {
        return false;
    }

    const std::string head = raw.substr(0, headEnd);
    out.body = raw.substr(headEnd + separatorLength);

    size_t lineEnd = head.find('\n');
    std::string requestLine = Trim(head.substr(0, lineEnd == std::string::npos ? head.size() : lineEnd));
    size_t firstSpace = requestLine.find(' ');
    size_t lastSpace = requestLine.rfind(' ');
    if (firstSpace == std::string::npos || lastSpace == firstSpace) {
        return false;
    }
    out.method = requestLine.substr(0, firstSpace);
    std::string target = Trim(requestLine.substr(firstSpace + 1, lastSpace - firstSpace - 1));
    if (out.method.empty() || target.empty() || target[0] != '/') {
        return false;
    }
    size_t queryPos = target.find('?');
    out.path = target.substr(0, queryPos);
    out.query = queryPos == std::string::npos ? std::string() : target.substr(queryPos + 1);

    size_t pos = lineEnd == std::string::npos ? head.size() : lineEnd + 1;
    while (pos < head.size()) {
        size_t next = head.find('\n', pos);
        std::string line = head.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
        pos = next == std::string::npos ? head.size() : next + 1;
        line = Trim(line);
        if (line.empty()) {
            continue;
        }
        size_t colon = line.find(':');
        if (colon == std::string::npos || colon == 0) {
            return false;
        }
        std::string name = ToLower(Trim(line.substr(0, colon)));
        std::string value = Trim(line.substr(colon + 1));
        if (out.headers.find(name) != out.headers.end() && (name == "host" || name == "origin" || name == "content-length")) {
            return false; // duplicate security-relevant header: ambiguous, refuse
        }
        out.headers[name] = value;
    }
    return true;
}

inline bool IsLoopbackHost(const std::string& host) {
    const std::string h = ToLower(host);
    if (h == "localhost" || h == "[::1]") {
        return true;
    }
    if (h.rfind("127.", 0) == 0) {
        size_t dots = static_cast<size_t>(std::count(h.begin(), h.end(), '.'));
        return dots == 3 && std::all_of(h.begin(), h.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) || c == '.'; });
    }
    return false;
}

// "http://Example.com:80/" -> "http://example.com". Returns "" unless the value is exactly scheme://host[:port].
inline std::string NormalizeOrigin(const std::string& raw) {
    std::string value = ToLower(Trim(raw));
    std::string scheme;
    if (value.rfind("http://", 0) == 0) {
        scheme = "http";
        value = value.substr(7);
    } else if (value.rfind("https://", 0) == 0) {
        scheme = "https";
        value = value.substr(8);
    } else {
        return "";
    }
    while (!value.empty() && value.back() == '/') {
        value.pop_back();
    }
    if (value.empty()) {
        return "";
    }

    std::string host = value;
    std::string port;
    if (value[0] == '[') {
        size_t close = value.find(']');
        if (close == std::string::npos) return "";
        host = value.substr(0, close + 1);
        std::string rest = value.substr(close + 1);
        if (!rest.empty()) {
            if (rest[0] != ':') return "";
            port = rest.substr(1);
        }
        for (size_t i = 1; i + 1 < host.size(); ++i) {
            char c = host[i];
            if (!(std::isxdigit(static_cast<unsigned char>(c)) || c == ':')) return "";
        }
    } else {
        size_t colon = value.find(':');
        if (colon != std::string::npos) {
            host = value.substr(0, colon);
            port = value.substr(colon + 1);
        }
        if (host.empty()) return "";
        for (char c : host) {
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-')) return "";
        }
    }

    if (!port.empty()) {
        if (port.size() > 5 || !std::all_of(port.begin(), port.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; })) {
            return "";
        }
        int portNumber = std::stoi(port);
        if (portNumber < 1 || portNumber > 65535) return "";
        if ((scheme == "http" && portNumber == 80) || (scheme == "https" && portNumber == 443)) {
            port.clear();
        } else {
            port = std::to_string(portNumber);
        }
    }
    return scheme + "://" + host + (port.empty() ? "" : ":" + port);
}

inline std::string HostOfOrigin(const std::string& normalizedOrigin) {
    size_t schemeEnd = normalizedOrigin.find("://");
    if (schemeEnd == std::string::npos) return "";
    std::string rest = normalizedOrigin.substr(schemeEnd + 3);
    if (!rest.empty() && rest[0] == '[') {
        size_t close = rest.find(']');
        return close == std::string::npos ? std::string() : rest.substr(0, close + 1);
    }
    size_t colon = rest.find(':');
    return colon == std::string::npos ? rest : rest.substr(0, colon);
}

inline bool IsLoopbackOrigin(const std::string& normalizedOrigin) {
    return !normalizedOrigin.empty() && IsLoopbackHost(HostOfOrigin(normalizedOrigin));
}

// The Host header must name this very server. A DNS-rebinding page (evil.com resolving to 127.0.0.1) sends its own
// name here, so refusing every non-loopback Host closes that route. serverPort is the port actually listened on.
inline bool IsAllowedHostHeader(const std::string& hostHeader, int serverPort) {
    const std::string host = ToLower(Trim(hostHeader));
    if (host.empty()) {
        return false;
    }
    std::string name = host;
    std::string port;
    if (host[0] == '[') {
        size_t close = host.find(']');
        if (close == std::string::npos) return false;
        name = host.substr(0, close + 1);
        std::string rest = host.substr(close + 1);
        if (!rest.empty()) {
            if (rest[0] != ':') return false;
            port = rest.substr(1);
        }
    } else {
        size_t colon = host.find(':');
        if (colon != std::string::npos) {
            name = host.substr(0, colon);
            port = host.substr(colon + 1);
        }
    }
    if (!IsLoopbackHost(name)) {
        return false;
    }
    return port.empty() || port == std::to_string(serverPort);
}

// Server addresses are compared without caring whether the page said "localhost" or "127.0.0.1".
inline std::string CanonicalServerOrigin(const std::string& url) {
    std::string value = Trim(url);
    if (value.rfind("ws://", 0) == 0) {
        value = "http://" + value.substr(5);
    } else if (value.rfind("wss://", 0) == 0) {
        value = "https://" + value.substr(6);
    }
    size_t schemeEnd = value.find("://");
    if (schemeEnd == std::string::npos) {
        return "";
    }
    size_t pathStart = value.find('/', schemeEnd + 3);
    if (pathStart != std::string::npos) {
        value = value.substr(0, pathStart);
    }
    std::string normalized = NormalizeOrigin(value);
    if (normalized.empty()) {
        return "";
    }
    std::string host = HostOfOrigin(normalized);
    if (IsLoopbackHost(host)) {
        size_t hostPos = normalized.find(host);
        normalized.replace(hostPos, host.size(), "127.0.0.1");
    }
    return normalized;
}

// A server address the native sender can actually open (it would otherwise throw inside the WebSocket client).
inline bool IsValidServerUrl(const std::string& url) {
    const std::string value = Trim(url);
    const bool schemeOk = value.rfind("http://", 0) == 0 || value.rfind("https://", 0) == 0 ||
                          value.rfind("ws://", 0) == 0 || value.rfind("wss://", 0) == 0;
    return schemeOk && !CanonicalServerOrigin(value).empty();
}

} // namespace HttpGuard
} // namespace RemoteControl
