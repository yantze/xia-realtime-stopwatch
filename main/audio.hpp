#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace xia {

class PcmRing {
public:
    explicit PcmRing(size_t capacity) : samples_(capacity) {}
    bool push(const int16_t* samples, size_t count);
    size_t pop(int16_t* output, size_t limit);
    void clear();
    size_t size() const;

private:
    mutable std::mutex lock_;
    std::vector<int16_t> samples_;
    size_t start_ = 0;
    size_t fill_ = 0;
};

struct AudioMetrics {
    uint32_t blocks;
    uint32_t referenceBlocks;
    uint64_t rawPower;
    uint64_t cleanPower;
    uint64_t referencePower;
};

struct PlaybackMetrics {
    unsigned underruns;
    unsigned readTimeouts;
    unsigned writeTimeouts;
    unsigned rxDmaOverflows;
    unsigned txDmaOverflows;
};

class Audio {
public:
    static constexpr unsigned maxVolume = 100;

    bool start();
    void capture(bool enabled);
    void clearCapture() { microphone_.clear(); }
    size_t captured() const { return microphone_.size(); }
    bool failed() const { return failure_.load(); }
    size_t read(int16_t* samples, size_t count) { return microphone_.pop(samples, count); }
    bool enqueue24k(const int16_t* samples, size_t count);
    void finishPlayback() { playbackFinished_.store(true); }
    void stopPlayback();
    bool playing() const;
    bool speakerActive() const;
    unsigned volume() const { return volume_.load(std::memory_order_relaxed); }
    void setVolume(unsigned level) { volume_.store(level, std::memory_order_relaxed); }
    size_t bufferedPlayback() const { return speaker_.size(); }
    PlaybackMetrics playbackMetrics() const {
        return {underruns_.load(), readTimeouts_.load(), writeTimeouts_.load(),
                rxDmaOverflows_.load(), txDmaOverflows_.load()};
    }
    bool runDiagnostic();
    AudioMetrics takeDiagnostic();

private:
    static void runTask(void* self);
    void run();

    PcmRing microphone_{16000 * 2};
    PcmRing speaker_{16000 * 20};
    std::atomic_bool captureEnabled_{false};
    std::atomic_bool failure_{false};
    std::atomic_uint32_t captureEpoch_{0};
    std::atomic_bool captureOverflow_{false};
    std::atomic_uint32_t playbackGeneration_{0};
    std::atomic_bool playbackFinished_{true};
    std::atomic_uint volume_{maxVolume};
    std::atomic_uint underruns_{0};
    std::atomic_uint readTimeouts_{0};
    std::atomic_uint writeTimeouts_{0};
    std::atomic_uint rxDmaOverflows_{0};
    std::atomic_uint txDmaOverflows_{0};
    std::atomic_uint32_t tailUntilMs_{0};
    std::atomic_bool diagnostic_{false};
    std::atomic_bool diagnosticReady_{false};
    AudioMetrics metrics_{};
    void* rx_ = nullptr;
    void* tx_ = nullptr;
    void* aec_ = nullptr;
    void* resampler_ = nullptr;

public:
    bool takeCaptureOverflow() { return captureOverflow_.exchange(false); }
};

}  // namespace xia
