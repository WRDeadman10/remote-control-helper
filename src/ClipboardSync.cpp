#include "ClipboardSync.h"
#include "JsonLite.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <random>

namespace RemoteControl {

namespace {

constexpr char Base64Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr uint64_t FnvOffsetBasis = 0xcbf29ce484222325ULL;
constexpr uint64_t FnvPrime = 0x100000001b3ULL;

void LogInfo(const std::string& text) {
    std::cout << "[CLIPBOARD] " << text << std::endl;
}

void LogWarning(const std::string& text) {
    std::cerr << "[CLIPBOARD] " << text << std::endl;
}

int64_t SteadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

const std::array<int8_t, 256>& Base64DecodeTable() {
    static const std::array<int8_t, 256> table = []() {
        std::array<int8_t, 256> built;
        built.fill(-1);
        for (int i = 0; i < 64; ++i) {
            built[static_cast<unsigned char>(Base64Alphabet[i])] = static_cast<int8_t>(i);
        }
        return built;
    }();
    return table;
}

// A flat JSON object: string, number, boolean and null values only. The clipboard messages are flat, so nested values,
// duplicate keys and trailing text are treated as malformed instead of guessing which field a reader meant.
struct FlatValue {
    enum class Type { String, Number, Boolean, Null };
    Type type = Type::Null;
    std::string text;
    bool boolean = false;
};

using FlatObject = std::map<std::string, FlatValue>;

void SkipSpaces(const std::string& json, size_t& pos) {
    while (pos < json.size() && JsonLite::Detail::IsSpace(json[pos])) {
        ++pos;
    }
}

bool MatchLiteral(const std::string& json, size_t& pos, const char* literal) {
    const size_t length = std::char_traits<char>::length(literal);
    if (json.compare(pos, length, literal) != 0) {
        return false;
    }
    const size_t after = pos + length;
    if (after < json.size()) {
        const char next = json[after];
        if (next != ',' && next != '}' && !JsonLite::Detail::IsSpace(next)) {
            return false;
        }
    }
    pos = after;
    return true;
}

bool ParseFlatObject(const std::string& json, FlatObject& out) {
    out.clear();
    size_t pos = 0;
    SkipSpaces(json, pos);
    if (pos >= json.size() || json[pos] != '{') {
        return false;
    }
    ++pos;
    SkipSpaces(json, pos);
    if (pos < json.size() && json[pos] == '}') {
        ++pos;
        SkipSpaces(json, pos);
        return pos == json.size();
    }

    while (true) {
        SkipSpaces(json, pos);
        std::string key;
        size_t end = 0;
        if (!JsonLite::Detail::ParseString(json, pos, key, end)) {
            return false;
        }
        pos = end;
        SkipSpaces(json, pos);
        if (pos >= json.size() || json[pos] != ':') {
            return false;
        }
        ++pos;
        SkipSpaces(json, pos);
        if (pos >= json.size()) {
            return false;
        }

        FlatValue value;
        const char first = json[pos];
        if (first == '"') {
            value.type = FlatValue::Type::String;
            if (!JsonLite::Detail::ParseString(json, pos, value.text, end)) {
                return false;
            }
            pos = end;
        } else if (first == 't') {
            value.type = FlatValue::Type::Boolean;
            value.boolean = true;
            if (!MatchLiteral(json, pos, "true")) {
                return false;
            }
        } else if (first == 'f') {
            value.type = FlatValue::Type::Boolean;
            value.boolean = false;
            if (!MatchLiteral(json, pos, "false")) {
                return false;
            }
        } else if (first == 'n') {
            value.type = FlatValue::Type::Null;
            if (!MatchLiteral(json, pos, "null")) {
                return false;
            }
        } else if (first == '-' || (first >= '0' && first <= '9')) {
            value.type = FlatValue::Type::Number;
            while (pos < json.size()) {
                const char c = json[pos];
                if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E') {
                    value.text += c;
                    ++pos;
                } else {
                    break;
                }
            }
        } else {
            return false; // nested object or array, or garbage
        }

        if (!out.emplace(std::move(key), std::move(value)).second) {
            return false; // duplicate key
        }

        SkipSpaces(json, pos);
        if (pos >= json.size()) {
            return false;
        }
        if (json[pos] == ',') {
            ++pos;
            continue;
        }
        if (json[pos] == '}') {
            ++pos;
            break;
        }
        return false;
    }

