#include <jni.h>
#include <string>
#include <functional>
#include <android/log.h>
#include <oboe/Oboe.h>
#include <vector>
#include <map>
#include <mutex>
#include <opus.h>
#include <atomic>
#include <thread>
#include <chrono>
#include <sched.h>
#include <unistd.h>
#include <sys/resource.h>
#include <condition_variable>

#include "adaptive_buffer.h"

#define LOG_TAG "AS2P_Native"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

const int SAMPLE_RATE = 48000;
const int CHANNELS = 2;
const int MAX_FRAME_SIZE = 960;
const int SAMPLES_PER_FRAME = MAX_FRAME_SIZE * CHANNELS;

// Server packet header, after the "AS2P_AUDIO" prefix has been stripped:
//   tick(8) + send_ts_ms(8) + flags(8) + seq(4)
const int PACKET_HEADER_LEN = 28;

// ---------------------------------------------------------------------------
// Adaptive jitter buffer
//
// Occupancy alone cannot decide the right watermark: too low and every Wi-Fi
// hiccup becomes an audible gap, too high and every packet pays the latency
// forever. So the watermark moves in both directions, driven by observed
// underruns on the way up and by a sustained clean link on the way down.
//
// States:
//   Normal      steady state; the configured watermark is in force
//   PreHolding  an underrun was seen; wait to confirm the link is really bad
//               before paying for extra latency
//   Holding     pre-buffering up to the raised watermark
//   PreEmptying the link recovered; draining the watermark back down
//   Emptying    actively discarding backlog that exceeds the watermark
//
// Confirm/release windows keep a single stray underrun from ratcheting the
// latency up permanently, which is what a plain "is buffering" boolean does.
// ---------------------------------------------------------------------------
// QueueState and AdaptiveBuffer live in adaptive_buffer.h so the watermark
// controller can be tested on the build host without Android or Oboe.

class AudioEngine : public oboe::AudioStreamDataCallback, public oboe::AudioStreamErrorCallback {
public:
    AudioEngine() {
        // Forward the controller's state transitions to logcat. The header stays
        // free of Android headers so it can be tested on the host.
        mAdaptive.setLogSink([](const char* fmt, int a, int b, int c, int d) {
            __android_log_print(ANDROID_LOG_INFO, LOG_TAG, fmt, a, b, c, d);
        });
        createDecoder();
    }
    ~AudioEngine() { stop(); destroyDecoder(); }

    void destroyDecoder() {
        if (mOpusDecoder) { opus_decoder_destroy(mOpusDecoder); mOpusDecoder = nullptr; }
    }

    void createDecoder() {
        destroyDecoder();
        int error;
        mOpusDecoder = opus_decoder_create(SAMPLE_RATE, CHANNELS, &error);
    }

    void resetInternal() {
        std::lock_guard<std::mutex> lock(mBufferMutex);
        mJitterBuffer.clear();
        mPcmBuffer.clear();
        mIsBuffering = true;
        mFirstPacket = true;
        mExpectedSeq = 0;
        mPlcCount = 0;
        mUnderflowCount = 0;
        mDecodeLagCount = 0;
        mDiscardedFrames = 0;
        mMaxBufferedFrames = 0;
        mLatePackets = 0;
        mTotalPackets = 0;
        if (mOpusDecoder) opus_decoder_ctl(mOpusDecoder, OPUS_RESET_STATE);
        mDecodeCV.notify_all(); // Wake up worker to acknowledge reset
        LOGI(">>> ENGINE RESET (Atomic & Synced) <<<");
    }

    void start() {
        std::lock_guard<std::mutex> lock(mStreamMutex);
        if (mStream) return;
        resetInternal();

        mIsRunning = true;
        mDecodeThread = std::thread(&AudioEngine::decodeLoop, this);

        oboe::AudioStreamBuilder builder;
        builder.setDirection(oboe::Direction::Output)
               ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
               ->setSharingMode(oboe::SharingMode::Exclusive)
               ->setFormat(oboe::AudioFormat::Float)
               ->setChannelCount(CHANNELS)
               ->setSampleRate(SAMPLE_RATE)
               ->setDataCallback(this)
               ->setErrorCallback(this);
        builder.openStream(mStream);
        mStream->requestStart();
    }

