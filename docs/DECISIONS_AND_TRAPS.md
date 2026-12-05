# Architectural Decisions, Waivers & Landmines (`DECISIONS_AND_TRAPS.md`)
Records architectural decisions (forking AS2P, Material You, GitHub-First CI, virtual-cable mic bridge) and verified Windows/Android/JNI landmines. *(1-line trap pointers live in root `AGENTS.md`; implementation anchors live in `docs/ARCHITECTURE.md`.)*

## 1. Architectural Decisions, Pivots & Audit Waivers

### Fork AS2P Over AudioShare or Custom Audio Engine
* **Decision Maker:** Human
* **Rejected / Waived:** Custom Go/Python/TS audio engine from scratch (reinventing adaptive jitter buffer + Oboe), or `mkckr0/audio-share` (uncompressed PCM lacks Wi-Fi packet-loss resilience and adaptive retransmission for YouTube/movies).
* **Chosen:** Fork `anton1615/PC-Audio-Stream-to-Phone` (MIT), keep its Rust + Oboe + Opus core intact, and build QR pairing, Google-style number matching, hotspot/USB reliability, Phone-as-PC-Microphone, and Material You UI on top.

### Material You Dynamic Color & Cobalt M3
* **Decision Maker:** Human
* **Rejected / Waived:** Custom in-app Light/Dark manual switch, raw neon-cyan dark UI, and `adb reverse` Phase 2 work.
* **Chosen:** `dynamicLightColorScheme`/`dynamicDarkColorScheme` on Android 12+, Google Cobalt M3 palette on Android 9–11 & Windows Slint (`AppsUseLightTheme`), plus Saved PCs, sync pill/sparkline, and Tuning bottom sheet.

### GitHub-First Public Repository & CI Artifacts
* **Decision Maker:** Human
* **Rejected / Waived:** Local-only builds requiring heavy Rust + Android NDK installations locally.
* **Chosen:** Public GitHub repository (`Mostakim2005/mobile-speaker`) with `.github/workflows/ci.yml` uploading CI build artifacts (`server.exe` and `app-debug.apk`) for intermediate testing and saving `vX.Y.Z` tags for milestone releases.

### Virtual-Cable Bridge Over Custom Kernel Driver
* **Decision Maker:** Human
* **Rejected / Waived:** Forking/bundling a custom SysVAD kernel driver (requires EV/WHQL signing or Windows 11 Test Signing Mode and hits Code 52), or copying GPL-3.0 apps (`AndroidMic`, `MicYou`) which conflict with PolyForm Noncommercial.
* **Chosen:** Virtual-cable bridge (`cpal` auto-detecting VB-CABLE Input or OSS Virtual-Audio-Driver), pure-Rust `nnnoiseless` (BSD-3-Clause, ~150 KB / ~1% CPU), and opt-in RAII `DefaultMicGuard` (`IPolicyConfig` via `IUnknown::query`).

---

## 2. Do-Not-Touch Engineering Landmines (Traps)

### Slint Macro Hex Exponent Lexer
* **Strict Rule:** Never use hex color literals (like `#0b1220`, `#22262e`, `#1e3a8a`) inside `slint::slint! { ... }` in `server/src/ui.rs`; use `rgb(r, g, b)` instead.
* **Why:** Rust tokenizes macro input before Slint parses it, so `#0b1220` is lexed as an invalid base-2 literal (`0b1220`) and `#1e3a8a` as a broken float (`1e3` + suffix `a8a`).
* **Code Anchors:** `server/src/ui.rs :: AppWindow`

### JVM Unit Tests Stub `org.json`
* **Strict Rule:** Never call `org.json.*` inside pure-Kotlin logic tested by `testDebugUnitTest` without Robolectric.
* **Why:** `android.jar` in local JVM unit tests contains throwing stubs for Android SDK classes including `org.json`. Keep `SavedPcStore` serialization in pure Kotlin TSV helpers.
* **Code Anchors:** `android/app/src/main/kotlin/com/example/audiobtbridge/SavedPcStore.kt :: serialize`

### Pairing Replies Must Use Sender Port
* **Strict Rule:** Never rewrite `addr` to `SocketAddr::new(addr.ip(), 12345)` when replying to pairing control packets (`AS2P_QR_PAIR`, `AS2P_PAIR_PROBE`, `AS2P_PAIR_VERIFY`).
* **Why:** Audio streaming binds port `12345` symmetrically inside `AudioService`, whereas QR scanning and Number Matching run beforehand from `MainActivity` using ephemeral `DatagramSocket()` ports.
* **Code Anchors:** `server/src/main.rs :: main`, `server/src/pairing.rs :: handle_packet`

### JNI `JNI_OnLoad` `extern "C"` Guard
* **Strict Rule:** Never move `JNI_OnLoad` out of the `extern "C"` block in `android/app/src/main/cpp/native-lib.cpp`.
* **Why:** C++ name-mangling hides `JNI_OnLoad` from Android's dynamic linker while everything still compiles and passes unit tests; `gJvm` stays null and packet retransmission fails silently on real phones.
* **Code Anchors:** `android/app/src/main/cpp/native-lib.cpp :: JNI_OnLoad`

### WASAPI Loopback Silence Stall & VB-CABLE Echo Guard
* **Strict Rule:** Never conflate packet arrival/wall-clock timestamps with `media_tick`, never remove initial warm-up silence frames, and never capture `CABLE Input` when VB-CABLE sets itself as Windows' default playback device (`is_virtual_cable_render_name`).
* **Why:** WASAPI loopback pauses callbacks during system silence, retransmitted packets look old by wall-clock time even when on time in the 20 ms media timeline, and capturing `CABLE Input` while writing phone mic audio into it creates an immediate feedback loop.
* **Code Anchors:** `server/src/network.rs :: build_audio_packet`, `server/src/audio.rs :: AudioCapturer`, `server/src/mic_receiver.rs :: is_virtual_cable_render_name`

### Android USB Needs ADB or Tethering
* **Strict Rule:** Never assume raw USB audio class works on stock Android, and note that `adb reverse` forwards TCP only (not UDP), whereas USB RNDIS tethering supports UDP `12345` natively (with Windows network profile set to Private).
* **Code Anchors:** `server/src/main.rs :: bind_socket`

### `nnnoiseless` Requires `i16` Scale
* **Strict Rule:** Always multiply `[-1.0, 1.0]` PCM by `32768.0` before calling `DenoiseState::process_frame` and divide by `32768.0` afterward inside `denoise_pcm_in_place`.
* **Why:** Xiph's RNNoise neural network was trained on 16-bit integer amplitudes stored in `float`; normalized floats look ~90 dB below noise floor and get suppressed to silence.
* **Code Anchors:** `server/src/mic_receiver.rs :: denoise_pcm_in_place`

### Android 14+ Conditional Mic Foreground Service
* **Strict Rule:** Never unconditionally pass `FOREGROUND_SERVICE_TYPE_MICROPHONE` in `AudioService.promoteToForeground`; gate it on `mode.wantsMic() && hasRecordAudioPermission()`.
* **Why:** On Android 14+ (API 34+), passing `FOREGROUND_SERVICE_TYPE_MICROPHONE` without granted `RECORD_AUDIO` crashes with `SecurityException`.
* **Code Anchors:** `android/app/src/main/kotlin/com/example/audiobtbridge/AudioService.kt :: currentForegroundServiceTypes`
