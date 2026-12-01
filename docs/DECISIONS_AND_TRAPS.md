# Architectural Decisions, Waivers & Landmines (`DECISIONS_AND_TRAPS.md`)
> **1-Line Summary:** Records architectural decisions (forking AS2P, switching to GitHub-First CI) and verified Windows/Android/JNI landmines.

## 1. Architectural Decisions, Pivots & Audit Waivers

### [DECISION: Fork-AS2P-Over-AudioShare] | Aliases: as2p, pcm vs opus, sync priority, oss fork
> **1-Line Summary:** Forked `anton1615/PC-Audio-Stream-to-Phone` (MIT) instead of `mkckr0/audio-share` or building from scratch because AS2P already solves the hardest Wi-Fi adaptive jitter-buffer + Oboe playback problem.
* **Links:** `[FEATURE: Adaptive-Opus-Streaming]`, `[SUBSYSTEM: Audio-Transport-And-Sync]`
* **Decision Maker:** `[DECIDED BY: HUMAN]`
* **Options Considered:**
  * **Rejected / Waived:** Custom Go/Python/TS audio engine from scratch (reinventing adaptive jitter buffer + Oboe), or `mkckr0/audio-share` (uncompressed PCM lacks Wi-Fi packet-loss resilience and adaptive retransmission for YouTube/movies).
  * **Chosen:** Fork AS2P (`upstream`), keep its Rust+Oboe+Opus core intact, and build QR pairing, Google-style number matching, hotspot/USB reliability, and polished UI on top.

### [DECISION: Material-You-Dynamic-And-Cobalt-M3] | Aliases: material you, google cobalt, system theme, dynamic color
> **1-Line Summary:** Adopted Android 12+ Material You Dynamic Color with Google Cobalt M3 Light/Dark fallbacks (mirroring `m3-tokens`) driven automatically by the OS system theme.
* **Links:** `[FEATURE: Material-You-And-Saved-PCs]`, `[FLOW: Material-You-Theme-And-Saved-PCs]`
* **Decision Maker:** `[DECIDED BY: HUMAN]`
* **Options Considered:**
  * **Rejected / Waived:** Custom in-app Light/Dark manual switch (`Bravo 2` chose OS system theme only), raw neon-cyan dark UI, and `adb reverse` Phase 2 work (skipped).
  * **Chosen:** `dynamicLightColorScheme`/`dynamicDarkColorScheme` on Android 12+, Google Cobalt M3 palette on Android 9–11 & Windows Slint (`AppsUseLightTheme`), plus Saved PCs, sync pill/sparkline, and Tuning bottom sheet.

### [DECISION: GitHub-First-Public-Repo] | Aliases: github actions, ci.yml, public repo, artifacts
> **1-Line Summary:** Upgraded Mobile Speaker from Local-Only to a public GitHub-First repository (`Mostakim2005/mobile-speaker`) so GitHub Actions builds Rust Windows binaries and Android APKs cleanly in the cloud.
* **Links:** `[SUBSYSTEM: Audio-Transport-And-Sync]`
* **Decision Maker:** `[DECIDED BY: HUMAN]`
* **Options Considered:**
  * **Rejected / Waived:** Local-only builds requiring heavy Rust + Android NDK installations locally.
  * **Chosen:** Public GitHub repository with `.github/workflows/ci.yml` uploading CI build artifacts (`server.exe` and `app-debug.apk`) for intermediate testing and saving `vX.Y.Z` tags for milestone releases.

### [DECISION: Virtual-Cable-Bridge-Over-Custom-Driver] | Aliases: vb-cable, virtual audio driver, sysvad, phone mic, nnnoiseless, voxbridge
> **1-Line Summary:** Route decoded phone microphone audio into any installed virtual audio cable (VB-CABLE or MIT Virtual-Audio-Driver) via `cpal` + pure-Rust `nnnoiseless` RNNoise and opt-in `IPolicyConfig` auto-switching instead of bundling an unsigned kernel driver.
* **Links:** `[FEATURE: Phone-As-PC-Microphone]`, `[FLOW: Phone-Mic-Uplink-And-Virtual-Cable]`
* **Decision Maker:** `[DECIDED BY: HUMAN]`
* **Options Considered:**
  * **Rejected / Waived:** Forking/bundling a custom SysVAD kernel driver (requires EV/WHQL signing or Windows 11 Test Signing Mode and hits Code 52), or copying GPL-3.0 apps (`AndroidMic`, `MicYou`) which conflict with PolyForm Noncommercial.
  * **Chosen:** Virtual-cable bridge (`cpal` auto-detecting VB-CABLE Input or OSS Virtual-Audio-Driver), pure-Rust `nnnoiseless` (BSD-3-Clause, ~150 KB / ~1% CPU), and opt-in RAII `DefaultMicGuard` borrowed from MIT-licensed `VoxBridge` patterns.