    void stop() {
        std::lock_guard<std::mutex> lock(mStreamMutex);
        mIsRunning = false;
        mDecodeCV.notify_all();
        if (mDecodeThread.joinable()) mDecodeThread.join();
        if (mStream) { mStream->stop(); mStream->close(); mStream.reset(); }
    }

    bool onError(oboe::AudioStream *audioStream, oboe::Result error) override {
        if (error == oboe::Result::ErrorDisconnected) {
            std::thread([this]() { stop(); start(); }).detach();
        }
        return false;
    }

    // --- CONSUMER: AUDIO CALLBACK ---
    oboe::DataCallbackResult onAudioReady(oboe::AudioStream *audioStream, void *audioData, int32_t numFrames) override {
        float *output = static_cast<float *>(audioData);
        int32_t totalSamplesNeeded = numFrames * CHANNELS;
        memset(output, 0, totalSamplesNeeded * sizeof(float));

        std::lock_guard<std::mutex> lock(mBufferMutex);

        size_t availableFrames = mPcmBuffer.size() / SAMPLES_PER_FRAME
                               + mJitterBuffer.size();

        if (mIsBuffering) {
            if (availableFrames >= (size_t)mAdaptive.targetFrames()) {
                mIsBuffering = false;
                LOGI("[Jitter] Buffering Complete. Frames: %zu (target %d)", availableFrames, mAdaptive.targetFrames());
            } else {
                return oboe::DataCallbackResult::Continue;
            }
        }

        if (!mPcmBuffer.empty()) {
            size_t toCopy = std::min((size_t)totalSamplesNeeded, mPcmBuffer.size());
            memcpy(output, mPcmBuffer.data(), toCopy * sizeof(float));
            mPcmBuffer.erase(mPcmBuffer.begin(), mPcmBuffer.begin() + toCopy);
        } else if (!mJitterBuffer.empty()) {
            // The decode bridge lagged: encoded frames are still queued but the
            // PCM inventory went dry before the decoder woke up. Raising the
            // watermark cannot fix a late decoder, so this is counted apart and
            // must not ratchet the watermark or latch the buffering state —
            // treating a scheduler hiccup as link instability pinned sessions
            // at the 500 ms ceiling for minutes.
            mDecodeLagCount++;
        } else {
            // Ran dry: a genuine starvation — this is the underrun that drives
            // the adaptive watermark.
            mUnderflowCount++;
            mIsBuffering = true;
            mAdaptive.onUnderrun();
        }

        // Let the controller observe occupancy on the audio clock rather than
        // relying on the decode thread, which sleeps when it has nothing to do.
        mAdaptive.onTick(availableFrames);

        return oboe::DataCallbackResult::Continue;
    }

