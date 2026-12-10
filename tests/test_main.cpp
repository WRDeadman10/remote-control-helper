#include <cassert>
#include <iostream>
#include "KeycodeMapper.h"
#include "InputValidator.h"
#include "SafetyManager.h"
#include "InputInjector.h"
#include "HostStreamConfig.h"
#include "JsonLite.h"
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
        changed.roomId = "room-2";
        Check(!RemoteControl::HostStreamConfigsEquivalent(cfg, changed), "room change forces a restart");

        Check(RemoteControl::JsonLite::EscapeString("a\"b\\c\n") == "a\\\"b\\\\c\\n", "JSON escaping");
    }
    std::cout << "  \xE2\x9C\x94 Host stream config parsing and sync comparison passed." << std::endl;

    std::cout << "[TEST] All native tests passed successfully!" << std::endl;
    return 0;
}