    SkipSpaces(json, pos);
    return pos == json.size();
}

bool ReadStringField(const FlatObject& fields, const char* key, std::string& out) {
    const FlatObject::const_iterator it = fields.find(key);
    if (it == fields.end() || it->second.type != FlatValue::Type::String) {
        return false;
    }
    out = it->second.text;
    return true;
}

// Canonical JSON integers only: no sign, fraction, exponent or leading zeros.
bool ReadUnsignedField(const FlatObject& fields, const char* key, size_t& out) {
    const FlatObject::const_iterator it = fields.find(key);
    if (it == fields.end() || it->second.type != FlatValue::Type::Number) {
        return false;
    }
    const std::string& text = it->second.text;
    if (text.empty() || text.size() > 12 || (text.size() > 1 && text[0] == '0')) {
        return false;
    }
    uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10 + static_cast<uint64_t>(c - '0');
    }
    out = static_cast<size_t>(value);
    return true;
}

size_t ExpectedChunkBytes(size_t index, size_t total, size_t size) {
    return index + 1 < total ? ClipboardLimits::ChunkRawBytes : size - (total - 1) * ClipboardLimits::ChunkRawBytes;
}

} // namespace

const char* ClipboardKindName(ClipboardKind kind) {
    return kind == ClipboardKind::Image ? "image" : "text";
}

const char* ClipboardKindMime(ClipboardKind kind) {
    return kind == ClipboardKind::Image ? "image/png" : "text/plain";
}

size_t ClipboardKindLimit(ClipboardKind kind) {
    return kind == ClipboardKind::Image ? ClipboardLimits::MaxImageBytes : ClipboardLimits::MaxTextBytes;
}

bool IsClipboardControlType(const std::string& type) {
    return type == ClipboardMessageType || type == ClipboardSubscribeType;
}

std::string Base64Encode(const uint8_t* data, size_t length) {
    std::string out;
    out.reserve(((length + 2) / 3) * 4);
    size_t i = 0;
    for (; i + 3 <= length; i += 3) {
        const uint32_t triple = (static_cast<uint32_t>(data[i]) << 16) | (static_cast<uint32_t>(data[i + 1]) << 8) | data[i + 2];
        out += Base64Alphabet[(triple >> 18) & 0x3F];
        out += Base64Alphabet[(triple >> 12) & 0x3F];
        out += Base64Alphabet[(triple >> 6) & 0x3F];
        out += Base64Alphabet[triple & 0x3F];
    }
    const size_t rest = length - i;
    if (rest == 1) {
        const uint32_t triple = static_cast<uint32_t>(data[i]) << 16;
        out += Base64Alphabet[(triple >> 18) & 0x3F];
        out += Base64Alphabet[(triple >> 12) & 0x3F];
        out += "==";
    } else if (rest == 2) {
        const uint32_t triple = (static_cast<uint32_t>(data[i]) << 16) | (static_cast<uint32_t>(data[i + 1]) << 8);
        out += Base64Alphabet[(triple >> 18) & 0x3F];
        out += Base64Alphabet[(triple >> 12) & 0x3F];
        out += Base64Alphabet[(triple >> 6) & 0x3F];
        out += '=';
    }
    return out;
}

std::string Base64Encode(const std::vector<uint8_t>& data) {
    return Base64Encode(data.data(), data.size());
}

