# Remote Control Helper (Windows Native)

Native C++ Windows helper application providing low-latency loopback remote desktop control for the LAN Camera Streaming ecosystem.

## Responsibilities

- Mouse movement and button injection via Windows `SendInput`.
- Mouse-wheel input (vertical and horizontal delta).
- Keyboard input with DOM code to Virtual-Key code mapping and extended key support.
- Loopback TCP server on `127.0.0.1:8765` with authentication handshake token.
- Held-input registry (`SafetyManager`) with automatic safety release on client disconnect.
- Hardware emergency stop (`Pause/Break` or `Ctrl+Alt+Shift+Esc`).

## Which web pages may use it

The helper only listens on `127.0.0.1`, but any website open in the user's browser can still send requests there. It therefore
answers only pages it trusts:

- the `Host` header must be `127.0.0.1`, `localhost` or `[::1]` with the real port (blocks DNS rebinding);
- a request carrying an `Origin` is served when that origin is a loopback page, is in the allow-list, or the user approves it in a
  dialog on this PC (`POST /authorize`; at most 3 dialogs per 10 minutes, a refusal is remembered for 10 minutes);
- `GET /health` is open so a page can discover the helper, but stream details (server address, room) are only shown to allowed pages;
- POST bodies must be `application/json`; `/screen/start` and `/screen/prepare` accept a `serverUrl` only if it is a valid http(s)/ws(s)
  address **and** the same server as the calling page.

Allow-list sources: `%LOCALAPPDATA%\LanCamera\allowed-origins.txt` (written when the user clicks Yes), `%ProgramData%\LanCamera\allowed-origins.txt`
(managed installs), `--allow-origin <origin>` (repeatable) and `LANCAM_ALLOWED_ORIGINS=a;b`. One origin per line, e.g. `https://lan-camera.duckdns.org`.
Limits: 16 KB headers, 64 KB bodies, 1 MB WebSocket messages, 64 connections, 15 s to send a request.

## PCs without a monitor

After "Disconnect RDP (Keep Screen)" the desktop moves to the PC's own screen. Without any screen there is nothing to stream, so
the installer offers a virtual display (the bundled MttVDD driver). The box is ticked when no monitor is found; for a silent
install use `/TASKS="virtualdisplay"`. `--install-display` and `--remove-display` do the same by hand (as administrator).
Uninstalling removes the display only when this program created it.

## Building

Requires CMake 3.15+ and Visual Studio 2019/2022 (MSVC).

```cmd
cmake -B build
cmake --build build --config Release
```

The resulting executable is generated at `build/Release/remote-control-helper.exe`.

For a release, `build.bat` also builds the installer. The version comes from `LANCAM_VERSION` or the parent repository's
`package.json`, and must be the tag of the GitHub release. A build without a version (0.0.0) never updates itself.

## Automatic updates

The Windows service installs new releases of this repository by itself when nobody watches or controls the PC. It accepts
an installer only when the product name matches and the version inside is newer, and, when the installed program is
signed, only from the same publisher. Whoever can publish releases here can therefore run code on these PCs.

- Log: `update\update.log` in the program folder.
- Switch off: `AutoUpdate` = 0 (DWORD) in `HKLM\SOFTWARE\LanCameraRemoteControl`.

## Running

```cmd
build\Release\remote-control-helper.exe --port 8765 --no-auth
```

Or with auto-generated token file:

```cmd
build\Release\remote-control-helper.exe --port 8765 --token-file auth.token
```

## Running Tests

```cmd
build\Release\helper-tests.exe
```