    // --- PRODUCER: DECODE THREAD ---
    void decodeLoop() {
        setpriority(PRIO_PROCESS, 0, -16);
        LOGI("[Performance] Decode Worker Thread Started.");

        while (mIsRunning) {
            uint64_t currentSeq = 0;
            std::vector<uint8_t> opusData;
            bool isPlc = false;
            uint64_t gapStart = 0;
            uint64_t gapEnd = 0;
            bool requestResend = false;

            {
                std::unique_lock<std::mutex> lock(mBufferMutex);

                // Wait for packets
                mDecodeCV.wait_for(lock, std::chrono::milliseconds(50), [this] {
                    bool lowPcm = (mPcmBuffer.size() / SAMPLES_PER_FRAME) < (size_t)mAdaptive.pcmTargetFrames();
                    return !mIsRunning || (!mJitterBuffer.empty() && (mIsBuffering || lowPcm));
                });

                if (!mIsRunning) break;
                if (mJitterBuffer.empty()) continue;

                // Demand-based decoding: only decode when buffering is in
                // progress or the decoded PCM inventory is running low.
                bool lowPcm = (mPcmBuffer.size() / SAMPLES_PER_FRAME) < (size_t)mAdaptive.pcmTargetFrames();
                if (!mIsBuffering && !lowPcm) continue;

                // Catch-up: drop the oldest frames until the backlog fits the
                // watermark, so latency does not grow without bound.
                size_t bufferedFrames = mJitterBuffer.size() + (mPcmBuffer.size() / SAMPLES_PER_FRAME);
                while (mAdaptive.shouldDiscard(bufferedFrames) && !mJitterBuffer.empty()) {
                    mJitterBuffer.erase(mJitterBuffer.begin());
                    mExpectedSeq++;
                    mDiscardedFrames++;
                    bufferedFrames--;
                    mAdaptive.onDiscarded();
                }
                if (mJitterBuffer.empty()) continue;

                auto it = mJitterBuffer.begin();
                currentSeq = it->first;
                if (mFirstPacket) { mExpectedSeq = currentSeq; mFirstPacket = false; }

                if (currentSeq > mExpectedSeq + 100) {
                    mExpectedSeq = currentSeq;
                    mPcmBuffer.clear();
                }

                if (currentSeq > mExpectedSeq) {
                    // A packet never arrived. Record the gap so the caller can ask
                    // the sender to resend before we conceal audio that still
                    // exists upstream.
                    isPlc = true;
                    gapStart = mExpectedSeq;
                    gapEnd = currentSeq - 1;
                    mExpectedSeq++;
                    requestResend = true;
                } else if (currentSeq < mExpectedSeq) {
                    mJitterBuffer.erase(it);
                    continue;
                } else {
                    // Normal case: pop the packet to decode it outside the lock
                    opusData = std::move(it->second);
                    mJitterBuffer.erase(it);
                    mExpectedSeq++;
                }
            } // MUTEX UNLOCKED HERE

            // Ask for the missing packets. Bounded so a large gap cannot flood
            // the sender with requests.
            //
            // The callback is copied under the lock rather than invoked under it:
            // it crosses into Kotlin and sends a UDP packet, and holding
            // mBufferMutex across that would stall the audio callback.
            if (requestResend) {
                std::function<void(uint64_t)> resend;
                {
                    std::lock_guard<std::mutex> lock(mBufferMutex);
                    resend = mResendCallback;
                }
                if (resend) {
                    for (uint64_t tick = gapStart; tick <= gapEnd && tick - gapStart < 8; tick++) {
                        resend(tick);
                    }
                }
            }

            float decodeOut[MAX_FRAME_SIZE * CHANNELS];
            int decoded = 0;

            if (isPlc) {
                if (mPlcEnabled) {
                    // Standard Opus PLC
                    decoded = opus_decode_float(mOpusDecoder, nullptr, 0, decodeOut, MAX_FRAME_SIZE, 0);
                    if (decoded > 0) mPlcCount++;
                } else {
                    // PLC Disabled: Zero-fill to maintain timing (Silence)
                    memset(decodeOut, 0, MAX_FRAME_SIZE * CHANNELS * sizeof(float));
                    decoded = MAX_FRAME_SIZE;
                }
            } else if (!opusData.empty()) {
                auto dStart = std::chrono::high_resolution_clock::now();
                decoded = opus_decode_float(mOpusDecoder, opusData.data(), opusData.size(), decodeOut, MAX_FRAME_SIZE, 0);
                auto dEnd = std::chrono::high_resolution_clock::now();
                auto dUs = std::chrono::duration_cast<std::chrono::microseconds>(dEnd - dStart).count();

                // Increase threshold to 12ms to clear the screen from minor spikes
                if (dUs > 12000) {
                    LOGI("[Performance] CRITICAL Decode Time: %lld us (Core: %d)", (long long)dUs, sched_getcpu());
                }
            }

            if (decoded > 0) {
                std::lock_guard<std::mutex> lock(mBufferMutex);
                mPcmBuffer.insert(mPcmBuffer.end(), decodeOut, decodeOut + (decoded * CHANNELS));
            }
        }
        LOGI("[Performance] Decode Worker Thread Stopped.");
    }

    void setBufferSize(int size) {
        std::lock_guard<std::mutex> lock(mBufferMutex);
        mAdaptive.configure(size);
        resetLocked();
    }

    void updateAdvancedSettings(int pcmTarget, int catchUpThreshold) {
        std::lock_guard<std::mutex> lock(mBufferMutex);
        mAdaptive.setPcmTarget(pcmTarget);
        mAdaptive.setCatchUp(catchUpThreshold);
        LOGI("[Jitter] Advanced Settings Updated: PCM Target %d, Catch-up +%d",
             mAdaptive.pcmTargetFrames(), mAdaptive.catchUpFrames());
    }

    void setPlcEnabled(bool enabled) {
        mPlcEnabled = enabled;
        LOGI("[Jitter] PLC %s", enabled ? "ENABLED" : "DISABLED");
    }

    void setResendCallback(std::function<void(uint64_t)> cb) {
        std::lock_guard<std::mutex> lock(mBufferMutex);
        mResendCallback = std::move(cb);
    }