bool Base64Decode(const std::string& text, std::vector<uint8_t>& out) {
    out.clear();
    if (text.size() % 4 != 0) {
        return false;
    }
    const std::array<int8_t, 256>& table = Base64DecodeTable();
    out.reserve(text.size() / 4 * 3);
    for (size_t i = 0; i < text.size(); i += 4) {
        const bool lastQuad = (i + 4 == text.size());
        int values[4] = {0, 0, 0, 0};
        int padding = 0;
        for (size_t j = 0; j < 4; ++j) {
            const char c = text[i + j];
            if (c == '=') {
                if (!lastQuad || j < 2) {
                    out.clear();
                    return false;
                }
                ++padding;
            } else {
                const int decoded = table[static_cast<unsigned char>(c)];
                if (padding > 0 || decoded < 0) {
                    out.clear();
                    return false;
                }
                values[j] = decoded;
            }
        }
        // Bits that do not belong to a byte must be zero, otherwise two different texts would decode to the same bytes.
        if ((padding == 2 && (values[1] & 0x0F) != 0) || (padding == 1 && (values[2] & 0x03) != 0)) {
            out.clear();
            return false;
        }
        const uint32_t triple = (static_cast<uint32_t>(values[0]) << 18) | (static_cast<uint32_t>(values[1]) << 12) |
                                (static_cast<uint32_t>(values[2]) << 6) | static_cast<uint32_t>(values[3]);
        out.push_back(static_cast<uint8_t>((triple >> 16) & 0xFF));
        if (padding < 2) {
            out.push_back(static_cast<uint8_t>((triple >> 8) & 0xFF));
        }
        if (padding < 1) {
            out.push_back(static_cast<uint8_t>(triple & 0xFF));
        }
    }
    return true;
}

uint64_t Fnv1a64(const uint8_t* data, size_t length) {
    uint64_t hash = FnvOffsetBasis;
    for (size_t i = 0; i < length; ++i) {
        hash ^= data[i];
        hash *= FnvPrime;
    }
    return hash;
}

uint64_t Fnv1a64(const std::vector<uint8_t>& data) {
    return Fnv1a64(data.data(), data.size());
}

std::string FormatHash64(uint64_t hash) {
    static const char digits[] = "0123456789abcdef";
    std::string text(16, '0');
    for (int i = 15; i >= 0; --i) {
        text[static_cast<size_t>(i)] = digits[hash & 0xF];
        hash >>= 4;
    }
    return text;
}

std::string Fnv1a64Hex(const std::vector<uint8_t>& data) {
    return FormatHash64(Fnv1a64(data));
}

bool IsValidClipboardTransferId(const std::string& id) {
    if (id.empty() || id.size() > ClipboardLimits::MaxTransferIdLength) {
        return false;
    }
    for (char c : id) {
        const bool allowed = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!allowed) {
            return false;
        }
    }
    return true;
}

