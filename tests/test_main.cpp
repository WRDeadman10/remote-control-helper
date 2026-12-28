#include <cassert>
#include <iostream>
#include "KeycodeMapper.h"
#include "InputValidator.h"
#include "SafetyManager.h"
#include "InputInjector.h"
#include "HostStreamConfig.h"
#include "JsonLite.h"
#include "HttpGuard.h"
#include "InUseMarker.h"
#include "ReleaseUpdater.h"
#include <cstdlib>

// assert() is compiled out in Release builds, so the host-stream tests use an always-on check.
static void Check(bool condition, const char* description) {
    if (!condition) {
        std::cerr << "  FAILED: " << description << std::endl;
        std::exit(1);
    }
}

int main() {
    std::cout << "[TEST] Running native remote-control-helper unit tests..." << std::endl;

    // Test 1: Coordinate clamping
    assert(RemoteControl::InputValidator::IsValidCoordinate(0.0f) == true);
    assert(RemoteControl::InputValidator::IsValidCoordinate(1.0f) == true);
    assert(RemoteControl::InputValidator::IsValidCoordinate(0.5f) == true);
    assert(RemoteControl::InputValidator::IsValidCoordinate(-0.01f) == false);
    assert(RemoteControl::InputValidator::IsValidCoordinate(1.01f) == false);
    assert(RemoteControl::InputValidator::ClampCoordinate(-5.0f) == 0.0f);
    assert(RemoteControl::InputValidator::ClampCoordinate(5.0f) == 1.0f);
    assert(RemoteControl::InputValidator::ClampCoordinate(0.75f) == 0.75f);
    std::cout << "  ✔ Coordinate validation & clamping passed." << std::endl;

    // Test 2: Mouse button validation
    assert(RemoteControl::InputValidator::IsValidMouseButton("left") == true);
    assert(RemoteControl::InputValidator::IsValidMouseButton("right") == true);
    assert(RemoteControl::InputValidator::IsValidMouseButton("middle") == true);
    assert(RemoteControl::InputValidator::IsValidMouseButton("invalid") == false);
    std::cout << "  ✔ Mouse button validation passed." << std::endl;

    // Test 3: Wheel clamping
    assert(RemoteControl::InputValidator::ClampWheelDelta(120) == 120);
    assert(RemoteControl::InputValidator::ClampWheelDelta(-120) == -120);
    assert(RemoteControl::InputValidator::ClampWheelDelta(5000) == 1200);
    assert(RemoteControl::InputValidator::ClampWheelDelta(-5000) == -1200);
    Check(RemoteControl::InputValidator::DomWheelToWindows(100) == -100, "wheel towards the user scrolls down");
    Check(RemoteControl::InputValidator::DomWheelToWindows(-5000) == 1200, "wheel away from the user scrolls up, clamped");
    std::cout << "  ✔ Mouse wheel clamping passed." << std::endl;

    // Test 4: Keycode mapping
    auto mapA = RemoteControl::KeycodeMapper::MapDomCodeToVirtualKey("KeyA");
    assert(mapA.isValid == true);
    assert(mapA.virtualKey == 'A');
    assert(mapA.isExtended == false);

    auto mapEnter = RemoteControl::KeycodeMapper::MapDomCodeToVirtualKey("Enter");
    assert(mapEnter.isValid == true);
    assert(mapEnter.virtualKey == VK_RETURN);
    assert(mapEnter.isExtended == false);

    auto mapArrowUp = RemoteControl::KeycodeMapper::MapDomCodeToVirtualKey("ArrowUp");
    assert(mapArrowUp.isValid == true);
    assert(mapArrowUp.virtualKey == VK_UP);
    assert(mapArrowUp.isExtended == true);

    auto mapControlRight = RemoteControl::KeycodeMapper::MapDomCodeToVirtualKey("ControlRight");
    assert(mapControlRight.isValid == true);
    assert(mapControlRight.virtualKey == VK_RCONTROL);
    assert(mapControlRight.isExtended == true);

    auto mapPrintScreen = RemoteControl::KeycodeMapper::MapDomCodeToVirtualKey("PrintScreen");
    assert(mapPrintScreen.isValid == true);
    assert(mapPrintScreen.virtualKey == VK_SNAPSHOT);
    assert(mapPrintScreen.isExtended == false);

    auto mapInvalid = RemoteControl::KeycodeMapper::MapDomCodeToVirtualKey("NonExistentKey");
    assert(mapInvalid.isValid == false);
    Check(RemoteControl::MapDomCodeToLayoutScanCode("KeyY") == 0x15 && RemoteControl::MapDomCodeToLayoutScanCode("KeyZ") == 0x2C,
          "letters are sent by position, so the layout of this PC decides");
    Check(RemoteControl::MapDomCodeToLayoutScanCode("ArrowUp") == 0 && RemoteControl::MapDomCodeToLayoutScanCode("ControlRight") == 0,
          "other keys keep their virtual key");
    for (const char* code : { "KeyA", "KeyZ", "Digit0", "Quote", "IntlBackslash", "IntlRo", "IntlYen" }) {
        Check(RemoteControl::KeycodeMapper::MapDomCodeToVirtualKey(code).isValid, "every positional key also has a virtual key");
    }
    std::cout << "  ✔ Keycode mapping passed." << std::endl;

    // Test 5: Safety Manager held state & release
    {
        RemoteControl::SafetyManager safety;
        assert(safety.GetHeldKeyCount() == 0);
        assert(safety.GetHeldButtonCount() == 0);
        assert(safety.IsEmergencyStopped() == false);

        safety.RegisterKeyDown('A');
        safety.RegisterKeyDown(VK_LSHIFT);
        safety.RegisterMouseDown(1);
        assert(safety.GetHeldKeyCount() == 2);
        assert(safety.GetHeldButtonCount() == 1);

        safety.RegisterKeyUp('A');
        assert(safety.GetHeldKeyCount() == 1);

        safety.ReleaseAll();
        assert(safety.GetHeldKeyCount() == 0);
        assert(safety.GetHeldButtonCount() == 0);

        safety.RegisterKeyDown(VK_ESCAPE);
        safety.RegisterKeyUp(VK_ESCAPE);
        Check(safety.WasPressedByUs(VK_ESCAPE), "a key just sent by the controller is not a key press at this PC");
        Check(!safety.WasPressedByUs(VK_PAUSE), "a key nobody sent is");
        RemoteControl::InputInjector guarded(safety);
        Check(guarded.InjectKeyTap("Pause") && safety.GetHeldKeyCount() == 0, "a viewer cannot press the emergency stop key");

        // Emergency stop
        safety.TriggerEmergencyStop();
        assert(safety.IsEmergencyStopped() == true);
        safety.ResetEmergencyStop();
        assert(safety.IsEmergencyStopped() == false);
    }
    std::cout << "  ✔ SafetyManager held tracking & emergency stop passed." << std::endl;

    // Test 6: InputInjector Text & Safety
    {
        RemoteControl::SafetyManager safety;
        RemoteControl::InputInjector injector(safety);
        assert(injector.InjectText(L"") == true);
        safety.TriggerEmergencyStop();
        assert(injector.InjectText(L"Test") == false);
        assert(injector.InjectMouseMoveRelative(10, 10) == false);
        safety.ResetEmergencyStop();
    }
    std::cout << "  ✔ InputInjector Unicode text and relative move safety passed." << std::endl;

    // Test: persisted native stream config (host-stream.json) parsing used by the autoStart sync
    {
        const std::string json =
            "{\n  \"serverUrl\": \"http://127.0.0.1:7777\",\n  \"roomId\": \"room-1\",\n  \"pin\": \"654321\",\n"
            "  \"iceUrls\": [\"stun:stun.l.google.com:19302\", \"turn:user:p%2Bw@10.0.0.5:3478?transport=udp\"],\n"
            "  \"fps\": 24,\n  \"bitrateBps\": 2500000,\n  \"outputIndex\": 1,\n  \"autoStart\": true\n}\n";
        RemoteControl::NativeStreamConfig cfg;
        Check(RemoteControl::ParseHostStreamConfig(json, cfg), "valid config parses");
        Check(cfg.serverUrl == "http://127.0.0.1:7777", "serverUrl parsed");
        Check(cfg.roomId == "room-1" && cfg.pin == "654321", "room and pin parsed");
        Check(cfg.iceUrls.size() == 2 && cfg.iceUrls[1] == "turn:user:p%2Bw@10.0.0.5:3478?transport=udp", "iceUrls parsed verbatim");
        Check(cfg.fps == 24 && cfg.bitrateBps == 2500000 && cfg.outputIndex == 1, "numeric fields parsed");
        Check(cfg.autoStart, "autoStart true parsed");

        RemoteControl::NativeStreamConfig off;
        Check(RemoteControl::ParseHostStreamConfig("{\"serverUrl\":\"http://a\",\"roomId\":\"r\",\"autoStart\": false}", off), "minimal config parses");
        Check(!off.autoStart, "autoStart false parsed");
        Check(off.fps == 30 && off.bitrateBps == 4000000, "defaults applied");

        RemoteControl::NativeStreamConfig empty;
        Check(!RemoteControl::ParseHostStreamConfig("{}", empty), "config without serverUrl/roomId is rejected");

        RemoteControl::NativeStreamConfig changed = cfg;
        Check(RemoteControl::HostStreamConfigsEquivalent(cfg, changed), "identical configs are equivalent");
        changed.autoStart = false;
        Check(RemoteControl::HostStreamConfigsEquivalent(cfg, changed), "autoStart alone does not force a restart");
        changed.senderToken = "token";
        changed.controlPin = "123456";
        changed.keepScreen = true;
        Check(RemoteControl::HostStreamConfigsEquivalent(cfg, changed), "hand-over fields do not restart a running stream");
        RemoteControl::NativeStreamConfig handedOver;
        Check(RemoteControl::ParseHostStreamConfig("{\"serverUrl\":\"http://a\",\"roomId\":\"r\",\"senderToken\":\"t-1\",\"controlPin\":\"482913\",\"keepScreen\":true}", handedOver), "hand-over config parses");
        Check(handedOver.senderToken == "t-1" && handedOver.controlPin == "482913" && handedOver.keepScreen, "hand-over fields parsed");
        Check(!cfg.keepScreen && cfg.controlPin.empty(), "older files keep the old behaviour");
        changed.roomId = "room-2";
        Check(!RemoteControl::HostStreamConfigsEquivalent(cfg, changed), "room change forces a restart");

        Check(RemoteControl::JsonLite::EscapeString("a\"b\\c\n") == "a\\\"b\\\\c\\n", "JSON escaping");
    }
    std::cout << "  \xE2\x9C\x94 Host stream config parsing and sync comparison passed." << std::endl;

    // Test: strict JSON field extraction (a key is only a key, values are read where they are, strings are unescaped)
    {
        using RemoteControl::JsonLite::ExtractBool;
        using RemoteControl::JsonLite::ExtractFloat;
        using RemoteControl::JsonLite::ExtractInt;
        using RemoteControl::JsonLite::ExtractString;
        using RemoteControl::JsonLite::ExtractStringArray;

        Check(ExtractBool("{\"autoStart\":false,\"roomId\":\"construe\"}", "autoStart", true) == false, "bool false is not confused by later text containing 'true'");
        Check(ExtractBool("{\"roomId\":\"true\",\"autoStart\":false}", "autoStart", true) == false, "bool is read from its own key");
        Check(ExtractBool("{\"autoStart\": truex}", "autoStart", false) == false, "a non-literal falls back to the default");
        Check(ExtractString("{\"text\":\"say \\\"hi\\\" \\\\ \\u00e9\"}", "text") == "say \"hi\" \\ \xC3\xA9", "string escapes and \\u00e9 are decoded");
        Check(ExtractString("{\"a\":\"x\",\"type\":\"key_tap\"}", "type") == "key_tap", "second key found");
        Check(ExtractString("{\"note\":\"\\\"type\\\":\\\"evil\\\"\",\"type\":\"ok\"}", "type") == "ok", "a key inside a string value is not a key");
        Check(ExtractString("{\"count\":5,\"code\":\"KeyA\"}", "count") == "", "a number is not read as a string");
        Check(ExtractFloat("{\"x\": -0.25}", "x", 9.0f) == -0.25f, "float parsed");
        Check(ExtractFloat("{\"x\":\"0.5\",\"y\":0.75}", "x", 9.0f) == 9.0f, "a quoted number does not borrow the next number");
        Check(ExtractInt("{\"w\":1e30}", "w", 7) == 2147483647, "huge numbers clamp instead of overflowing");
        Check(ExtractInt("{\"w\":-1e30}", "w", 7) == -2147483647 - 1, "huge negative numbers clamp");
        std::vector<std::string> ice = ExtractStringArray("{\"iceUrls\":[\"stun:[2001:db8::1]:3478\", \"turn:a:b@c\"],\"x\":1}", "iceUrls");
        Check(ice.size() == 2 && ice[0] == "stun:[2001:db8::1]:3478" && ice[1] == "turn:a:b@c", "']' inside a string does not end the array");
    }
    std::cout << "  \xE2\x9C\x94 Strict JSON extraction passed." << std::endl;

    // Test: which web pages may talk to the loopback server
    {
        using namespace RemoteControl::HttpGuard;

        HttpRequest req;
        Check(ParseHttpRequest("POST /screen/start?x=1 HTTP/1.1\r\nHOST: 127.0.0.1:8765\r\nOrigin: https://Example.COM:443\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}", req), "request parses");
        Check(req.method == "POST" && req.path == "/screen/start" && req.query == "x=1", "method, path, query");
        Check(req.Header("host") == "127.0.0.1:8765" && req.Header("origin") == "https://Example.COM:443", "header names are case-insensitive");
        Check(req.body == "{}", "body kept");
        Check(!ParseHttpRequest("GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n", req), "duplicate Host is refused");
        Check(!ParseHttpRequest("GET /", req), "incomplete head is refused");
        Check(!ParseHttpRequest("BAD\r\n\r\n", req), "malformed request line is refused");

        Check(NormalizeOrigin("HTTPS://Lan-Camera.DuckDNS.org:443/") == "https://lan-camera.duckdns.org", "default port and case are normalised");
        Check(NormalizeOrigin("http://localhost:7777") == "http://localhost:7777", "non-default port kept");
        Check(NormalizeOrigin("http://[::1]:3000") == "http://[::1]:3000", "IPv6 origin");
        Check(NormalizeOrigin("null").empty(), "'null' origin is not an origin");
        Check(NormalizeOrigin("https://evil.com\r\nX: y").empty(), "control characters are rejected");
        Check(NormalizeOrigin("https://user@evil.com").empty(), "userinfo is rejected");
        Check(NormalizeOrigin("ftp://x.com").empty(), "other schemes are rejected");
        Check(NormalizeOrigin("http://x.com:99999").empty(), "bad port is rejected");

        Check(IsLoopbackOrigin("http://localhost:7777") && IsLoopbackOrigin("http://127.0.0.1:1") && IsLoopbackOrigin("http://[::1]"), "loopback origins");
        Check(!IsLoopbackOrigin("http://localhost.evil.com") && !IsLoopbackOrigin("https://127.0.0.1.evil.com"), "look-alike hosts are not loopback");

        Check(IsAllowedHostHeader("127.0.0.1:8765", 8765) && IsAllowedHostHeader("localhost:8765", 8765) && IsAllowedHostHeader("[::1]:8765", 8765), "loopback Host accepted");
        Check(IsAllowedHostHeader("127.0.0.1", 8765), "Host without port accepted");
        Check(!IsAllowedHostHeader("evil.com:8765", 8765), "DNS rebinding Host refused");
        Check(!IsAllowedHostHeader("127.0.0.1:9999", 8765), "wrong port refused");
        Check(!IsAllowedHostHeader("", 8765), "missing Host refused");

        Check(CanonicalServerOrigin("http://localhost:7777/path") == CanonicalServerOrigin("http://127.0.0.1:7777"), "localhost and 127.0.0.1 are the same server");
        Check(CanonicalServerOrigin("wss://Lan.Example.org/socket.io") == "https://lan.example.org", "ws(s) maps to http(s)");
        Check(CanonicalServerOrigin("https://a.example.org") != CanonicalServerOrigin("https://b.example.org"), "different servers differ");
        Check(IsValidServerUrl("https://lan-camera.duckdns.org") && IsValidServerUrl("http://127.0.0.1:7777"), "good server URLs");
        Check(!IsValidServerUrl("ftp://x") && !IsValidServerUrl("javascript:alert(1)") && !IsValidServerUrl("") && !IsValidServerUrl("http://"), "bad server URLs are refused (they would crash the WebSocket client)");
    }
    std::cout << "  \xE2\x9C\x94 HTTP guard (Host, Origin, server URL) passed." << std::endl;

    {
        using namespace ReleaseUpdate;

        Check(ParseVersion(L"1.0.48").isValid && ParseVersion(L"v1.0.48").isValid, "versions with and without v");
        for (const wchar_t* bad : {L"", L"1.0", L"1.0.48.1", L"1.0.x", L"1..2", L"1.0.48/../../x", L"1.0.48 ", L"-1.0.0", L"1.0.9999999"}) {
            Check(!ParseVersion(bad).isValid, "a text that is not a version is refused");
        }
        Check(IsNewer(ParseVersion(L"1.0.50"), ParseVersion(L"1.0.9")), "parts are compared as numbers");
        Check(IsNewer(ParseVersion(L"2.0.0"), ParseVersion(L"1.9.9")) && !IsNewer(ParseVersion(L"1.9.9"), ParseVersion(L"2.0.0")), "the first part counts most");
        Check(!IsNewer(ParseVersion(L"1.0.48"), ParseVersion(L"1.0.48")), "the same version is not newer");
        Check(!IsNewer(ParseVersion(L"x"), ParseVersion(L"1.0.0")) && !IsNewer(ParseVersion(L"1.0.0"), ParseVersion(L"")), "unknown versions never cause an update");

        const std::wstring prefix = L"https://github.com/owner/name/releases/tag/";
        Check(TagFromLocation(prefix + L"1.0.50", prefix) == L"1.0.50", "tag of the latest release");
        Check(TagFromLocation(L"https://evil.example/owner/name/releases/tag/1.0.50", prefix).empty(), "another server is refused");
        Check(TagFromLocation(L"https://github.com/owner/other/releases/tag/1.0.50", prefix).empty(), "another repository is refused");
        Check(TagFromLocation(prefix + L"1.0.50/../../evil", prefix).empty(), "a tag that is not a version is refused");

        Source source;
        source.productName = L"LAN Camera Remote Desktop Control Helper";
        source.currentVersion = L"1.0.0";
        wchar_t systemDirectory[MAX_PATH] = {0};
        GetSystemDirectoryW(systemDirectory, MAX_PATH);
        Check(!IsAcceptableInstaller(source, std::wstring(systemDirectory) + L"\\notepad.exe", L""), "another program is refused");
        source.currentVersion = L"0.0.0";
        Check(Run(source, []() { return true; }) == Result::SwitchedOff, "a build without a version never updates itself");

        // The marker is one object per PC, so an installed helper that is in use would answer for this test.
        if (!RemoteControl::InUseMarker::IsSet()) {
            RemoteControl::InUseMarker marker;
            marker.Set(true);
            Check(RemoteControl::InUseMarker::IsSet(), "in use");
            marker.Set(false);
            Check(!RemoteControl::InUseMarker::IsSet(), "not in use any more");
        }
    }
    std::cout << "  \xE2\x9C\x94 Release updater passed." << std::endl;

    std::cout << "[TEST] All native tests passed successfully!" << std::endl;
    return 0;
}
