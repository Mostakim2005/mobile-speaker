# Product Intent & Feature Map (`PRODUCT.md`)
Permanent source of truth for `Mobile Speaker` (forked from AS2P), linking active audio-sync, QR/number-match pairing, Phone-as-PC-Microphone, and Material You Light/Dark UX features to architecture flows and tests. *(Implementation code anchors live in `docs/ARCHITECTURE.md`.)*

## 1. Core Vision & User Experience Intent
* **What This App Does:** Turns an Android phone into a low-latency, plug-and-play speaker and optional wireless microphone for a Windows PC over Wi-Fi, PC/Phone hotspots, or USB tethering — pairing effortlessly via QR code or Google-style number matching and staying automatically synced for YouTube, movies, lectures, and music.
* **How It Must Feel to Use:** Google Material You aesthetic on both Android (wallpaper-synced Dynamic Color on Android 12+ with Cobalt M3 fallback, system Light/Dark) and Windows (matching Cobalt M3 Light/Dark tonal cards and pill controls). Open, scan QR or tap matching number (with automatic fallback from QR to Match Code when camera permission/UI isn't used), and hear synchronized sound with zero manual fiddling.

## 2. Active Features (Do Not Break)

### Material You UI & Saved PCs
* **User Intention:** Keep the home screen uncluttered (one hero `Connect / Stop` action + quick pairing + quality chips), adapt automatically to system Light/Dark and phone wallpaper colors, and let users switch between saved PCs/hotspots in one tap.
* **Visual / UI Behavior:** Android displays `HeroStatusCard`, `QuickPairCard`, horizontal `SavedPcsSection`, `QualityPresetSection`, and `AudioTuningBottomSheet`; Windows Slint displays matching tonal cards, QR/code card with `Copy Code`, and OS-synced Light/Dark mode.
* **Verified By:** `android/app/src/test/java/com/example/audiobtbridge/SavedPcStoreTest.kt :: SavedPcStoreTest`

### QR & Number-Match Pairing (With Auto-Fallback)
* **User Intention:** Connect reliably across home Wi-Fi, Windows Mobile Hotspot (`192.168.137.1`), or Phone Hotspot without typing IP addresses or relying on UDP broadcast alone, and fall back cleanly from QR to Match Code.
* **Visual / UI Behavior:** PC shows the crisp QR card, `Match Code: XX`, active adapter IPs, `Copy Code` / `New QR` pills, and optional `Require QR / Code Pairing` lock; Android shows `Scan QR` and `Match Code` buttons plus a 3-choice confirmation dialog.
* **Verified By:** `server/src/pairing.rs :: qr_uri_includes_all_ips_and_token`, `android/app/src/test/java/com/example/audiobtbridge/PairingProtocolTest.kt :: PairingProtocolTest`

### Adaptive Opus Streaming
* **User Intention:** Keep audio lip-synced during YouTube/video playback and adapt gracefully to messy Wi-Fi without permanently ratcheting up latency.
* **Visual / UI Behavior:** Streams 48 kHz stereo Opus frames over UDP v9 with a 5-state adaptive jitter buffer and on-demand packet retransmission; displays live latency readout/sparkline and quality preset chips (`Low Latency`, `Balanced`, `High Quality`, `Best Quality`, `Custom`).
* **Verified By:** `server/src/network.rs :: audio_packet_layout_is_stable`, `android/app/src/test/cpp/adaptive_buffer_test.cpp :: test_single_underrun_is_transient`

### Low-Latency Oboe Playback
* **User Intention:** Phone acts like a real speaker — turning the screen off or switching apps must not kill or stutter playback.
* **Visual / UI Behavior:** Plays decoded PCM via C++ Google Oboe on a dedicated high-priority thread inside an Android foreground service with WakeLock and MulticastLock, showing a persistent MediaStyle notification with live status and Stop button.
* **Verified By:** `android/app/src/test/java/com/example/audiobtbridge/ConnectionManagerTest.kt :: ConnectionManager`

### MMCSS WASAPI Capture (With VB-CABLE Loopback Guard)
* **User Intention:** Capture whatever is playing on PC cleanly without clicks on device switch and without echoing VB-CABLE phone-mic audio back into the speaker stream.
* **Visual / UI Behavior:** Captures Windows speaker output via WASAPI loopback on a Pro Audio MMCSS thread (`server/src/audio.rs :: AudioCapturer`), automatically skips `CABLE Input` / virtual-cable render devices to prevent feedback loops, resamples to 48 kHz, and applies anti-clipping fades.
* **Verified By:** `server/src/encoder.rs :: test_validate_config_normal`, `server/src/mic_receiver.rs :: is_virtual_cable_render_name`

### Phone-as-PC-Microphone & Headset Mode
* **User Intention:** Switch effortlessly between `Speaker`, `Phone Mic`, and `Headset (Both)` without forcing mic permissions on Speaker-only users, without Windows driver-signing errors, and with an opt-in auto-switch toggle that restores the user's real mic on disconnect.
* **Visual / UI Behavior:** 3-way `Speaker / Phone Mic / Headset` mode selector on both Windows Slint and Android Compose (with race-safe `AS2P_VCOK`/`AS2P_VCMISS` virtual-cable status sync), virtual-cable ready/install banner (`Get VB-CABLE`), `AI Noise Suppression (RNNoise)` toggle, and `Auto-Switch Default Windows Mic` toggle (default OFF).
* **Verified By:** `server/src/mic_receiver.rs :: denoise_pcm_in_place_preserves_bounds_on_20ms_frame`, `server/src/mic_switch.rs :: recognizes_vb_cable_and_virtual_audio_driver_capture_names`

## 3. Planned Features & Wishlist

### Seamless USB ADB & Tethering
* **User Intention:** Support both USB tethering (native UDP) and optional `adb reverse` TCP tunneling so plugging in a USB cable pairs and streams cleanly even without turning on tethering. *(Deferred from Phase 2 by user decision.)*