    int getBufferDepth() {
        std::lock_guard<std::mutex> lock(mBufferMutex);
        return (int)((mJitterBuffer.size() * SAMPLES_PER_FRAME + mPcmBuffer.size()) / SAMPLES_PER_FRAME);
    }

    // These counters are read from two independent loops (the periodic log line
    // and the stats report), so they must be plain reads. A destructive read
    // would let whichever loop ran first steal the other's samples.
    int getPLCCount() { return mPlcCount.load(); }
    int getUnderflowCount() { return mUnderflowCount.load(); }
    int getDecodeLagCount() { return mDecodeLagCount.load(); }
    int getDiscardedFrames() { return mDiscardedFrames.load(); }
    int getMaxBufferedFrames() { return mMaxBufferedFrames.load(); }

    // AdaptiveBuffer is mutated from the audio callback, so its fields must be
    // read under the same mutex the callback holds.
    int getTargetFrames() {
        std::lock_guard<std::mutex> lock(mBufferMutex);
        return mAdaptive.targetFrames();
    }
    int getCeilingFrames() {
        std::lock_guard<std::mutex> lock(mBufferMutex);
        return mAdaptive.ceilingFrames();
    }

    /// Percentage of packets that arrived after their media tick had already
    /// been passed over, scaled by 100 so the value survives an int round trip.
    int getLatePercentX100() {
        uint64_t total = mTotalPackets.load();
        if (total == 0) return 0;
        return (int)((mLatePackets.load() * 10000) / total);
    }

    void pushPacket(uint64_t tick, const uint8_t* data, int len) {
        std::lock_guard<std::mutex> lock(mBufferMutex);

        // Cooldown: Ignore packets arriving within 100ms of a reset
        // to prevent sequence misalignment from stale packets.
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - mLastResetTime).count() < 100) {
            return;
        }

        mTotalPackets++;
        // A tick below the expected sequence is late by definition: the decoder
        // has already moved past it.
        if (!mFirstPacket && tick < mExpectedSeq) {
            mLatePackets++;
        }

        mJitterBuffer[tick] = std::vector<uint8_t>(data, data + len);
        if (mJitterBuffer.size() > 50) mJitterBuffer.erase(mJitterBuffer.begin());

        size_t frames = mJitterBuffer.size() + mPcmBuffer.size() / SAMPLES_PER_FRAME;
        int currentMax = mMaxBufferedFrames.load();
        while (frames > (size_t)currentMax && !mMaxBufferedFrames.compare_exchange_weak(currentMax, (int)frames)) {}

        mDecodeCV.notify_one();
    }

private:
    void resetLocked() {
        mJitterBuffer.clear();
        mPcmBuffer.clear();
        mIsBuffering = true;
        mFirstPacket = true;
        mExpectedSeq = 0;
        mPlcCount = 0;
        mUnderflowCount = 0;
        mDecodeLagCount = 0;
        mDiscardedFrames = 0;
        mMaxBufferedFrames = 0;
        mLatePackets = 0;
        mTotalPackets = 0;
        if (mOpusDecoder) opus_decoder_ctl(mOpusDecoder, OPUS_RESET_STATE);
        mLastResetTime = std::chrono::steady_clock::now();
        mDecodeCV.notify_all();
    }

    std::shared_ptr<oboe::AudioStream> mStream;
    std::mutex mStreamMutex;
    std::map<uint64_t, std::vector<uint8_t>> mJitterBuffer;
    std::vector<float> mPcmBuffer;
    std::mutex mBufferMutex;
    std::condition_variable mDecodeCV;
    std::thread mDecodeThread;
    std::atomic<bool> mIsRunning{false};
    std::atomic<bool> mPlcEnabled{true};
    OpusDecoder *mOpusDecoder = nullptr;
    AdaptiveBuffer mAdaptive;
    bool mIsBuffering = true;
    uint64_t mExpectedSeq = 0;
    bool mFirstPacket = true;
    std::atomic<int> mPlcCount{0};
    std::atomic<int> mUnderflowCount{0};
    std::atomic<int> mDecodeLagCount{0};
    std::atomic<int> mDiscardedFrames{0};
    std::atomic<int> mMaxBufferedFrames{0};
    std::atomic<uint64_t> mLatePackets{0};
    std::atomic<uint64_t> mTotalPackets{0};
    std::chrono::steady_clock::time_point mLastResetTime;
    std::function<void(uint64_t)> mResendCallback;
};

