# Project Operating Instructions (`AGENTS.md`)
> **Scope:** Repo-specific facts only (inherits universal workflow from global `AGENTS.md` — never duplicate it here).

## 1. Run & Recover (Quickstart for Humans & Low-Quota Models)
* **Windows Server (Dev):** `cd server; cargo run` *(or download `server.exe` from GitHub Actions CI artifacts / `vX.Y.Z` releases)*
* **Android Client Build (CI Authoritative):** `cd android; ./gradlew assembleDebug` *(do not install heavy Rust/Android NDK toolchains locally unless needed)*
* **Protocol Smoke Test (Against Running Server):** `python server/tests/protocol_smoke.py 12345`
* **On-Device Android Verification (`adb`):** `tools/verify-on-device.sh`
* **If Broken:** Check Section 5 traps and `docs/DECISIONS_AND_TRAPS.md` before changing code, and run `python scripts/validate-repo.py`.

## 2. Repository Identity & Stack
* **Project Name:** Mobile Speaker (`mobile-speaker`)
* **Verification Mode:** `[GitHub-First (Remote Configured)]` — `https://github.com/Mostakim2005/mobile-speaker` (forked from `anton1615/PC-Audio-Stream-to-Phone`), authoritative runner `.github/workflows/ci.yml`
* **Runtime / Language:** Rust 2024 (`server/`) + Kotlin / Jetpack Compose + C++17 (`android/`)
* **Framework / Host:** Windows WASAPI loopback (`cpal` + `audiopus` + `nnnoiseless` + `slint` + `tray-icon`) & Android Oboe + Opus JNI (`AudioService`)
* **Target OS / Build Output:** Windows x64 `server.exe` + Android `app-debug.apk` (CI artifacts) / signed `app-release.apk` (tag-triggered `vX.Y.Z` releases)
* **Shared Libraries & Local Ports:** AS2P UDP stream/control port `12345` (plus mDNS `_as2p._udp.local.`, not conflicting with ports in `%USERPROFILE%\.local\share\ecosystem-registry.json`)
* **Integrates With:** Windows VB-CABLE / Virtual Audio Driver (optional virtual microphone routing) and Android `adb` (`tools/verify-on-device.sh`)

## 3. Verification & Build Commands
*(GitHub Actions `.github/workflows/ci.yml` is the authoritative runner — do not install heavy Rust/Android NDK toolchains locally.)*
* **Format & Lint:** `cd server && cargo clippy --all-targets`
* **Static Type Check:** `cd server && cargo check`
* **Unit Tests (PC Server):** `cd server && cargo test`
* **Unit Tests (Android & C++):** `cd android && gradle testDebugUnitTest` and `g++ -std=c++17 -I android/app/src/main/cpp android/app/src/test/cpp/adaptive_buffer_test.cpp -o /tmp/ab_test && /tmp/ab_test`
* **Integration Tests:** `python server/tests/protocol_smoke.py 12345` *(against running server)*
* **E2E / UI Tests:** `tools/verify-on-device.sh` *(real Android device via `adb`)*
* **Security & Secret Scan:** Check `keystore.properties` / `*.keystore` never committed
* **Build & Smoke Test:** `cd server && cargo build --release` and `cd android && gradle assembleDebug`
* **Structure & Hygiene:** `python scripts/validate-repo.py`

## 4. Repository Layout
* `server/` — Windows Rust WASAPI audio capture, Opus encoder, UDP v9 streamer, Phone-Mic `nnnoiseless` receiver, `IPolicyConfig` default-mic guard, and Slint tray UI
* `android/` — Kotlin/Compose Material You UI, `AudioService` foreground service, JNI bridge, and C++ `Oboe` + `AdaptiveBuffer` engine
* `scripts/` — `validate-repo.py` and `report-ci-failure.py` (shared Agents Framework CI helpers)
* `tools/` — `verify-on-device.sh` (`adb` real-device check)
* `docs/` — `PRODUCT.md` (Intent), `DECISIONS_AND_TRAPS.md` (Choices & Traps), `ARCHITECTURE.md` (Execution), `competitor-analysis.md`

## 5. Critical Trap Warnings (1-Line Pointers)
*(Full rationale and `file :: symbol` anchors live in `docs/DECISIONS_AND_TRAPS.md`.)*
* **Slint Macro Hex Exponent Lexer:** Never use hex literals containing `<digits>e` or `#0b...` inside Rust `slint!` macro; always use `rgb(r, g, b)`.
* **JVM Unit Tests Stub `org.json`:** Never use `org.json.*` in pure Kotlin unit-tested helpers (`SavedPcStore`); Android's JVM test stub throws unmocked errors.
* **Pairing Replies Must Use Sender Port:** Always reply to `AS2P_QR_PAIR`, `AS2P_PAIR_PROBE`, and `AS2P_PAIR_VERIFY` using the caller's exact `SocketAddr` port, never hardcoded `:12345`.
* **JNI `JNI_OnLoad` `extern "C"`:** Never put `JNI_OnLoad` outside `extern "C"` in `native-lib.cpp`; C++ name-mangling silently leaves `gJvm` null and breaks retransmission callbacks.
* **WASAPI Loopback Silence Stall & VB-CABLE Loopback Echo:** Keep warm-up silence and `media_tick` separation intact, and never capture `CABLE Input` when Windows sets VB-CABLE as default playback device.
* **Android USB Needs ADB or Tethering:** Wired streaming requires USB RNDIS tethering (UDP) or `adb reverse` TCP tunneling.
* **`nnnoiseless` Requires `i16` Scale:** Always scale `[-1.0, 1.0]` PCM to `[-32768.0, 32767.0]` before calling `nnnoiseless::DenoiseState::process_frame` and scale back afterward.
* **Android 14+ Conditional Mic FGS:** Only attach `FOREGROUND_SERVICE_TYPE_MICROPHONE` in `AudioService` when Mic/Headset mode is active and `RECORD_AUDIO` is granted.
