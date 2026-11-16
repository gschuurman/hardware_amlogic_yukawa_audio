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

#define LOG_TAG "AHAL_OutputMixer"

#include "OutputMixer.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <pthread.h>
#include <sys/resource.h>
#include <system/thread_defs.h>
#include <unistd.h>

namespace aidl::android::hardware::audio::core::primary {

namespace {

constexpr unsigned int kPeriodCount = 4;
constexpr char kOutputRunningProp[] = "vendor.audio.output_running";

size_t sampleBytes(enum pcm_format format) {
    switch (format) {
        case PCM_FORMAT_S16_LE:
            return 2;
        case PCM_FORMAT_S32_LE:
        case PCM_FORMAT_FLOAT_LE:
            return 4;
        default:
            return 0;
    }
}

}  // namespace

std::shared_ptr<OutputMixer> OutputMixer::sKeepAlive;
std::mutex OutputMixer::sRegistryLock;
std::map<std::pair<int, int>, std::weak_ptr<OutputMixer>> OutputMixer::sRegistry;

// static
std::shared_ptr<OutputMixer> OutputMixer::get(int card, int device) {
    std::lock_guard l(sRegistryLock);
    auto& weak = sRegistry[{card, device}];
    if (auto mixer = weak.lock()) return mixer;
    std::shared_ptr<OutputMixer> mixer(new OutputMixer(card, device));
    weak = mixer;
    return mixer;
}

// static
bool OutputMixer::isFormatSupported(enum pcm_format format) {
    return sampleBytes(format) != 0;
}

// static
void OutputMixer::startKeepAlive(int card, int device, const struct pcm_config& config,
                                 size_t bufferFrames) {
    // A vendor. property survives a HAL restart: nothing runs until the PCM does.
    ::android::base::SetProperty(kOutputRunningProp, "false");
    if (!isFormatSupported(config.format) || config.channels == 0 || config.rate == 0 ||
        bufferFrames < kPeriodCount) {
        LOG(ERROR) << __func__ << ": unsupported config: format " << config.format << ", "
                   << config.channels << " ch, " << config.rate << " Hz, buffer "
                   << bufferFrames;
        return;
    }
    auto mixer = get(card, device);
    {
        std::lock_guard l(mixer->mLock);
        mixer->mKeepAlive = true;
        if (!mixer->mConfigured) {
            mixer->configureLocked(config, bufferFrames);
            mixer->mConfigured = true;
        }
        if (!mixer->mThread.joinable()) {
            mixer->mThread = std::thread(&OutputMixer::threadLoop, mixer.get());
        }
    }
    mixer->mCv.notify_all();
    std::lock_guard l(sRegistryLock);
    sKeepAlive = std::move(mixer);  // held for the life of the process
}

OutputMixer::OutputMixer(int card, int device) : mCard(card), mDevice(device) {}

OutputMixer::~OutputMixer() {
    {
        std::lock_guard l(mLock);
        mStop = true;
    }
    mCv.notify_all();
    if (mThread.joinable()) mThread.join();
    closePcm();
    LOG(INFO) << __func__ << ": card " << mCard << " device " << mDevice << " released";
}

size_t OutputMixer::frameBytes() const {
    return sampleBytes(mConfig.format) * mConfig.channels;
}

std::unique_ptr<OutputMixer::Client> OutputMixer::addClient(const struct pcm_config& config,
                                                            size_t bufferFrames,
                                                            const std::string& name) {
    if (!isFormatSupported(config.format) || config.channels == 0 || config.rate == 0 ||
        bufferFrames < kPeriodCount) {
        LOG(ERROR) << __func__ << ": unsupported config for '" << name << "': format "
                   << config.format << ", " << config.channels << " ch, " << config.rate
                   << " Hz, buffer " << bufferFrames;
        return nullptr;
    }
    std::unique_lock l(mLock);
    const bool matches = config.channels == mConfig.channels && config.rate == mConfig.rate &&
                         config.format == mConfig.format;
    if (!mConfigured || (!matches && mClients.empty())) {
        if (mConfigured) {
            // Only the keep-alive silence is playing: let the stream have its format.
            LOG(WARNING) << __func__ << ": '" << name << "' (" << config.channels << " ch, "
                         << config.rate << " Hz, format " << config.format
                         << ") reopens the idle PCM (was " << mConfig.channels << " ch, "
                         << mConfig.rate << " Hz, format " << mConfig.format << ")";
        }
        configureLocked(config, bufferFrames);
        mConfigured = true;
    } else if (!matches) {
        LOG(ERROR) << __func__ << ": '" << name << "' (" << config.channels << " ch, "
                   << config.rate << " Hz, format " << config.format
                   << ") doesn't match the running mix (" << mConfig.channels << " ch, "
                   << mConfig.rate << " Hz, format " << mConfig.format << ")";
        return nullptr;
    }
    // Ring: the stream buffer (85 ms), as the per-stream pipe of the direct path.
    std::unique_ptr<Client> client(
            new Client(shared_from_this(), name, std::max(bufferFrames, 2 * mPeriodFrames)));
    client->mRing.assign(client->mCapacityFrames * frameBytes(), 0);
    mClients.push_back(client.get());
    if (!mThread.joinable()) {
        mThread = std::thread(&OutputMixer::threadLoop, this);
    }
    LOG(INFO) << __func__ << ": '" << name << "' joined, " << mClients.size() << " stream(s)";
    l.unlock();
    mCv.notify_all();
    return client;
}

// Takes a new PCM configuration. The thread reopens the PCM and resizes its
// buffers before it mixes the next period.
void OutputMixer::configureLocked(const struct pcm_config& config, size_t bufferFrames) {
    mConfig = {};
    mConfig.channels = config.channels;
    mConfig.rate = config.rate;
    mConfig.format = config.format;
    mPeriodFrames = bufferFrames / kPeriodCount;
    mConfig.period_size = mPeriodFrames;
    mConfig.period_count = kPeriodCount;
    mConfig.start_threshold = mPeriodFrames;
    mConfig.stop_threshold = mPeriodFrames * kPeriodCount;
    mConfig.avail_min = mPeriodFrames;
    mNeedRealloc = true;
    LOG(INFO) << __func__ << ": card " << mCard << " device " << mDevice << ": "
              << mConfig.channels << " ch, " << mConfig.rate << " Hz, format " << mConfig.format
              << ", period " << mPeriodFrames << " x " << kPeriodCount
              << (mKeepAlive ? " (kept alive)" : "");
}

void OutputMixer::allocateBuffersLocked() {
    mAccInt.assign(mPeriodFrames * mConfig.channels, 0);
    mAccFloat.assign(mPeriodFrames * mConfig.channels, 0.0f);
    mOut.assign(mPeriodFrames * frameBytes(), 0);
    mTmp.assign(mPeriodFrames * frameBytes(), 0);
    mNeedRealloc = false;
}

void OutputMixer::setRunning(bool running) {
    if (!mKeepAlive || running == mRunning) return;
    mRunning = running;
    ::android::base::SetProperty(kOutputRunningProp, running ? "true" : "false");
    LOG(INFO) << "Primary output " << (running ? "running" : "stopped") << " (card " << mCard
              << " device " << mDevice << ")";
}

void OutputMixer::removeClient(Client* client) {
    {
        std::lock_guard l(mLock);
        mClients.erase(std::remove(mClients.begin(), mClients.end(), client), mClients.end());
        LOG(INFO) << __func__ << ": '" << client->mName << "' left, " << mClients.size()
                  << " stream(s)";
    }
    mCv.notify_all();
}

bool OutputMixer::openPcmLocked() {
    struct pcm_config config = mConfig;
    struct pcm* pcm = pcm_open(mCard, mDevice, PCM_OUT | PCM_MONOTONIC, &config);
    if (pcm == nullptr || !pcm_is_ready(pcm)) {
        LOG(ERROR) << __func__ << ": card " << mCard << " device " << mDevice << ": "
                   << (pcm ? pcm_get_error(pcm) : "pcm_open failed");
        if (pcm) pcm_close(pcm);
        return false;
    }
    mPcm = pcm;
    return true;
}

void OutputMixer::closePcm() {
    if (mPcm != nullptr) {
        pcm_close(mPcm);
        mPcm = nullptr;
    }
}

// Adds up to `frames` frames of the client's ring to the accumulator (the
// rest of the client's share of this period is silence: an underrun or a
// paused stream).
void OutputMixer::mixClientLocked(Client* client, size_t frames) {
    const size_t fb = frameBytes();
    const size_t n = std::min(frames, client->mFillFrames);
    size_t done = 0;
    while (done < n) {
        const size_t chunk = std::min(n - done, client->mCapacityFrames - client->mReadFrame);
        std::memcpy(&mTmp[done * fb], &client->mRing[client->mReadFrame * fb], chunk * fb);
        client->mReadFrame = (client->mReadFrame + chunk) % client->mCapacityFrames;
        done += chunk;
    }
    client->mFillFrames -= n;
    const size_t samples = n * mConfig.channels;
    switch (mConfig.format) {
        case PCM_FORMAT_S16_LE: {
            const int16_t* s = reinterpret_cast<const int16_t*>(mTmp.data());
            for (size_t i = 0; i < samples; ++i) mAccInt[i] += s[i];
            break;
        }
        case PCM_FORMAT_S32_LE: {
            const int32_t* s = reinterpret_cast<const int32_t*>(mTmp.data());
            for (size_t i = 0; i < samples; ++i) mAccInt[i] += s[i];
            break;
        }
        case PCM_FORMAT_FLOAT_LE: {
            const float* s = reinterpret_cast<const float*>(mTmp.data());
            for (size_t i = 0; i < samples; ++i) mAccFloat[i] += s[i];
            break;
        }
        default:
            break;
    }
}

// Accumulator -> one period in the PCM format, saturating.
void OutputMixer::convertAccumulator(size_t frames) {
    const size_t samples = frames * mConfig.channels;
    switch (mConfig.format) {
        case PCM_FORMAT_S16_LE: {
            int16_t* d = reinterpret_cast<int16_t*>(mOut.data());
            for (size_t i = 0; i < samples; ++i) {
                d[i] = static_cast<int16_t>(std::clamp<int64_t>(
                        mAccInt[i], std::numeric_limits<int16_t>::min(),
                        std::numeric_limits<int16_t>::max()));
            }
            break;
        }
        case PCM_FORMAT_S32_LE: {
            int32_t* d = reinterpret_cast<int32_t*>(mOut.data());
            for (size_t i = 0; i < samples; ++i) {
                d[i] = static_cast<int32_t>(std::clamp<int64_t>(
                        mAccInt[i], std::numeric_limits<int32_t>::min(),
                        std::numeric_limits<int32_t>::max()));
            }
            break;
        }
        case PCM_FORMAT_FLOAT_LE: {
            float* d = reinterpret_cast<float*>(mOut.data());
            for (size_t i = 0; i < samples; ++i) d[i] = std::clamp(mAccFloat[i], -1.0f, 1.0f);
            break;
        }
        default:
            break;
    }
}

void OutputMixer::threadLoop() {
    pthread_setname_np(pthread_self(), "out_mixer");
    setpriority(PRIO_PROCESS, gettid(), ANDROID_PRIORITY_URGENT_AUDIO);
    bool openFailedLogged = false;

    std::unique_lock l(mLock);
    while (!mStop) {
        if (mNeedRealloc) {
            // New configuration: reopen the PCM with it.
            if (mPcm != nullptr) {
                l.unlock();
                closePcm();
                setRunning(false);
                l.lock();
            }
            allocateBuffersLocked();
            continue;
        }
        const auto periodDuration =
                std::chrono::microseconds(1000000LL * mPeriodFrames / std::max(1u, mConfig.rate));
        const size_t periodBytes = mPeriodFrames * frameBytes();
        if (mClients.empty() && !mKeepAlive) {
            // The last stream went to standby: release the PCM until one comes back.
            if (mPcm != nullptr) {
                l.unlock();
                closePcm();
                l.lock();
                continue;
            }
            mCv.wait(l, [this] { return mStop || !mClients.empty() || mNeedRealloc; });
            continue;
        }
        if (mPcm == nullptr && !openPcmLocked()) {
            // Keep the streams moving (their data is dropped) and retry, e.g. while a
            // test tool holds the PCM or the card isn't up yet.
            if (!openFailedLogged) {
                LOG(WARNING) << __func__ << ": PCM busy or absent, discarding until it opens";
                openFailedLogged = true;
            }
            for (Client* c : mClients) {
                c->mFillFrames = 0;
                c->mReadFrame = 0;
            }
            mCv.notify_all();
            mCv.wait_for(l, periodDuration, [this] { return mStop || mNeedRealloc; });
            continue;
        }
        openFailedLogged = false;

        // With no clients this is a period of silence (keep-alive).
        std::fill(mAccInt.begin(), mAccInt.end(), 0);
        std::fill(mAccFloat.begin(), mAccFloat.end(), 0.0f);
        for (Client* c : mClients) mixClientLocked(c, mPeriodFrames);
        convertAccumulator(mPeriodFrames);
        l.unlock();
        mCv.notify_all();  // ring space freed

        // Blocks until the DAC has room for a period: this paces the whole mix.
        if (int err = pcm_write(mPcm, mOut.data(), periodBytes); err != 0) {
            LOG(WARNING) << __func__ << ": pcm_write: " << pcm_get_error(mPcm)
                         << ", reopening the PCM";
            closePcm();
            setRunning(false);
        } else {
            setRunning(true);
        }
        l.lock();
    }
}

OutputMixer::Client::Client(std::shared_ptr<OutputMixer> mixer, std::string name,
                            size_t capacityFrames)
    : mMixer(std::move(mixer)), mName(std::move(name)), mCapacityFrames(capacityFrames) {}

OutputMixer::Client::~Client() {
    mMixer->removeClient(this);
}

size_t OutputMixer::Client::write(const void* buffer, size_t frames, int timeoutMs) {
    OutputMixer& m = *mMixer;
    const size_t fb = m.frameBytes();
    const uint8_t* src = static_cast<const uint8_t*>(buffer);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    size_t written = 0;
    std::unique_lock l(m.mLock);
    while (written < frames) {
        if (mFillFrames == mCapacityFrames) {
            if (m.mCv.wait_until(l, deadline) == std::cv_status::timeout &&
                mFillFrames == mCapacityFrames) {
                break;
            }
            continue;
        }
        const size_t writeFrame = (mReadFrame + mFillFrames) % mCapacityFrames;
        const size_t chunk = std::min({frames - written, mCapacityFrames - mFillFrames,
                                       mCapacityFrames - writeFrame});
        std::memcpy(&mRing[writeFrame * fb], src + written * fb, chunk * fb);
        mFillFrames += chunk;
        written += chunk;
    }
    if (written < frames) {
        LOG(WARNING) << "write: '" << mName << "' mixer stalled, dropped " << (frames - written)
                     << " frames";
    }
    return written;
}

int32_t OutputMixer::Client::latencyMs() const {
    OutputMixer& m = *mMixer;
    std::lock_guard l(m.mLock);
    if (m.mConfig.rate == 0) return 0;
    const size_t frames = mFillFrames + m.mPeriodFrames * kPeriodCount;
    return static_cast<int32_t>(1000LL * frames / m.mConfig.rate);
}

}  // namespace aidl::android::hardware::audio::core::primary