static AudioEngine gAudioEngine;

// ---------------------------------------------------------------------------
// Microphone capture engine (Phone -> PC uplink)
//
// Captures 48 kHz mono float PCM via Oboe with InputPreset::VoiceCommunication
// so Android's hardware AEC suppresses speaker bleed in Headset (Both) mode.
// Encodes 20 ms (960-sample) Opus VoIP frames on a dedicated worker thread and
// delivers each packet to Kotlin via JNI.
// ---------------------------------------------------------------------------
class MicCaptureEngine : public oboe::AudioStreamDataCallback, public oboe::AudioStreamErrorCallback {
public:
    MicCaptureEngine() = default;
    ~MicCaptureEngine() { stop(); }

    void setPacketCallback(std::function<void(const uint8_t*, int)> cb) {
        std::lock_guard<std::mutex> lock(mCallbackMutex);
        mPacketCallback = std::move(cb);
    }

    int start() {
        std::lock_guard<std::mutex> lock(mStreamMutex);
        if (mInputStream) return 0;

        int err = 0;
        mOpusEncoder = opus_encoder_create(SAMPLE_RATE, 1, OPUS_APPLICATION_VOIP, &err);
        if (err != OPUS_OK || !mOpusEncoder) {
            LOGI("[Mic] Failed to create Opus encoder: %d", err);
            mOpusEncoder = nullptr;
            return -1;
        }
        opus_encoder_ctl(mOpusEncoder, OPUS_SET_BITRATE(48000));
        opus_encoder_ctl(mOpusEncoder, OPUS_SET_COMPLEXITY(5));
        opus_encoder_ctl(mOpusEncoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));

        {
            std::lock_guard<std::mutex> qLock(mQueueMutex);
            mPcmQueue.clear();
        }

        mIsRunning = true;
        mEncodeThread = std::thread(&MicCaptureEngine::encodeLoop, this);

        oboe::AudioStreamBuilder builder;
        builder.setDirection(oboe::Direction::Input)
               ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
               ->setSharingMode(oboe::SharingMode::Shared)
               ->setInputPreset(oboe::InputPreset::VoiceCommunication)
               ->setFormat(oboe::AudioFormat::Float)
               ->setChannelCount(1)
               ->setSampleRate(SAMPLE_RATE)
               ->setSampleRateConversionQuality(oboe::SampleRateConversionQuality::Medium)
               ->setDataCallback(this)
               ->setErrorCallback(this);

        oboe::Result res = builder.openStream(mInputStream);
        if (res != oboe::Result::OK || !mInputStream) {
            LOGI("[Mic] VoiceCommunication openStream failed (%s); retrying with Generic preset", oboe::convertToText(res));
            builder.setInputPreset(oboe::InputPreset::Generic);
            res = builder.openStream(mInputStream);
        }
        if (res != oboe::Result::OK || !mInputStream) {
            LOGI("[Mic] Failed to open Oboe input stream: %s", oboe::convertToText(res));
            mIsRunning = false;
            mQueueCV.notify_all();
            if (mEncodeThread.joinable()) mEncodeThread.join();
            opus_encoder_destroy(mOpusEncoder);
            mOpusEncoder = nullptr;
            return -2;
        }

        res = mInputStream->requestStart();
        if (res != oboe::Result::OK) {
            LOGI("[Mic] Failed to start Oboe input stream: %s", oboe::convertToText(res));
            mInputStream->close();
            mInputStream.reset();
            mIsRunning = false;
            mQueueCV.notify_all();
            if (mEncodeThread.joinable()) mEncodeThread.join();
            opus_encoder_destroy(mOpusEncoder);
            mOpusEncoder = nullptr;
            return -3;
        }