std::string GenerateClipboardTransferId() {
    static std::atomic<uint64_t> counter{0};
    static const char alphabet[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    thread_local std::mt19937_64 engine([]() {
        std::random_device device;
        return (static_cast<uint64_t>(device()) << 32) ^ static_cast<uint64_t>(device());
    }());

    // "h" marks the helper as the sender, then random characters, then a process-wide counter so two ids never collide.
    std::string id = "h";
    uint64_t random = engine();
    for (int i = 0; i < 8; ++i) {
        id += alphabet[random % 36];
        random /= 36;
    }
    uint64_t sequence = counter.fetch_add(1) + 1;
    do {
        id += alphabet[sequence % 36];
        sequence /= 36;
    } while (sequence > 0);
    return id;
}

std::vector<std::string> BuildClipboardMessages(ClipboardKind kind, const std::vector<uint8_t>& bytes,
                                                const ClipboardIdGenerator& idGenerator) {
    std::vector<std::string> messages;
    if (bytes.empty() || bytes.size() > ClipboardKindLimit(kind) || !idGenerator) {
        return messages;
    }
    const std::string id = idGenerator();
    if (!IsValidClipboardTransferId(id)) {
        return messages;
    }

    const size_t total = (bytes.size() + ClipboardLimits::ChunkRawBytes - 1) / ClipboardLimits::ChunkRawBytes;
    messages.reserve(total);
    const std::string header = std::string("{\"type\":\"") + ClipboardMessageType + "\",\"id\":\"" + id + "\",\"kind\":\"" +
                               ClipboardKindName(kind) + "\",\"mime\":\"" + ClipboardKindMime(kind) + "\",\"index\":";
    const std::string tail = ",\"total\":" + std::to_string(total) + ",\"size\":" + std::to_string(bytes.size()) + ",\"data\":\"";
    for (size_t index = 0; index < total; ++index) {
        const size_t offset = index * ClipboardLimits::ChunkRawBytes;
        const size_t length = std::min(ClipboardLimits::ChunkRawBytes, bytes.size() - offset);
        std::string message = header + std::to_string(index) + tail;
        message += Base64Encode(bytes.data() + offset, length);
        message += "\"}";
        messages.push_back(std::move(message));
    }
    return messages;
}

bool ValidateClipboardChunk(const ClipboardChunk& chunk) {
    if (!IsValidClipboardTransferId(chunk.id)) {
        return false;
    }
    if (chunk.kind != ClipboardKind::Text && chunk.kind != ClipboardKind::Image) {
        return false;
    }
    if (chunk.total < 1 || chunk.total > ClipboardLimits::MaxTotalChunks || chunk.index >= chunk.total) {
        return false;
    }
    if (chunk.size < 1 || chunk.size > ClipboardKindLimit(chunk.kind)) {
        return false;
    }
    if (chunk.total * ClipboardLimits::ChunkRawBytes < chunk.size || (chunk.total - 1) * ClipboardLimits::ChunkRawBytes >= chunk.size) {
        return false;
    }
    return chunk.data.size() == ExpectedChunkBytes(chunk.index, chunk.total, chunk.size);
}

bool ParseClipboardMessage(const std::string& json, ClipboardChunk& outChunk) {
    outChunk = ClipboardChunk();
    if (json.size() > ClipboardLimits::MaxMessageBytes) {
        return false;
    }
    FlatObject fields;
    if (!ParseFlatObject(json, fields)) {
        return false;
    }

    std::string type;
    std::string kindText;
    std::string mime;
    std::string data;
    if (!ReadStringField(fields, "type", type) || type != ClipboardMessageType) {
        return false;
    }
    if (!ReadStringField(fields, "id", outChunk.id) || !ReadStringField(fields, "kind", kindText) ||
        !ReadStringField(fields, "mime", mime) || !ReadStringField(fields, "data", data)) {
        return false;
    }
    if (kindText == "text") {
        outChunk.kind = ClipboardKind::Text;
    } else if (kindText == "image") {
        outChunk.kind = ClipboardKind::Image;
    } else {
        return false;
    }
    if (mime != ClipboardKindMime(outChunk.kind)) {
        return false;
    }
    if (!ReadUnsignedField(fields, "index", outChunk.index) || !ReadUnsignedField(fields, "total", outChunk.total) ||
        !ReadUnsignedField(fields, "size", outChunk.size)) {
        return false;
    }
    if (data.size() > ClipboardLimits::MaxChunkBase64Chars || !Base64Decode(data, outChunk.data)) {
        return false;
    }
    if (!ValidateClipboardChunk(outChunk)) {
        outChunk = ClipboardChunk();
        return false;
    }
    return true;
}

bool ParseClipboardSubscribe(const std::string& json, bool& outEnabled) {
    if (json.size() > ClipboardLimits::MaxMessageBytes) {
        return false;
    }
    FlatObject fields;
    if (!ParseFlatObject(json, fields)) {
        return false;
    }
    std::string type;
    if (!ReadStringField(fields, "type", type) || type != ClipboardSubscribeType) {
        return false;
    }
    const FlatObject::const_iterator enabled = fields.find("enabled");
    if (enabled == fields.end() || enabled->second.type != FlatValue::Type::Boolean) {
        return false;
    }
    outEnabled = enabled->second.boolean;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// ClipboardAssembler
// ---------------------------------------------------------------------------------------------------------------------

ClipboardAssembler::ClipboardAssembler(Clock clock)
    : m_clock(std::move(clock)) {
}

int64_t ClipboardAssembler::Now() const {
    return m_clock ? m_clock() : SteadyNowMs();
}

void ClipboardAssembler::Reset() {
    m_open = false;
    m_id.clear();
    m_total = 0;
    m_size = 0;
    m_receivedCount = 0;
    m_receivedBytes = 0;
    m_parts.clear();
    m_received.clear();
}

void ClipboardAssembler::ExpireIdle() {
    if (m_open && Now() - m_lastActivityMs >= ClipboardLimits::TransferIdleTimeoutMs) {
        Reset();
    }
}

bool ClipboardAssembler::HasOpenTransfer() {
    ExpireIdle();
    return m_open;
}

ClipboardAssembleResult ClipboardAssembler::AddMessage(const std::string& json, ClipboardPayload& outPayload) {
    ClipboardChunk chunk;
    if (!ParseClipboardMessage(json, chunk)) {
        Reset();
        return ClipboardAssembleResult::Dropped;
    }
    return AddChunk(chunk, outPayload);
}

ClipboardAssembleResult ClipboardAssembler::AddChunk(const ClipboardChunk& chunk, ClipboardPayload& outPayload) {
    const int64_t now = Now();
    if (m_open && now - m_lastActivityMs >= ClipboardLimits::TransferIdleTimeoutMs) {
        Reset();
    }
    if (!ValidateClipboardChunk(chunk)) {
        Reset();
        return ClipboardAssembleResult::Dropped;
    }
    if (m_open && chunk.id != m_id) {
        Reset(); // a newer transfer supersedes the unfinished one
    }

    if (!m_open) {
        m_open = true;
        m_id = chunk.id;
        m_kind = chunk.kind;
        m_total = chunk.total;
        m_size = chunk.size;
        m_receivedCount = 0;
        m_receivedBytes = 0;
        m_parts.assign(m_total, std::vector<uint8_t>());
        m_received.assign(m_total, false);
    } else if (chunk.kind != m_kind || chunk.total != m_total || chunk.size != m_size) {
        Reset();
        return ClipboardAssembleResult::Dropped;
    }

    m_lastActivityMs = now;
    if (m_received[chunk.index]) {
        if (m_parts[chunk.index] != chunk.data) {
            Reset();
            return ClipboardAssembleResult::Dropped;
        }
        return ClipboardAssembleResult::Incomplete; // an identical duplicate changes nothing
    }

    m_parts[chunk.index] = chunk.data;
    m_received[chunk.index] = true;
    ++m_receivedCount;
    m_receivedBytes += chunk.data.size();

    if (m_receivedCount < m_total) {
        return ClipboardAssembleResult::Incomplete;
    }
    if (m_receivedBytes != m_size) {
        Reset();
        return ClipboardAssembleResult::Dropped;
    }

    outPayload.kind = m_kind;
    outPayload.bytes.clear();
    outPayload.bytes.reserve(m_size);
    for (const std::vector<uint8_t>& part : m_parts) {
        outPayload.bytes.insert(outPayload.bytes.end(), part.begin(), part.end());
    }
    Reset();
    return ClipboardAssembleResult::Complete;
}

// ---------------------------------------------------------------------------------------------------------------------
// ClipboardLeaseTracker
// ---------------------------------------------------------------------------------------------------------------------

void ClipboardLeaseTracker::OnControllerJoined(const std::string& controllerId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_controllerId = controllerId;
}

void ClipboardLeaseTracker::OnControllerLeft(const std::string& controllerId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    // A left event for an older controller must not cancel a newer lease; one that names nobody is treated as "lost".
    if (controllerId.empty() || controllerId == m_controllerId) {
        m_controllerId.clear();
    }
}

void ClipboardLeaseTracker::OnControlState(bool hasController, const std::string& controllerId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!hasController) {
        m_controllerId.clear();
    } else if (!controllerId.empty()) {
        m_controllerId = controllerId;
    }
}

void ClipboardLeaseTracker::Reset() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_controllerId.clear();
}

