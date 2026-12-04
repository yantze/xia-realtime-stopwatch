#include "logic.hpp"

#include <array>
#include <cassert>
#include <iostream>

int main() {
    using namespace xia;
    ButtonA button;
    constexpr auto live = Mode::Realtime;
    constexpr auto ptt = Mode::PushToTalk;
    assert(button.update(true, 0, live) == Gesture::None);
    assert(button.update(false, 70, live) == Gesture::None);
    assert(button.update(true, 160, live) == Gesture::None);
    assert(button.update(false, 220, live) == Gesture::Toggle);
    assert(button.update(true, 500, ptt) == Gesture::None);
    assert(button.update(true, 949, ptt) == Gesture::None);
    assert(button.update(true, 950, ptt) == Gesture::StartRecording);
    assert(button.update(true, 1050, ptt) == Gesture::None);
    assert(button.update(false, 1100, ptt) == Gesture::StopRecording);
    assert(button.update(false, 1101, ptt) == Gesture::None);
    assert(button.update(true, 1200, ptt) == Gesture::None);
    assert(button.update(false, 1240, ptt) == Gesture::None);
    assert(button.update(true, 1320, ptt) == Gesture::None);
    assert(button.update(false, 1370, ptt) == Gesture::Toggle);

    ButtonA separated;
    assert(separated.update(true, 0, ptt) == Gesture::None);
    assert(separated.update(false, 20, ptt) == Gesture::None);
    assert(separated.update(true, 400, ptt) == Gesture::None);
    assert(separated.update(false, 430, ptt) == Gesture::None);
    assert(separated.update(true, 500, ptt) == Gesture::None);
    assert(separated.update(true, 1000, ptt) == Gesture::StartRecording);
    assert(separated.update(false, 1050, ptt) == Gesture::StopRecording);

    ButtonA retry;
    assert(retry.update(true, 10, live, true) == Gesture::None);
    assert(retry.update(false, 80, live, true) == Gesture::Retry);
    assert(retry.update(true, 120, ptt, true) == Gesture::None);
    assert(retry.update(true, 590, ptt, true) == Gesture::None);
    assert(retry.update(false, 650, ptt, true) == Gesture::None);
    assert(retry.update(true, 700, ptt) == Gesture::None);
    assert(retry.update(false, 750, ptt) == Gesture::None);

    PlayoutBuffer playout;
    assert(playout.next(1600, 512, false) == 0);
    assert(playout.next(PlayoutBuffer::targetSamples, 512, false) == 512);
    assert(playout.next(256, 512, false) == 0);
    assert(playout.underruns() == 1);
    assert(playout.next(PlayoutBuffer::targetSamples - 1, 512, false) == 0);
    assert(playout.next(1600, 512, false) == 0);
    assert(playout.next(256, 512, true) == 256);
    assert(playout.next(0, 512, true) == 0);
    assert(playout.next(512, 512, false) == 0);

    // 400 ms fragments with a 1.28-second arrival gap after playback starts.
    const std::array<unsigned, 10> arrivals{0, 4, 8, 12, 52, 56, 60, 64, 68, 72};
    constexpr size_t fragmentSamples = 6400;
    constexpr size_t frameSamples = 512;  // One 32 ms speaker frame per tick.
    PlayoutBuffer bursty;
    size_t received = 0;
    size_t queued = 0;
    size_t played = 0;
    for (unsigned tick = 0; tick < 240; ++tick) {
        if (received < arrivals.size() && tick == arrivals[received]) {
            ++received;
            queued += fragmentSamples;
        }
        const auto output = bursty.next(queued, frameSamples, received == arrivals.size());
        if (tick == 12) assert(output == frameSamples);
        if (tick < 12) assert(output == 0);
        queued -= output;
        played += output;
    }
    assert(bursty.underruns() == 0);
    assert(played == arrivals.size() * fragmentSamples);

    VoiceGate voice;
    assert(!voice.send(false));
    assert(voice.send(true));
    for (unsigned i = 0; i < 18; ++i) assert(voice.send(false));
    assert(!voice.send(false));
    assert(voice.send(true));
    voice.reset();
    assert(!voice.send(false));

    ManualTurn turn;
    assert(!turn.takeResponse(false));
    turn.commit();
    assert(!turn.takeResponse(false));
    turn.acknowledged();
    assert(!turn.takeResponse(true));
    assert(turn.takeResponse(false));
    assert(!turn.takeResponse(false));
    turn.commit();
    turn.reset();
    turn.acknowledged();
    assert(!turn.takeResponse(false));

    History history;
    history.add("discard unfinished", "");
    for (int i = 0; i < 7; ++i) history.add(std::to_string(i), "reply");
    assert(history.exchanges().size() == 6);
    assert(history.exchanges().front().user == "1");
    assert(history.exchanges().back().user == "6");
    std::string utf8;
    for (unsigned i = 0; i < 700; ++i) utf8 += "音";
    history.add(utf8, "reply");
    assert(history.exchanges().back().user.size() == 2046);
    ReplyIds replies;
    assert(!replies.acceptsAudio(""));
    assert(replies.acceptsAudio("old"));
    replies.interrupt("old");
    assert(!replies.acceptsAudio("old"));
    assert(replies.acceptsAudio("new"));
    assert(!replies.takeToolCall(""));
    assert(replies.takeToolCall("call-1"));
    assert(!replies.takeToolCall("call-1"));
    replies.reset();
    assert(replies.takeToolCall("call-1"));
    std::cout << "Voice gesture, retry, playout, turn, history, interruption and tool tests passed\n";
}