        LOGI("[Mic] Oboe mic capture started (48kHz mono VoiceCommunication)");
        return 0;
    }

    void stop() {
        std::lock_guard<std::mutex> lock(mStreamMutex);
        mIsRunning = false;
        mQueueCV.notify_all();
        if (mInputStream) {
            mInputStream->stop();
            mInputStream->close();
            mInputStream.reset();
        }
        if (mEncodeThread.joinable()) mEncodeThread.join();
        if (mOpusEncoder) {
            opus_encoder_destroy(mOpusEncoder);
            mOpusEncoder = nullptr;
        }
        std::lock_guard<std::mutex> qLock(mQueueMutex);
        mPcmQueue.clear();
    }

    bool onError(oboe::AudioStream *audioStream, oboe::Result error) override {
        (void)audioStream;
        if (error == oboe::Result::ErrorDisconnected) {
            std::thread([this]() { stop(); start(); }).detach();
        }
        return false;
    }

    oboe::DataCallbackResult onAudioReady(oboe::AudioStream *audioStream, void *audioData, int32_t numFrames) override {
        (void)audioStream;
        if (!mIsRunning || !audioData || numFrames <= 0) {
            return oboe::DataCallbackResult::Continue;
        }
        const float *input = static_cast<const float *>(audioData);
        {
            std::lock_guard<std::mutex> lock(mQueueMutex);
            mPcmQueue.insert(mPcmQueue.end(), input, input + numFrames);
            // Bound queue to ~100 ms so voice latency stays tight.
            if (mPcmQueue.size() > (size_t)(MAX_FRAME_SIZE * 5)) {
                mPcmQueue.erase(mPcmQueue.begin(), mPcmQueue.begin() + (mPcmQueue.size() - MAX_FRAME_SIZE * 2));
            }
        }
        mQueueCV.notify_one();
        return oboe::DataCallbackResult::Continue;
    }

private:
    void encodeLoop() {
        std::vector<float> frame(MAX_FRAME_SIZE);
        std::vector<uint8_t> opusOut(1024);

        while (mIsRunning) {
            {
                std::unique_lock<std::mutex> lock(mQueueMutex);
                mQueueCV.wait_for(lock, std::chrono::milliseconds(50), [this] {
                    return !mIsRunning || mPcmQueue.size() >= (size_t)MAX_FRAME_SIZE;
                });
                if (!mIsRunning) break;
                if (mPcmQueue.size() < (size_t)MAX_FRAME_SIZE) continue;
                memcpy(frame.data(), mPcmQueue.data(), MAX_FRAME_SIZE * sizeof(float));
                mPcmQueue.erase(mPcmQueue.begin(), mPcmQueue.begin() + MAX_FRAME_SIZE);
            }

            if (!mOpusEncoder) continue;
            int bytes = opus_encode_float(
                mOpusEncoder,
                frame.data(),
                MAX_FRAME_SIZE,
                opusOut.data(),
                (opus_int32)opusOut.size()
            );
            if (bytes > 0) {
                std::function<void(const uint8_t*, int)> cb;
                {
                    std::lock_guard<std::mutex> cbLock(mCallbackMutex);
                    cb = mPacketCallback;
                }
                if (cb) cb(opusOut.data(), bytes);
            }
        }
    }

    std::shared_ptr<oboe::AudioStream> mInputStream;
    std::mutex mStreamMutex;
    std::vector<float> mPcmQueue;
    std::mutex mQueueMutex;
    std::condition_variable mQueueCV;
    std::thread mEncodeThread;
    std::atomic<bool> mIsRunning{false};
    OpusEncoder *mOpusEncoder = nullptr;
    std::mutex mCallbackMutex;
    std::function<void(const uint8_t*, int)> mPacketCallback;
};

static MicCaptureEngine gMicEngine;

// ---------------------------------------------------------------------------
// JNI callback plumbing for resend requests.
//
// The decode thread is a plain std::thread, not an Android-managed one, so it
// has no JNIEnv. It has to attach itself to the JVM before it can call back into
// Kotlin to send the request packet.
// ---------------------------------------------------------------------------
static JavaVM* gJvm = nullptr;
static jobject gResendCallbackObj = nullptr;
static jmethodID gResendMethod = nullptr;
static jobject gMicCallbackObj = nullptr;
static jmethodID gMicMethod = nullptr;

extern "C" {

// Must be inside `extern "C"`: the JVM looks this symbol up by its unmangled
// name. Declared outside, it would be C++-mangled and never found, leaving
// gJvm null and silently disabling every callback that needs to attach a
// native thread to the VM.
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    (void)reserved;
    gJvm = vm;
    return JNI_VERSION_1_6;
}