std::string ClipboardLeaseTracker::ActiveController() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_controllerId;
}

bool ClipboardLeaseTracker::IsActiveController(const std::string& peerId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return !peerId.empty() && peerId == m_controllerId;
}

// ---------------------------------------------------------------------------------------------------------------------
// ClipboardService
// ---------------------------------------------------------------------------------------------------------------------

ClipboardService::ClipboardService(IClipboardBackend& backend, const ClipboardServiceOptions& options)
    : m_backend(backend),
      m_pollIntervalMs(std::max(1, options.pollIntervalMs)),
      m_runWatcherThread(options.runWatcherThread),
      m_clock(options.clock ? options.clock : ClipboardAssembler::Clock(SteadyNowMs)),
      m_idGenerator(options.idGenerator ? options.idGenerator : ClipboardIdGenerator(GenerateClipboardTransferId)) {
}

ClipboardService::~ClipboardService() {
    Stop();
}

uint64_t ClipboardService::Subscribe(SendCallback sendCallback) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stopped) {
        return 0;
    }
    const uint64_t id = m_nextSubscriberId++;
    Subscriber subscriber;
    subscriber.callback = std::move(sendCallback);
    subscriber.assembler = std::make_unique<ClipboardAssembler>(m_clock);
    m_subscribers.emplace(id, std::move(subscriber));
    return id;
}