---

## 2. Do-Not-Touch Engineering Landmines (Traps)

### [TRAP: Slint-Macro-Hex-Exponent-Lexer] | Aliases: expected at least one digit in exponent, base 2 literal, slint hex color, rust macro lexer
> **1-Line Summary:** Never write hex color literals inside Rust `slint::slint!` because Rust's tokenizer parses `#0b...` as binary literals and `#...e...` as malformed float exponents; always use `rgb(r, g, b)`.
* **Links:** `[FEATURE: Material-You-And-Saved-PCs]`, `[FLOW: Material-You-Theme-And-Saved-PCs]`
* **Strict Rule:** **NEVER** use hex color literals (like `#0b1220`, `#22262e`, `#1e3a8a`) inside `slint::slint! { ... }` in `server/src/ui.rs`; use `rgb(r, g, b)` instead.
* **Why This Trap Exists (Plain English):** Rust tokenizes macro input before Slint parses it, so `#0b1220` is lexed as an invalid base-2 literal (`0b1220`) and `#1e3a8a` as a broken float (`1e3` + suffix `a8a`). `rgb(r, g, b)` bypasses Rust's number-prefix lexer completely.
* **Protected Code Anchors:**
  * `server/src/ui.rs :: AppWindow`

### [TRAP: JVM-Unit-Tests-Stub-OrgJson] | Aliases: org.json not mocked, saved pc serializer, jvm unit test
> **1-Line Summary:** Android's plain JVM unit-test stub throws `"Method ... not mocked"` for `org.json.JSONArray`/`JSONObject`; keep `SavedPcStore` serialization in pure Kotlin TSV helpers.
* **Links:** `[FEATURE: Material-You-And-Saved-PCs]`, `[FLOW: Material-You-Theme-And-Saved-PCs]`
* **Strict Rule:** **NEVER** call `org.json.*` inside pure-Kotlin logic tested by `testDebugUnitTest` without Robolectric.
* **Why This Trap Exists (Plain English):** `android.jar` in local JVM unit tests contains throwing stubs for Android SDK classes including `org.json`. Pure Kotlin TSV string serialization runs cleanly in both unit tests and on devices.
* **Protected Code Anchors:**
  * `android/app/src/main/kotlin/com/example/audiobtbridge/SavedPcStore.kt :: serialize`

### [TRAP: Pairing-Replies-Must-Use-Sender-Port] | Aliases: ephemeral port, qr pair timeout, pairing reply, symmetric port
> **1-Line Summary:** Pairing handshake replies (`AS2P_PAIR_CHALLENGE`, `AS2P_PAIR_ACK`, `AS2P_PAIR_DENY`, `AS2P_PAIR_REQUIRED`) MUST go back to the caller's exact `SocketAddr` (`addr`), never hardcoded `:12345`.
* **Links:** `[FEATURE: QR-And-Number-Match-Pairing]`, `[FLOW: QR-And-Number-Match-Handshake]`
* **Strict Rule:** **NEVER** rewrite `addr` to `SocketAddr::new(addr.ip(), 12345)` when replying to pairing control packets (`AS2P_QR_PAIR`, `AS2P_PAIR_PROBE`, `AS2P_PAIR_VERIFY`).
* **Why This Trap Exists (Plain English):** Audio streaming binds port `12345` symmetrically inside `AudioService`, whereas QR scanning and Number Matching run beforehand from `MainActivity` using ephemeral `DatagramSocket()` ports. Sending replies to `:12345` causes silent pairing timeouts.
* **Protected Code Anchors:**
  * `server/src/main.rs :: main`
  * `server/src/pairing.rs :: handle_packet`

### [TRAP: JNI-OnLoad-Extern-C] | Aliases: gJvm, retransmission callback, name mangling, native-lib
> **1-Line Summary:** `JNI_OnLoad` in `native-lib.cpp` MUST stay inside `extern "C"` or the JVM never invokes it, leaving `gJvm` null and silently disabling all packet retransmission requests.
* **Links:** `[FEATURE: Low-Latency-Oboe-Playback]`, `[SUBSYSTEM: Audio-Transport-And-Sync]`
* **Strict Rule:** **NEVER** move `JNI_OnLoad` out of the `extern "C"` block in `android/app/src/main/cpp/native-lib.cpp`.
* **Why This Trap Exists (Plain English):** C++ name-mangling hides `JNI_OnLoad` from Android's dynamic linker while everything still compiles and passes unit tests; retransmission fails silently at runtime on real phones.
* **Protected Code Anchors:**
  * `android/app/src/main/cpp/native-lib.cpp :: JNI_OnLoad`