JNIEXPORT jint JNICALL Java_com_example_audiobtbridge_NativeBridge_initNative(JNIEnv *env, jobject thiz) { (void)env; (void)thiz; gAudioEngine.start(); return 0; }
JNIEXPORT void JNICALL Java_com_example_audiobtbridge_NativeBridge_stopNative(JNIEnv *env, jobject thiz) { (void)env; (void)thiz; gAudioEngine.stop(); }
JNIEXPORT void JNICALL Java_com_example_audiobtbridge_NativeBridge_resetAudio(JNIEnv *env, jobject thiz) { (void)env; (void)thiz; gAudioEngine.resetInternal(); }
JNIEXPORT void JNICALL Java_com_example_audiobtbridge_NativeBridge_setBufferSize(JNIEnv *env, jobject thiz, jint size) { (void)env; (void)thiz; gAudioEngine.setBufferSize(size); }
JNIEXPORT void JNICALL Java_com_example_audiobtbridge_NativeBridge_setPlcEnabled(JNIEnv *env, jobject thiz, jboolean enabled) { (void)env; (void)thiz; gAudioEngine.setPlcEnabled(enabled); }
JNIEXPORT void JNICALL Java_com_example_audiobtbridge_NativeBridge_updateAdvancedSettings(JNIEnv *env, jobject thiz, jint pcmTarget, jint catchUpThreshold) {
    (void)env; (void)thiz;
    gAudioEngine.updateAdvancedSettings(pcmTarget, catchUpThreshold);
}
JNIEXPORT jint JNICALL Java_com_example_audiobtbridge_NativeBridge_getBufferDepth(JNIEnv *env, jobject thiz) { (void)env; (void)thiz; return gAudioEngine.getBufferDepth(); }
JNIEXPORT jint JNICALL Java_com_example_audiobtbridge_NativeBridge_getPLCCount(JNIEnv *env, jobject thiz) { (void)env; (void)thiz; return gAudioEngine.getPLCCount(); }
JNIEXPORT jint JNICALL Java_com_example_audiobtbridge_NativeBridge_getUnderflowCount(JNIEnv *env, jobject thiz) { (void)env; (void)thiz; return gAudioEngine.getUnderflowCount(); }
JNIEXPORT jint JNICALL Java_com_example_audiobtbridge_NativeBridge_getDecodeLagCount(JNIEnv *env, jobject thiz) { (void)env; (void)thiz; return gAudioEngine.getDecodeLagCount(); }
JNIEXPORT jint JNICALL Java_com_example_audiobtbridge_NativeBridge_getDiscardedFrames(JNIEnv *env, jobject thiz) { (void)env; (void)thiz; return gAudioEngine.getDiscardedFrames(); }
JNIEXPORT jint JNICALL Java_com_example_audiobtbridge_NativeBridge_getMaxBufferedFrames(JNIEnv *env, jobject thiz) { (void)env; (void)thiz; return gAudioEngine.getMaxBufferedFrames(); }
JNIEXPORT jint JNICALL Java_com_example_audiobtbridge_NativeBridge_getTargetFrames(JNIEnv *env, jobject thiz) { (void)env; (void)thiz; return gAudioEngine.getTargetFrames(); }
JNIEXPORT jint JNICALL Java_com_example_audiobtbridge_NativeBridge_getCeilingFrames(JNIEnv *env, jobject thiz) { (void)env; (void)thiz; return gAudioEngine.getCeilingFrames(); }
JNIEXPORT jint JNICALL Java_com_example_audiobtbridge_NativeBridge_getLatePercentX100(JNIEnv *env, jobject thiz) { (void)env; (void)thiz; return gAudioEngine.getLatePercentX100(); }

