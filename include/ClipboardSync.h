#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace RemoteControl {

// Clipboard sync between the controlling viewer PC and this PC (docs/architecture.md section 26).
// Everything in this header is free of Win32 so it can be unit tested: the wire format, the reassembly of incoming
// transfers, the lease rule and the service that ties a clipboard backend to the connections that subscribed.
// Clipboard contents are never logged, only sizes, kinds and transfer ids.

namespace ClipboardLimits {
constexpr size_t ChunkRawBytes = 32768;            // raw bytes per chunk
constexpr size_t MaxTextBytes = 1048576;           // UTF-8 bytes
constexpr size_t MaxImageBytes = 8388608;          // PNG file bytes
constexpr size_t MaxTotalChunks = 256;
constexpr int64_t TransferIdleTimeoutMs = 15000;   // an unfinished transfer idle for this long is discarded
constexpr size_t MaxTransferIdLength = 32;
constexpr size_t MaxChunkBase64Chars = 43692;      // base64 of ChunkRawBytes
constexpr size_t MaxMessageBytes = 65536;          // one wire message
constexpr int PollIntervalMs = 250;                // GetClipboardSequenceNumber polling while someone is subscribed
} // namespace ClipboardLimits

constexpr const char* ClipboardMessageType = "clipboard";
constexpr const char* ClipboardSubscribeType = "clipboard_subscribe";

enum class ClipboardKind { Text, Image };

const char* ClipboardKindName(ClipboardKind kind);   // "text" / "image"
const char* ClipboardKindMime(ClipboardKind kind);   // "text/plain" / "image/png"
size_t ClipboardKindLimit(ClipboardKind kind);       // largest decoded payload for the kind

// A complete clipboard item: UTF-8 bytes for text, PNG file bytes for images.
struct ClipboardPayload {
    ClipboardKind kind = ClipboardKind::Text;
    std::vector<uint8_t> bytes;
};

// One decoded wire message (section 26.1).
struct ClipboardChunk {
    std::string id;
    ClipboardKind kind = ClipboardKind::Text;
    size_t index = 0;
    size_t total = 0;
    size_t size = 0;                // decoded size of the whole payload
    std::vector<uint8_t> data;      // decoded bytes of this chunk
};

// True for the two message types that belong to the clipboard service.
bool IsClipboardControlType(const std::string& type);

// Strict standard-alphabet base64 with '=' padding. Decoding rejects characters outside the alphabet, whitespace, a
// length that is not a multiple of four, misplaced padding and non-zero padding bits.
std::string Base64Encode(const uint8_t* data, size_t length);
std::string Base64Encode(const std::vector<uint8_t>& data);
bool Base64Decode(const std::string& text, std::vector<uint8_t>& out);

// FNV-1a 64 over raw bytes, rendered as 16 lowercase hex digits.
uint64_t Fnv1a64(const uint8_t* data, size_t length);
uint64_t Fnv1a64(const std::vector<uint8_t>& data);
std::string FormatHash64(uint64_t hash);
std::string Fnv1a64Hex(const std::vector<uint8_t>& data);

// Transfer ids: 1-32 characters from [A-Za-z0-9_-].
bool IsValidClipboardTransferId(const std::string& id);
std::string GenerateClipboardTransferId();
using ClipboardIdGenerator = std::function<std::string()>;

// Splits a payload into wire messages (JSON strings). Returns nothing for an empty or over-limit payload, or when the
// generator yields an invalid id.
std::vector<std::string> BuildClipboardMessages(ClipboardKind kind, const std::vector<uint8_t>& bytes,
                                                const ClipboardIdGenerator& idGenerator);

// Strictly parses and validates one clipboard wire message. Unknown extra fields are ignored; nested values, duplicate
// keys and trailing text are not accepted.
bool ParseClipboardMessage(const std::string& json, ClipboardChunk& outChunk);

// Limits and consistency of a decoded chunk: id, kind, 1 <= total <= 256, index < total, size within the kind limit,
// (total - 1) * 32768 < size <= total * 32768 and a data length that matches the index (32768 for every non-final chunk).
bool ValidateClipboardChunk(const ClipboardChunk& chunk);

// {"type":"clipboard_subscribe","enabled":true|false}
bool ParseClipboardSubscribe(const std::string& json, bool& outEnabled);

enum class ClipboardAssembleResult { Incomplete, Complete, Dropped };

// Reassembles one incoming transfer for one owner (a connection). A chunk with a new id discards the unfinished older
// transfer, an idle transfer expires, duplicates of an identical chunk are tolerated, and any invalid chunk silently drops
// the transfer. Not thread safe: the owner serialises calls.
class ClipboardAssembler {
public:
    using Clock = std::function<int64_t()>;   // monotonic milliseconds

    explicit ClipboardAssembler(Clock clock = Clock());

    ClipboardAssembleResult AddChunk(const ClipboardChunk& chunk, ClipboardPayload& outPayload);
    ClipboardAssembleResult AddMessage(const std::string& json, ClipboardPayload& outPayload);

    void Reset();
    // Applies idle expiry and reports whether a transfer is still open.
    bool HasOpenTransfer();
    void ExpireIdle();

private:
    int64_t Now() const;

    Clock m_clock;
    bool m_open = false;
    std::string m_id;
    ClipboardKind m_kind = ClipboardKind::Text;
    size_t m_total = 0;
    size_t m_size = 0;
    size_t m_receivedCount = 0;
    size_t m_receivedBytes = 0;
    int64_t m_lastActivityMs = 0;
    std::vector<std::vector<uint8_t>> m_parts;
    std::vector<bool> m_received;
};