void ClipboardService::SetSubscribed(uint64_t subscriberId, bool enabled) {
    // The baseline is read before the lock: a backend call must never run under the service mutex.
    const uint32_t baseline = enabled ? m_backend.GetSequenceNumber() : 0;

    std::thread finishedWatcher;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const std::map<uint64_t, Subscriber>::iterator found = m_subscribers.find(subscriberId);
        if (found == m_subscribers.end()) {
            return;
        }
        Subscriber& subscriber = found->second;
        if (enabled) {
            if (!subscriber.enabled) {
                subscriber.enabled = true;
                subscriber.baselineSequence = baseline;
                ++m_enabledCount;
                if (m_enabledCount == 1) {
                    // First listener of a new watching period: nothing has been shown to anybody yet.
                    m_lastSequence = baseline;
                    m_hasLastContent = false;
                }
                if (m_runWatcherThread && !m_stopped && !m_watcherActive) {
                    if (m_thread.joinable()) {
                        finishedWatcher = std::move(m_thread); // a previous watcher that already left its loop
                    }
                    m_watcherActive = true;
                    try {
                        m_thread = std::thread(&ClipboardService::WatcherLoop, this);
                    } catch (const std::exception& ex) {
                        m_watcherActive = false;
                        LogWarning(std::string("Could not start the clipboard watcher: ") + ex.what());
                    }
                }
            }
        } else {
            if (subscriber.enabled) {
                subscriber.enabled = false;
                --m_enabledCount;
            }
            subscriber.assembler->Reset();
        }
    }
    m_wake.notify_all();
    if (finishedWatcher.joinable()) {
        finishedWatcher.join();
    }
}

void ClipboardService::Remove(uint64_t subscriberId) {
    std::unique_ptr<ClipboardAssembler> discarded;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const std::map<uint64_t, Subscriber>::iterator found = m_subscribers.find(subscriberId);
        if (found == m_subscribers.end()) {
            return;
        }
        if (found->second.enabled) {
            --m_enabledCount;
        }
        discarded = std::move(found->second.assembler);
        m_subscribers.erase(found);
    }
    m_wake.notify_all();
}

void ClipboardService::SetAllowedProvider(std::function<bool()> provider) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_allowedProvider = std::move(provider);
}

bool ClipboardService::IsAllowed() {
    std::function<bool()> provider;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        provider = m_allowedProvider;
    }
    return !provider || provider();
}

