/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern "C" {
#include <tinyalsa/asoundlib.h>
}

namespace aidl::android::hardware::audio::core::primary {

// Software mixer for one ALSA playback PCM.
//
// The car audio policy gives every volume group its own output bus (media,
// navigation, voice command, call, ...), and AudioFlinger opens a HAL output
// stream per bus. All of them land on the same ALSA playback PCM, which can only
// be opened once, and the SoC can't mix in hardware (TDMOUT takes one FRDDR).
// So the bus streams write into an OutputMixer instead: it owns the PCM, sums
// the streams and writes the result. Each stream applies its own bus gain, EQ
// and balance/fader before it hands its frames over, so per-group volume and
// ducking work as before.
//
// A client's write() blocks while its ring buffer is full, so the streams are
// paced by the DAC clock. The PCM keeps the period layout the direct path used
// (stream buffer / 4 per period, 4 periods), which the snd-aloop radio loopback
// timer depends on.
//
// The primary output mixer is kept alive from HAL start (startKeepAlive): it opens
// the PCM right away and writes silence while no stream plays, so the DACs on the
// car audio module always have their clocks. vendor.audio.output_running tells the
// VHAL when the PCM is actually running; it keeps the amplifier off until then
// (no noise from unclocked DACs when the amp comes on).
class OutputMixer : public std::enable_shared_from_this<OutputMixer> {
  public:
    class Client {
      public:
        ~Client();
        // Copies `frames` frames into the ring buffer, waiting for space for at most
        // `timeoutMs`. Returns the number of frames taken (the rest is dropped).
        size_t write(const void* buffer, size_t frames, int timeoutMs);
        // Estimated playback latency of this client: ring fill + ALSA buffer.
        int32_t latencyMs() const;
        const std::string& name() const { return mName; }

      private:
        friend class OutputMixer;
        Client(std::shared_ptr<OutputMixer> mixer, std::string name, size_t capacityFrames);

        const std::shared_ptr<OutputMixer> mMixer;
        const std::string mName;
        // Ring buffer, guarded by mMixer->mLock.
        std::vector<uint8_t> mRing;
        size_t mCapacityFrames;
        size_t mReadFrame = 0;
        size_t mFillFrames = 0;
    };

    // The mixer for a card/device, created on first use. It lives as long as a
    // client holds it.
    static std::shared_ptr<OutputMixer> get(int card, int device);

    // Opens the PCM of card/device at once with `config` (period = bufferFrames / 4)
    // and keeps it running for the life of the process, writing silence while no
    // stream plays. Streams with a different configuration may take over the PCM
    // while none is connected.
    static void startKeepAlive(int card, int device, const struct pcm_config& config,
                               size_t bufferFrames);

    // Formats the mixer can sum.
    static bool isFormatSupported(enum pcm_format format);

    // Registers a stream. The first client sets the PCM configuration (channels,
    // rate, format; period = bufferFrames / 4); later clients must match it.
    // Returns nullptr on a mismatch or an unsupported format.
    std::unique_ptr<Client> addClient(const struct pcm_config& config, size_t bufferFrames,
                                      const std::string& name);

    ~OutputMixer();

  private:
    OutputMixer(int card, int device);

    void removeClient(Client* client);
    void configureLocked(const struct pcm_config& config, size_t bufferFrames);
    void allocateBuffersLocked();
    void setRunning(bool running);
    void threadLoop();
    bool openPcmLocked();
    void closePcm();
    void mixClientLocked(Client* client, size_t frames);
    void convertAccumulator(size_t frames);
    size_t frameBytes() const;

    const int mCard;
    const int mDevice;

    mutable std::mutex mLock;
    std::condition_variable mCv;  // space freed (for writers) / client added (for the thread)
    std::vector<Client*> mClients;
    bool mConfigured = false;
    struct pcm_config mConfig = {};
    size_t mPeriodFrames = 0;
    bool mStop = false;
    bool mKeepAlive = false;     // keep the PCM open (silence) without clients
    bool mNeedRealloc = false;   // mConfig changed: the thread reopens the PCM
    bool mRunning = false;       // last value of vendor.audio.output_running (thread only)

    // Mixer thread state.
    struct pcm* mPcm = nullptr;
    std::vector<int64_t> mAccInt;  // S16/S32 accumulator
    std::vector<float> mAccFloat;  // float accumulator
    std::vector<uint8_t> mOut;     // one period in the PCM format
    std::vector<uint8_t> mTmp;     // one period read from a client
    std::thread mThread;

    static std::shared_ptr<OutputMixer> sKeepAlive;
    static std::mutex sRegistryLock;
    static std::map<std::pair<int, int>, std::weak_ptr<OutputMixer>> sRegistry;
};

}  // namespace aidl::android::hardware::audio::core::primary
