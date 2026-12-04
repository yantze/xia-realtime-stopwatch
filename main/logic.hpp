#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_set>
#include <utility>

namespace xia {

enum class Mode { Realtime, PushToTalk };
enum class Gesture { None, Toggle, StartRecording, StopRecording, Retry };
enum class Screen { Setup, Connecting, Recording, Thinking, Playing, Paused, NetworkError, AuthError, AudioError };

class ButtonA {
public:
    Gesture update(bool down, uint32_t now, Mode mode, bool retryAvailable = false) {
        if (!down_ && pending_ && now - releasedAt_ > doubleClickMs) pending_ = false;
        if (down != down_) {
            down_ = down;
            if (down) {
                pressedAt_ = now;
                held_ = false;
                return Gesture::None;
            }
            if (held_) return Gesture::StopRecording;
            if (now - pressedAt_ < longPressMs) {
                if (retryAvailable) {
                    pending_ = false;
                    return Gesture::Retry;
                }
                if (pending_) {
                    pending_ = false;
                    return Gesture::Toggle;
                }
                releasedAt_ = now;
                pending_ = true;
            } else {
                pending_ = false;
            }
        }
        if (down_ && !held_ && !retryAvailable && mode == Mode::PushToTalk && now - pressedAt_ >= longPressMs) {
            pending_ = false;
            held_ = true;
            return Gesture::StartRecording;
        }
        return Gesture::None;
    }

private:
    static constexpr uint32_t doubleClickMs = 350;
    static constexpr uint32_t longPressMs = 450;
    uint32_t pressedAt_ = 0;
    uint32_t releasedAt_ = 0;
    bool down_ = false;
    bool held_ = false;
    bool pending_ = false;
};

class PlayoutBuffer {
public:
    static constexpr size_t startSamples = 16000 * 1200 / 1000;
    static constexpr size_t restartSamples = 16000 * 1600 / 1000;

    size_t next(size_t available, size_t frameSamples, bool draining) {
        if (!primed_) {
            const size_t target = rebuffering_ ? restartSamples : startSamples;
            if (available < target && !draining) return 0;
            primed_ = available != 0;
        }
        if (!draining && available < frameSamples) {
            ++underruns_;
            rebuffering_ = true;
            primed_ = false;
            return 0;
        }
        if (!available) reset();
        return available < frameSamples ? available : frameSamples;
    }

    void reset() { primed_ = rebuffering_ = false; }
    unsigned underruns() const { return underruns_; }

private:
    bool primed_ = false;
    bool rebuffering_ = false;
    unsigned underruns_ = 0;
};

class VoiceGate {
public:
    // Upload the trailing silence so remote turn detection can commit the utterance.
    bool send(bool speech) {
        if (speech) {
            silentPackets_ = 18;
            return true;
        }
        if (!silentPackets_) return false;
        --silentPackets_;
        return true;
    }
    void reset() { silentPackets_ = 0; }

private:
    unsigned silentPackets_ = 0;
};

struct Exchange {
    std::string user;
    std::string assistant;
};

class History {
public:
    void add(std::string user, std::string assistant) {
        if (user.empty() || assistant.empty()) return;
        if (exchanges_.size() == 6) exchanges_.pop_front();
        trimUtf8(user);
        trimUtf8(assistant);
        exchanges_.push_back({std::move(user), std::move(assistant)});
    }

    const std::deque<Exchange>& exchanges() const { return exchanges_; }

private:
    static void trimUtf8(std::string& text) {
        constexpr size_t maxBytes = 2048;
        if (text.size() <= maxBytes) return;
        size_t end = maxBytes;
        while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) --end;
        text.resize(end);
    }

    std::deque<Exchange> exchanges_;
};

// A manual turn starts generation once both its audio and any previous cancellation are acknowledged.
class ManualTurn {
public:
    void commit() { pending_ = true; }
    void acknowledged() { if (pending_) acknowledged_ = true; }
    bool takeResponse(bool previousResponseActive) {
        if (!pending_ || !acknowledged_ || previousResponseActive) return false;
        reset();
        return true;
    }
    bool pending() const { return pending_; }
    void reset() { pending_ = acknowledged_ = false; }

private:
    bool pending_ = false;
    bool acknowledged_ = false;
};

class ReplyIds {
public:
    void interrupt(const std::string& id) { if (!id.empty()) interrupted_ = id; }
    bool acceptsAudio(const std::string& id) const { return !id.empty() && id != interrupted_; }
    bool takeToolCall(const std::string& id) { return !id.empty() && toolCalls_.insert(id).second; }
    void reset() {
        interrupted_.clear();
        toolCalls_.clear();
    }
private:
    std::string interrupted_;
    std::unordered_set<std::string> toolCalls_;
};

}  // namespace xia
