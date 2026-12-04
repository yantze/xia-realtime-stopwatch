#pragma once

#include "audio.hpp"
#include "device.hpp"
#include "logic.hpp"

#include <cJSON.h>
#include <esp_websocket_client.h>
#include <esp_vad.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#include <atomic>
#include <array>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace xia {

class Realtime {
public:
    explicit Realtime(Audio& audio) : audio_(audio) {}
    bool launch(const Config& config);
    Mode mode() const { return mode_.load(); }
    Screen screen() const { return screen_.load(); }
    void handleButton(Gesture input);
    void pauseForSetup() { setup_.store(true); }

private:
    static constexpr size_t uploadSamples = 1600;
    using UploadPacket = std::array<int16_t, uploadSamples>;
    struct CapturedPacket {
        uint32_t queuedAt;
        UploadPacket samples;
    };
    struct IncomingMessage {
        std::string json;
        uint32_t receivedAt;
    };
    struct Turn {
        std::string input;
        std::string output;
        bool complete = false;
    };
    struct ToolCall {
        std::string id;
        std::string name;
        std::optional<std::string> arguments;
    };
    struct Downlink {
        uint32_t lastAt = 0;
        uint32_t maxGap = 0;
        uint32_t maxQueueDelay = 0;
        size_t samples = 0;
        unsigned chunks = 0;
        PlaybackMetrics initial{};
    };

    static void worker(void* context);
    static void socketEvent(void* context, esp_event_base_t, int32_t event, void* data);
    void receive(const esp_websocket_event_data_t& data);
    void run();
    void connect();
    void disconnect();
    void handle(Gesture input);
    void process(cJSON* event, uint32_t receivedAt);
    void configure();
    void restoreHistory();
    void flushPcm(bool final);
    void flushRealtimePcm();
    bool audioSocketWritable(uint32_t now);
    void resetRealtimeUpload();
    bool appendAudio(const int16_t* samples, size_t count, bool allowBusy);
    void interrupt(bool cancelServer);
    void beginThinking();
    void logDownlink(const char* result);
    void finishResponse(cJSON* response);
    void acceptHistory(const std::string& id);
    void updateScreen();
    bool send(cJSON* event, bool allowBusy = false);
    bool send(const char* type);
    bool createResponse();

    Audio& audio_;
    Config config_;
    Network network_;
    History history_;
    ManualTurn manualTurn_;
    ReplyIds replies_;
    VoiceGate voiceGate_;
    vad_handle_t vad_ = nullptr;
    std::deque<CapturedPacket> preRoll_;
    std::deque<CapturedPacket> pendingUpload_;
    std::atomic<Mode> mode_{Mode::Realtime};
    std::atomic<Screen> screen_{Screen::Setup};
    QueueHandle_t gestures_ = nullptr;
    QueueHandle_t messages_ = nullptr;
    esp_websocket_client_handle_t socket_ = nullptr;
    esp_transport_handle_t tls_ = nullptr;
    esp_transport_handle_t websocketTransport_ = nullptr;
    std::atomic_bool socketFailed_{false};
    std::atomic_bool authRejected_{false};
    std::atomic_bool setup_{false};
    std::string dataMessage_;
    bool assembling_ = false;
    bool ready_ = false;
    bool speaking_ = false;
    bool thinking_ = false;
    bool held_ = false;
    size_t sentManualSamples_ = 0;
    uint32_t retryAt_ = 0;
    uint32_t deadline_ = 0;
    uint32_t replyDeadline_ = 0;
    uint32_t connectStartedAt_ = 0;
    uint32_t lastBusyLogAt_ = 0;
    uint32_t networkWaitUntil_ = 0;
    unsigned failures_ = 0;
    unsigned attempts_ = 0;
    Downlink downlink_{};
    std::string inputId_;
    std::string responseId_;
    std::string responseInputId_;
    std::string playbackId_;
    std::unordered_map<std::string, Turn> turns_;
    std::vector<ToolCall> toolCalls_;
};

}  // namespace xia