### [TRAP: WASAPI-Loopback-Silence-Stall] | Aliases: silence padding, stalled audio stream, wasapi idle
> **1-Line Summary:** Windows WASAPI loopback stops delivering audio buffers when no application is playing sound; keep AS2P's warm-up silence and separate `media_tick` / `send_ts_ms` clocks intact.
* **Links:** `[FEATURE: MMCSS-WASAPI-Capture]`, `[SUBSYSTEM: Audio-Transport-And-Sync]`
* **Strict Rule:** **NEVER** conflate packet arrival/wall-clock timestamps with `media_tick` or remove initial warm-up silence frames.
* **Why This Trap Exists (Plain English):** WASAPI loopback pauses callbacks during system silence, and retransmitted packets look old by wall-clock time even when on time in the 20 ms media timeline.
* **Protected Code Anchors:**
  * `server/src/network.rs :: build_audio_packet`

### [TRAP: Android-USB-Needs-ADB-Or-Tethering] | Aliases: usb wire, adb reverse, usb tethering, private profile
> **1-Line Summary:** Stock unrooted Android phones cannot act as plug-and-play USB Audio Class speakers; wired streaming requires USB RNDIS tethering (with Windows network profile set to Private) or `adb reverse` TCP tunneling.
* **Links:** `[WISHLIST: Seamless-USB-ADB-And-Tethering]`, `[SUBSYSTEM: Audio-Transport-And-Sync]`
* **Strict Rule:** **NEVER** assume raw USB audio class works on stock Android, and note that `adb reverse` forwards TCP only (not UDP), whereas USB tethering supports UDP `12345` natively.
* **Why This Trap Exists (Plain English):** Android exposes MTP/ADB/RNDIS over USB rather than a UAC2 audio sink gadget, and Windows Public firewall profiles silently drop UDP discovery replies on tethered adapters.
* **Protected Code Anchors:**
  * `server/src/main.rs :: bind_socket`

### [TRAP: NNNoiseless-Requires-I16-Scale] | Aliases: nnnoiseless silence, rnnoise scaling, muted mic, i16 float range
> **1-Line Summary:** `nnnoiseless::DenoiseState::process_frame` expects `f32` samples scaled to `i16` range `[-32768.0, 32767.0]`; passing normalized `[-1.0, 1.0]` floats causes RNNoise to treat speech as silence and mute the microphone.
* **Links:** `[FEATURE: Phone-As-PC-Microphone]`, `[FLOW: Phone-Mic-Uplink-And-Virtual-Cable]`
* **Strict Rule:** **ALWAYS** multiply `[-1.0, 1.0]` PCM by `32768.0` before calling `DenoiseState::process_frame` and divide by `32768.0` afterward inside `denoise_pcm_in_place`.
* **Why This Trap Exists (Plain English):** Xiph's RNNoise neural network was trained on 16-bit integer amplitudes stored in `float`; normalized floats look ~90 dB below noise floor and get suppressed to zero.
* **Protected Code Anchors:**
  * `server/src/mic_receiver.rs :: denoise_pcm_in_place`

### [TRAP: Android14-Conditional-Mic-FGS] | Aliases: foregroundServiceType microphone, SecurityException, android 14 mic permission
> **1-Line Summary:** On Android 14+ (API 34+), passing `FOREGROUND_SERVICE_TYPE_MICROPHONE` without granted `RECORD_AUDIO` crashes with `SecurityException`; attach the microphone FGS type only when Mic/Headset mode is active and permission is granted.
* **Links:** `[FEATURE: Phone-As-PC-Microphone]`, `[FLOW: Phone-Mic-Uplink-And-Virtual-Cable]`
* **Strict Rule:** **NEVER** unconditionally pass `FOREGROUND_SERVICE_TYPE_MICROPHONE` in `AudioService.promoteToForeground`; gate it on `mode.wantsMic() && hasRecordAudioPermission()`.
* **Why This Trap Exists (Plain English):** Speaker-only users should never be forced to grant microphone permission, and Android 14 enforces runtime permission checks when starting a microphone-typed foreground service.
* **Protected Code Anchors:**
  * `android/app/src/main/kotlin/com/example/audiobtbridge/AudioService.kt :: currentForegroundServiceTypes`