// Which viewer holds the control lease, learned from the signaling events control:controller-joined,
// control:controller-left and control:state (section 26.5). A DataChannel peer may use the clipboard only while it is the
// active controller. Thread safe.
class ClipboardLeaseTracker {
public:
    void OnControllerJoined(const std::string& controllerId);
    void OnControllerLeft(const std::string& controllerId);
    // hasController / controllerId of a control:state event. controllerId is empty when the event does not name one.
    void OnControlState(bool hasController, const std::string& controllerId);
    void Reset();

    std::string ActiveController() const;
    bool IsActiveController(const std::string& peerId) const;

private:
    mutable std::mutex m_mutex;
    std::string m_controllerId;
};

// The clipboard of this PC as the service sees it. The Windows implementation is WindowsClipboardBackend; tests use a fake.
class IClipboardBackend {
public:
    virtual ~IClipboardBackend() = default;

    // Changes every time the clipboard contents change (GetClipboardSequenceNumber).
    virtual uint32_t GetSequenceNumber() = 0;
    // The current clipboard as text or, when there is no text, as a PNG. Empty when there is nothing supported (or it
    // is too large to convert).
    virtual std::optional<ClipboardPayload> Read() = 0;
    // Replaces the clipboard content.
    virtual bool Write(const ClipboardPayload& payload) = 0;
    // Optional hook: attach the calling thread to the active input desktop before the clipboard is touched.
    virtual void AttachToInputDesktop() {}
};

struct ClipboardServiceOptions {
    int pollIntervalMs = ClipboardLimits::PollIntervalMs;
    bool runWatcherThread = true;               // false: the caller drives PollOnce() (unit tests)
    ClipboardAssembler::Clock clock;            // default: steady clock in milliseconds
    ClipboardIdGenerator idGenerator;           // default: GenerateClipboardTransferId
};

// One per process, shared by the loopback server and the native WebRTC sender.
//  - Subscribe() registers a connection (initially not receiving). Its id is also the owner id for incoming transfers.
//  - HandleMessage() takes a clipboard or clipboard_subscribe wire message of that connection.
//  - While at least one subscriber is enabled a watcher thread polls the clipboard sequence number and pushes changes
//    made after the subscription (never the existing clipboard, never the service's own writes, never identical content).
// Subscriber callbacks run on the watcher thread without any service lock held and must be safe against the connection
// closing at the same time; they return false when the message could not be delivered.
class ClipboardService {
public:
    using SendCallback = std::function<bool(const std::string& message)>;

    explicit ClipboardService(IClipboardBackend& backend, const ClipboardServiceOptions& options = ClipboardServiceOptions());
    ~ClipboardService();

    ClipboardService(const ClipboardService&) = delete;
    ClipboardService& operator=(const ClipboardService&) = delete;

    // Returns the subscriber id (0 when the service is stopped).
    uint64_t Subscribe(SendCallback sendCallback);
    // Enabling records the current sequence number as the baseline; disabling also drops an unfinished incoming transfer.
    void SetSubscribed(uint64_t subscriberId, bool enabled);
    // Idempotent. After it returns no new delivery to that subscriber starts.
    void Remove(uint64_t subscriberId);

    void HandleMessage(uint64_t ownerId, const std::string& json);

    // While the provider returns false (for example the emergency stop is active) incoming transfers are dropped and host
    // clipboard changes are neither read nor pushed.
    void SetAllowedProvider(std::function<bool()> provider);

    // One watcher iteration (called by the watcher thread; unit tests call it directly).
    void PollOnce();

    // Joins the watcher thread. Idempotent and safe from destructors; the service cannot be restarted afterwards.
    void Stop();

    bool IsWatching() const;
    size_t EnabledCount() const;

private:
    struct Subscriber {
        SendCallback callback;
        bool enabled = false;
        uint32_t baselineSequence = 0;
        std::unique_ptr<ClipboardAssembler> assembler;
    };

    void WatcherLoop();
    void ApplyIncoming(const ClipboardPayload& payload);
    void DeliverToSubscribers(const std::vector<std::pair<uint64_t, SendCallback>>& targets,
                              const std::vector<std::string>& messages);
    bool IsSubscriberEnabled(uint64_t subscriberId);
    bool IsAllowed();

    IClipboardBackend& m_backend;
    int m_pollIntervalMs;
    bool m_runWatcherThread;
    ClipboardAssembler::Clock m_clock;
    ClipboardIdGenerator m_idGenerator;

    // Serialises clipboard access and the own-write bookkeeping (always taken before m_mutex).
    std::mutex m_ioMutex;
    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    std::mutex m_stopMutex;

    std::map<uint64_t, Subscriber> m_subscribers;
    uint64_t m_nextSubscriberId = 1;
    size_t m_enabledCount = 0;
    bool m_stopped = false;
    std::atomic<bool> m_stopFlag{false};
    bool m_watcherActive = false;
    std::thread m_thread;
    std::function<bool()> m_allowedProvider;

    uint32_t m_lastSequence = 0;
    bool m_hasOwnSequence = false;
    uint32_t m_ownSequence = 0;
    bool m_hasLastContent = false;
    ClipboardKind m_lastKind = ClipboardKind::Text;
    uint64_t m_lastHash = 0;
};

} // namespace RemoteControl