bool ClipboardService::IsSubscriberEnabled(uint64_t subscriberId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::map<uint64_t, Subscriber>::const_iterator found = m_subscribers.find(subscriberId);
    return found != m_subscribers.end() && found->second.enabled;
}

bool ClipboardService::IsWatching() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_watcherActive;
}

size_t ClipboardService::EnabledCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_enabledCount;
}

void ClipboardService::HandleMessage(uint64_t ownerId, const std::string& json) {
    // The caller is a connection thread or a DataChannel callback: nothing may escape from here.
    try {
        const bool oversize = json.size() > ClipboardLimits::MaxMessageBytes;
        const std::string type = oversize ? std::string() : JsonLite::ExtractString(json, "type");

        if (type == ClipboardSubscribeType) {
            bool enabled = false;
            if (ParseClipboardSubscribe(json, enabled)) {
                SetSubscribed(ownerId, enabled);
            }
            return;
        }

        ClipboardChunk chunk;
        ClipboardPayload completed;
        ClipboardAssembleResult result = ClipboardAssembleResult::Dropped;
        const bool usable = !oversize && type == ClipboardMessageType && IsAllowed() && ParseClipboardMessage(json, chunk);
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const std::map<uint64_t, Subscriber>::iterator found = m_subscribers.find(ownerId);
            if (found == m_subscribers.end()) {
                return;
            }
            if (usable) {
                result = found->second.assembler->AddChunk(chunk, completed);
            } else if (oversize || type == ClipboardMessageType) {
                found->second.assembler->Reset(); // an invalid clipboard message drops the transfer it belongs to
            }
        }
        if (result == ClipboardAssembleResult::Complete) {
            ApplyIncoming(completed);
        }
    } catch (const std::exception& ex) {
        LogWarning(std::string("Clipboard message error: ") + ex.what());
    } catch (...) {
        LogWarning("Clipboard message error (unknown).");
    }
}

void ClipboardService::ApplyIncoming(const ClipboardPayload& payload) {
    std::lock_guard<std::mutex> ioLock(m_ioMutex);
    m_backend.AttachToInputDesktop();
    if (!m_backend.Write(payload)) {
        LogWarning(std::string("Could not write a received ") + ClipboardKindName(payload.kind) + " (" +
                   std::to_string(payload.bytes.size()) + " bytes) to the clipboard.");
        return;
    }

    // Remember what the write did so the watcher does not send it back: the sequence number is the exact test, the hash
    // catches the case where something else touched the clipboard right after. The hash is taken from a read-back because
    // the stored form can differ from the received one (text is stored with CRLF line breaks).
    const uint32_t sequence = m_backend.GetSequenceNumber();
    uint64_t hash = Fnv1a64(payload.bytes);
    const std::optional<ClipboardPayload> stored = m_backend.Read();
    if (stored && stored->kind == payload.kind && !stored->bytes.empty()) {
        hash = Fnv1a64(stored->bytes);
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_hasOwnSequence = true;
        m_ownSequence = sequence;
        m_hasLastContent = true;
        m_lastKind = payload.kind;
        m_lastHash = hash;
    }
    LogInfo(std::string("Applied ") + ClipboardKindName(payload.kind) + " from the controller (" +
            std::to_string(payload.bytes.size()) + " bytes).");
}