JNIEXPORT void JNICALL Java_com_example_audiobtbridge_NativeBridge_setResendCallback(JNIEnv *env, jobject thiz, jobject callback) {
    (void)thiz;
    if (gResendCallbackObj != nullptr) {
        env->DeleteGlobalRef(gResendCallbackObj);
        gResendCallbackObj = nullptr;
    }
    gResendMethod = nullptr;

    if (callback == nullptr) {
        gAudioEngine.setResendCallback(nullptr);
        return;
    }

    gResendCallbackObj = env->NewGlobalRef(callback);
    jclass cls = env->GetObjectClass(callback);
    gResendMethod = env->GetMethodID(cls, "onResendRequest", "(J)V");
    env->DeleteLocalRef(cls);

    if (gResendMethod == nullptr) {
        LOGI("[Jitter] Resend callback has no onResendRequest(long) method; retransmission disabled");
        env->DeleteGlobalRef(gResendCallbackObj);
        gResendCallbackObj = nullptr;
        gAudioEngine.setResendCallback(nullptr);
        return;
    }
    LOGI("[Jitter] Resend callback registered; retransmission enabled");

    gAudioEngine.setResendCallback([](uint64_t tick) {
        if (gJvm == nullptr || gResendCallbackObj == nullptr || gResendMethod == nullptr) return;

        JNIEnv* env = nullptr;
        bool attached = false;
        jint status = gJvm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
        if (status == JNI_EDETACHED) {
            if (gJvm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
            attached = true;
        } else if (status != JNI_OK) {
            return;
        }

        env->CallVoidMethod(gResendCallbackObj, gResendMethod, static_cast<jlong>(tick));

        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (attached) gJvm->DetachCurrentThread();
    });
}

JNIEXPORT void JNICALL Java_com_example_audiobtbridge_NativeBridge_writeToNativeBuffer(JNIEnv *env, jobject thiz, jbyteArray data, jint length) {
    (void)thiz;
    jbyte* buffer = env->GetByteArrayElements(data, nullptr);
    if (buffer != nullptr && length > PACKET_HEADER_LEN) {
        // The Kotlin side strips the "AS2P_AUDIO" prefix, so what arrives here
        // starts at the media tick.
        uint64_t tick = 0;
        memcpy(&tick, buffer, 8);
        gAudioEngine.pushPacket(tick, reinterpret_cast<const uint8_t*>(buffer + PACKET_HEADER_LEN), (int)length - PACKET_HEADER_LEN);
    }
    if (buffer != nullptr) env->ReleaseByteArrayElements(data, buffer, JNI_ABORT);
}

JNIEXPORT jint JNICALL Java_com_example_audiobtbridge_NativeBridge_startMicNative(JNIEnv *env, jobject thiz) {
    (void)env;
    (void)thiz;
    return gMicEngine.start();
}

JNIEXPORT void JNICALL Java_com_example_audiobtbridge_NativeBridge_stopMicNative(JNIEnv *env, jobject thiz) {
    (void)env;
    (void)thiz;
    gMicEngine.stop();
}

JNIEXPORT void JNICALL Java_com_example_audiobtbridge_NativeBridge_setMicCallback(JNIEnv *env, jobject thiz, jobject callback) {
    (void)thiz;
    if (gMicCallbackObj != nullptr) {
        env->DeleteGlobalRef(gMicCallbackObj);
        gMicCallbackObj = nullptr;
    }
    gMicMethod = nullptr;

    if (callback == nullptr) {
        gMicEngine.setPacketCallback(nullptr);
        return;
    }

    gMicCallbackObj = env->NewGlobalRef(callback);
    jclass cls = env->GetObjectClass(callback);
    gMicMethod = env->GetMethodID(cls, "onMicPacket", "([B)V");
    env->DeleteLocalRef(cls);

    if (gMicMethod == nullptr) {
        LOGI("[Mic] Mic callback has no onMicPacket(byte[]) method; mic uplink disabled");
        env->DeleteGlobalRef(gMicCallbackObj);
        gMicCallbackObj = nullptr;
        gMicEngine.setPacketCallback(nullptr);
        return;
    }

    gMicEngine.setPacketCallback([](const uint8_t* data, int len) {
        if (gJvm == nullptr || gMicCallbackObj == nullptr || gMicMethod == nullptr || len <= 0) return;

        JNIEnv* jenv = nullptr;
        bool attached = false;
        jint status = gJvm->GetEnv(reinterpret_cast<void**>(&jenv), JNI_VERSION_1_6);
        if (status == JNI_EDETACHED) {
            if (gJvm->AttachCurrentThread(&jenv, nullptr) != JNI_OK) return;
            attached = true;
        } else if (status != JNI_OK) {
            return;
        }

        jbyteArray arr = jenv->NewByteArray(len);
        if (arr != nullptr) {
            jenv->SetByteArrayRegion(arr, 0, len, reinterpret_cast<const jbyte*>(data));
            jenv->CallVoidMethod(gMicCallbackObj, gMicMethod, arr);
            jenv->DeleteLocalRef(arr);
        }

        if (jenv->ExceptionCheck()) {
            jenv->ExceptionDescribe();
            jenv->ExceptionClear();
        }
        if (attached) gJvm->DetachCurrentThread();
    });
}
}