void ClipboardService::PollOnce() {
    const bool allowed = IsAllowed();

    std::vector<std::pair<uint64_t, SendCallback>> targets;
    std::vector<std::string> messages;
    ClipboardKind kind = ClipboardKind::Text;
    size_t payloadBytes = 0;
    {
        std::lock_guard<std::mutex> ioLock(m_ioMutex);
        const uint32_t sequence = m_backend.GetSequenceNumber();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (std::map<uint64_t, Subscriber>::iterator it = m_subscribers.begin(); it != m_subscribers.end(); ++it) {
                it->second.assembler->ExpireIdle();
            }
            if (m_stopped || m_enabledCount == 0 || sequence == m_lastSequence) {
                return;
            }
            m_lastSequence = sequence;
            if (!allowed) {
                return; // changes made while sync is not allowed are never shown to anybody later
            }
            if (m_hasOwnSequence && sequence == m_ownSequence) {
                return; // our own write
            }
            for (std::map<uint64_t, Subscriber>::iterator it = m_subscribers.begin(); it != m_subscribers.end(); ++it) {
                // A subscriber only gets changes made after it subscribed.
                if (it->second.enabled && it->second.baselineSequence != sequence) {
                    targets.emplace_back(it->first, it->second.callback);
                }
            }
            if (targets.empty()) {
                return;
            }
        }

        m_backend.AttachToInputDesktop();
        const std::optional<ClipboardPayload> payload = m_backend.Read();
        if (!payload || payload->bytes.empty()) {
            return;
        }
        if (payload->bytes.size() > ClipboardKindLimit(payload->kind)) {
            LogWarning(std::string("The clipboard ") + ClipboardKindName(payload->kind) + " is " +
                       std::to_string(payload->bytes.size()) + " bytes, over the limit; not sent.");
            return;
        }

        const uint64_t hash = Fnv1a64(payload->bytes);
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_hasLastContent && m_lastKind == payload->kind && m_lastHash == hash) {
                return; // the same content as last time
            }
            m_hasLastContent = true;
            m_lastKind = payload->kind;
            m_lastHash = hash;
        }

        messages = BuildClipboardMessages(payload->kind, payload->bytes, m_idGenerator);
        kind = payload->kind;
        payloadBytes = payload->bytes.size();
    }
    if (messages.empty()) {
        return;
    }

    DeliverToSubscribers(targets, messages);
    LogInfo(std::string("Sent ") + ClipboardKindName(kind) + " from this PC (" + std::to_string(payloadBytes) + " bytes in " +
            std::to_string(messages.size()) + " chunk(s)) to " + std::to_string(targets.size()) + " subscriber(s).");
}

// Runs without any service lock: a callback writes to a socket or a DataChannel and may block for a while.
void ClipboardService::DeliverToSubscribers(const std::vector<std::pair<uint64_t, SendCallback>>& targets,
                                            const std::vector<std::string>& messages) {
    for (const std::pair<uint64_t, SendCallback>& target : targets) {
        if (!target.second) {
            continue;
        }
        for (const std::string& message : messages) {
            if (m_stopFlag.load() || !IsSubscriberEnabled(target.first)) {
                break; // removed, unsubscribed or stopped while the transfer was being sent
            }
            bool delivered = false;
            try {
                delivered = target.second(message);
            } catch (...) {
                delivered = false;
            }
            if (!delivered) {
                break;
            }
        }
    }
}

void ClipboardService::WatcherLoop() {
    while (true) {
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_wake.wait_for(lock, std::chrono::milliseconds(m_pollIntervalMs), [this]() {
                return m_stopped || m_enabledCount == 0;
            });
            if (m_stopped || m_enabledCount == 0) {
                m_watcherActive = false;
                return;
            }
        }
        try {
            PollOnce();
        } catch (const std::exception& ex) {
            LogWarning(std::string("Clipboard watcher error: ") + ex.what());
        } catch (...) {
            LogWarning("Clipboard watcher error (unknown).");
        }
    }
}

void ClipboardService::Stop() {
    std::lock_guard<std::mutex> stopLock(m_stopMutex);
    std::thread watcher;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopped = true;
        m_stopFlag.store(true);
        m_subscribers.clear();
        m_enabledCount = 0;
        watcher = std::move(m_thread);
    }
    m_wake.notify_all();
    if (watcher.joinable()) {
        if (watcher.get_id() == std::this_thread::get_id()) {
            watcher.detach(); // stopped from inside a delivery callback: the loop ends on its own
        } else {
            watcher.join();
        }
    }
}

} // namespace RemoteControl
