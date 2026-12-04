#include "realtime.hpp"

#include <esp_crt_bundle.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/task.h>
#include <mbedtls/base64.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>

namespace xia {
namespace {
constexpr auto tag = "voice-session";
constexpr auto model = "qwen-audio-3.1-realtime-flash";
constexpr auto readyTimeoutMs = 16000u;
constexpr auto replyIdleTimeoutMs = 15000u;
constexpr auto maxUploadAgeMs = 1200u;
constexpr auto maxEvent = 128u * 1024u;
constexpr auto minimumManualSamples = 1600u;
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

uint32_t millis() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }
bool reached(uint32_t now, uint32_t time) { return static_cast<int32_t>(now - time) >= 0; }

cJSON* value(const cJSON* object, const char* key) { return cJSON_GetObjectItemCaseSensitive(object, key); }

std::string field(const cJSON* object, const char* key) {
    const char* text = cJSON_GetStringValue(value(object, key));
    return text ? text : "";
}

cJSON* eventOf(const char* name) {
    auto* event = cJSON_CreateObject();
    if (event) cJSON_AddStringToObject(event, "type", name);
    return event;
}

void addModalities(cJSON* obj) {
    auto* list = cJSON_AddArrayToObject(obj, "modalities");
    cJSON_AddItemToArray(list, cJSON_CreateString("audio"));
    cJSON_AddItemToArray(list, cJSON_CreateString("text"));
}

std::string answerFrom(const cJSON* response) {
    std::string answer;
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, value(response, "output")) {
        if (field(item, "type") != "message") continue;
        cJSON* part = nullptr;
        cJSON_ArrayForEach(part, value(item, "content")) {
            std::string text = field(part, "transcript");
            if (text.empty()) text = field(part, "text");
            if (text.empty()) continue;
            if (!answer.empty()) answer += ' ';
            answer += text;
        }
    }
    return answer;
}

std::string toolResult(const std::string& name, const std::string& args) {
    if (name != "get_user_info") return R"({"error":"unknown_tool"})";
    if (!args.empty()) {
        Json json(cJSON_Parse(args.c_str()), cJSON_Delete);
        if (!cJSON_IsObject(json.get()) || json->child) return R"({"error":"invalid_arguments"})";
    }
    return R"({"name":"小林","city":"台北"})";
}

cJSON* historyEvent(const char* role, const char* kind, const std::string& text) {
    auto* event = eventOf("conversation.item.create");
    auto* item = cJSON_AddObjectToObject(event, "item");
    cJSON_AddStringToObject(item, "type", "message");
    cJSON_AddStringToObject(item, "role", role);
    auto* content = cJSON_CreateObject();
    cJSON_AddStringToObject(content, "type", kind);
    cJSON_AddStringToObject(content, "text", text.c_str());
    cJSON_AddItemToArray(cJSON_AddArrayToObject(item, "content"), content);
    return event;
}
}  // namespace

bool Realtime::launch(const Config& config) {
    config_ = config;
    gestures_ = xQueueCreate(12, sizeof(Gesture));
    messages_ = xQueueCreate(48, sizeof(std::string*));
    return gestures_ && messages_ &&
        xTaskCreatePinnedToCore(worker, "voice-session", 16384, this, 5, nullptr, 0) == pdPASS;
}

void Realtime::handleButton(Gesture gesture) {
    if (gestures_ && gesture != Gesture::None) xQueueSend(gestures_, &gesture, 0);
}

void Realtime::worker(void* context) {
    static_cast<Realtime*>(context)->run();
    vTaskDelete(nullptr);
}

void Realtime::run() {
    vad_ = vad_create(VAD_MODE_1);
    if (!vad_) {
        ESP_LOGW(tag, "Voice detection unavailable; uploading microphone continuously");
    }
    if (!network_.start(config_)) {
        if (vad_) vad_destroy(vad_);
        screen_.store(Screen::NetworkError);
        return;
    }
    networkWaitUntil_ = millis() + 15000;
    for (;;) {
        if (setup_.load()) {
            disconnect();
            if (vad_) vad_destroy(vad_);
            return;
        }
        network_.update();
        Gesture gesture;
        while (xQueueReceive(gestures_, &gesture, 0) == pdTRUE) handle(gesture);

        const auto now = millis();
        if (ready_ && thinking_ && !held_ && !audio_.playing() && reached(now, replyDeadline_)) {
            ESP_LOGW(tag, "No progress on model reply for %lu ms", static_cast<unsigned long>(replyIdleTimeoutMs));
            socketFailed_.store(true);
        }
        if (socket_ && (socketFailed_.load() || !network_.hasIp() ||
            (!ready_ && reached(now, deadline_)))) {
            ESP_LOGW(tag, "Model session disconnected (ready=%d, wifi=%d, RSSI=%d dBm)",
                ready_, network_.hasIp(), network_.rssi());
            disconnect();
            retryAt_ = millis() + std::min(1000u << std::min(failures_, 4u), 15000u);
            ++failures_;
        }
        if (!socket_ && network_.ready() && !authRejected_.load() && reached(now, retryAt_)) connect();

        for (unsigned i = 0; i < 8; ++i) {
            std::string* message = nullptr;
            if (xQueueReceive(messages_, &message, 0) != pdTRUE) break;
            std::unique_ptr<std::string> data(message);
            Json json(cJSON_ParseWithLength(data->c_str(), data->size() + 1), cJSON_Delete);
            if (cJSON_IsObject(json.get())) process(json.get());
        }

        if (ready_ && !socketFailed_.load()) {
            if (audio_.takeCaptureOverflow()) {
                ESP_LOGW(tag, "Microphone upload fell behind");
                if (mode() == Mode::Realtime) {
                    resetRealtimeUpload();
                } else {
                    socketFailed_.store(true);
                }
            }
            if (mode() == Mode::Realtime) {
                flushRealtimePcm();
            } else if (held_ && !socketFailed_.load()) {
                flushPcm(false);
            }
            if (manualTurn_.takeResponse(!responseId_.empty())) createResponse();
        }
        updateScreen();
        vTaskDelay(pdMS_TO_TICKS(10) + 1);
    }
}

void Realtime::connect() {
    const std::string uri = "wss://" + config_.workspace + ".cn-beijing.maas.aliyuncs.com/api-ws/v1/realtime?model=" + model;
    const std::string headers = "Authorization: Bearer " + config_.apiKey + "\r\n";
    esp_websocket_client_config_t settings{};
    settings.uri = uri.c_str();
    settings.headers = headers.c_str();
    settings.crt_bundle_attach = esp_crt_bundle_attach;
    settings.disable_auto_reconnect = true;
    settings.network_timeout_ms = 6000;
    settings.ping_interval_sec = 5;
    settings.pingpong_timeout_sec = 12;
    settings.task_stack = 8192;
    settings.buffer_size = 8192;
    socketFailed_.store(false);
    connectStartedAt_ = millis();
    ++attempts_;
    socket_ = esp_websocket_client_init(&settings);
    if (socket_ &&
        esp_websocket_register_events(socket_, WEBSOCKET_EVENT_ANY, socketEvent, this) == ESP_OK &&
        esp_websocket_client_start(socket_) == ESP_OK) {
        deadline_ = millis() + readyTimeoutMs;
        ESP_LOGI(tag, "Connecting to Model Studio (attempt %u, RSSI %d dBm)", attempts_, network_.rssi());
        return;
    }
    disconnect();
    retryAt_ = millis() + 2000;
}

void Realtime::disconnect() {
    logDownlink("closed");
    audio_.capture(false);
    resetRealtimeUpload();
    audio_.stopPlayback();
    if (socket_) {
        esp_websocket_client_stop(socket_);
        esp_websocket_client_destroy(socket_);
        socket_ = nullptr;
    }
    std::string* message;
    while (xQueueReceive(messages_, &message, 0) == pdTRUE) delete message;
    dataMessage_.clear();
    assembling_ = false;
    ready_ = speaking_ = thinking_ = held_ = false;
    manualTurn_.reset();
    sentManualSamples_ = 0;
    inputId_.clear();
    responseId_.clear();
    responseInputId_.clear();
    playbackId_.clear();
    turns_.clear();
    replies_.reset();
    toolResults_.clear();
}

void Realtime::socketEvent(void* context, esp_event_base_t, int32_t event, void* data) {
    auto& self = *static_cast<Realtime*>(context);
    auto* info = static_cast<esp_websocket_event_data_t*>(data);
    if (event == WEBSOCKET_EVENT_DATA && info) {
        self.receive(*info);
    } else if (event == WEBSOCKET_EVENT_CONNECTED) {
        ESP_LOGI(tag, "WebSocket connected in %lu ms", static_cast<unsigned long>(millis() - self.connectStartedAt_));
    } else if (event == WEBSOCKET_EVENT_ERROR) {
        const int code = info ? info->error_handle.esp_ws_handshake_status_code : 0;
        ESP_LOGW(tag, "WebSocket error (handshake HTTP %d)", code);
        if (code == 401 || code == 403) self.authRejected_.store(true);
        self.socketFailed_.store(true);
    } else if (event == WEBSOCKET_EVENT_DISCONNECTED || event == WEBSOCKET_EVENT_CLOSED || event == WEBSOCKET_EVENT_FINISH) {
        if (event == WEBSOCKET_EVENT_CLOSED && info && info->close_status_code) {
            ESP_LOGW(tag, "WebSocket closed (%d)", info->close_status_code);
        }
        self.socketFailed_.store(true);
    }
}

void Realtime::receive(const esp_websocket_event_data_t& data) {
    constexpr int text = 1;
    constexpr int continuation = 0;
    if (data.op_code != text && data.op_code != continuation) return;
    if (data.op_code == text && data.payload_offset == 0) {
        dataMessage_.clear();
        assembling_ = true;
    }
    if (!assembling_) return;
    if (data.data_len < 0 || dataMessage_.size() + data.data_len > maxEvent) {
        socketFailed_.store(true);
        return;
    }
    if (data.data_len) dataMessage_.append(data.data_ptr, data.data_len);
    if (!data.fin || data.payload_offset + data.data_len < data.payload_len) return;
    auto* message = new std::string(std::move(dataMessage_));
    assembling_ = false;
    if (xQueueSend(messages_, &message, 0) != pdTRUE) {
        delete message;
        socketFailed_.store(true);
    }
}

bool Realtime::send(cJSON* object, bool allowBusy) {
    Json event(object, cJSON_Delete);
    std::unique_ptr<char, decltype(&cJSON_free)> wire(cJSON_PrintUnformatted(event.get()), cJSON_free);
    if (!wire || !socket_) return false;
    const auto length = std::strlen(wire.get());
    const TickType_t timeout = pdMS_TO_TICKS(allowBusy ? 600 : 1200);
    const int written = esp_websocket_client_send_text(socket_, wire.get(), length, timeout);
    if (written == static_cast<int>(length)) return true;
    // A busy client lock returns -1 without reporting a transport error.
    // Keep the same audio packet queued while the receive task completes its read.
    if (allowBusy && written == -1 && !socketFailed_.load() && esp_websocket_client_is_connected(socket_)) {
        const auto now = millis();
        if (now - lastBusyLogAt_ >= 1000) {
            ESP_LOGW(tag, "Microphone upload waiting for WebSocket (queued_ms=%u)",
                static_cast<unsigned>(pendingUpload_.size() * uploadSamples / 16));
            lastBusyLogAt_ = now;
        }
        return false;
    }
    ESP_LOGW(tag, "Could not send a model event");
    socketFailed_.store(true);
    return false;
}

bool Realtime::send(const char* type) { return send(eventOf(type)); }

bool Realtime::createResponse() {
    auto* event = eventOf("response.create");
    addModalities(cJSON_AddObjectToObject(event, "response"));
    if (!send(event)) return false;
    beginThinking();
    return true;
}

void Realtime::configure() {
    auto* event = eventOf("session.update");
    auto* session = cJSON_AddObjectToObject(event, "session");
    addModalities(session);
    cJSON_AddStringToObject(session, "voice", "longanqian_v3.1");
    cJSON_AddStringToObject(session, "input_audio_format", "pcm");
    cJSON_AddStringToObject(session, "output_audio_format", "pcm");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(session, "input_audio_transcription"), "language", "zh");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(session, "output_audio"), "language", "zh");
    cJSON_AddStringToObject(session, "instructions",
        "你是实时语音助手。用简洁中文回答。查询姓名、城市或用户资料时，"
        "必须调用 get_user_info，并完整回答用户要求的字段。");
    if (mode() == Mode::Realtime) {
        cJSON_AddStringToObject(cJSON_AddObjectToObject(session, "turn_detection"), "type", "smart_turn_v2");
    } else {
        cJSON_AddNullToObject(session, "turn_detection");
    }
    auto* tool = cJSON_CreateObject();
    cJSON_AddStringToObject(tool, "type", "function");
    auto* function = cJSON_AddObjectToObject(tool, "function");
    cJSON_AddStringToObject(function, "name", "get_user_info");
    cJSON_AddStringToObject(function, "description", "读取当前用户本地资料，包括姓名和城市。");
    cJSON_AddItemToArray(cJSON_AddArrayToObject(session, "tools"), tool);
    send(event);
}

void Realtime::restoreHistory() {
    for (const auto& entry : history_.exchanges()) {
        if (!send(historyEvent("user", "input_text", entry.user)) ||
            !send(historyEvent("assistant", "output_text", entry.assistant))) return;
    }
    ready_ = true;
    failures_ = 0;
    audio_.clearCapture();
    audio_.capture(mode() == Mode::Realtime);
    ESP_LOGI(tag, "Session ready (%s, %u prior turns)",
        mode() == Mode::Realtime ? "realtime" : "push-to-talk", static_cast<unsigned>(history_.exchanges().size()));
}

void Realtime::handle(Gesture input) {
    if (input == Gesture::Retry && !ready_ && !authRejected_.load() && screen() == Screen::NetworkError) {
        ESP_LOGI(tag, "A button requested Wi-Fi and WebSocket retry");
        screen_.store(Screen::Connecting);
        disconnect();
        network_.retry();
        failures_ = 0;
        retryAt_ = millis();
        networkWaitUntil_ = retryAt_ + readyTimeoutMs;
        return;
    }
    if (input == Gesture::Toggle) {
        mode_.store(mode() == Mode::Realtime ? Mode::PushToTalk : Mode::Realtime);
        disconnect();
        retryAt_ = millis();
        return;
    }
    if (!ready_ || mode() != Mode::PushToTalk) return;
    if (input == Gesture::StartRecording && !manualTurn_.pending()) {
        interrupt(true);
        audio_.clearCapture();
        sentManualSamples_ = 0;
        held_ = true;
        audio_.capture(true);
    } else if (input == Gesture::StopRecording && held_) {
        held_ = false;
        audio_.capture(false);
        flushPcm(true);
        if (sentManualSamples_ >= minimumManualSamples) {
            if (send("input_audio_buffer.commit")) {
                manualTurn_.commit();
                beginThinking();
            }
        } else {
            send("input_audio_buffer.clear");
        }
    }
}

void Realtime::flushPcm(bool final) {
    UploadPacket samples{};
    while (final || audio_.captured() >= samples.size()) {
        const size_t count = audio_.read(samples.data(), samples.size());
        if (!count) return;
        if (!appendAudio(samples.data(), count, false)) return;
        sentManualSamples_ += count;
        if (!final) return;
    }
}

void Realtime::resetRealtimeUpload() {
    audio_.clearCapture();
    voiceGate_.reset();
    if (vad_) vad_reset_trigger(vad_);
    preRoll_.clear();
    pendingUpload_.clear();
}

void Realtime::flushRealtimePcm() {
    const auto now = millis();
    for (unsigned i = 0; i < 4 && audio_.captured() >= uploadSamples; ++i) {
        // Older packets get earlier timestamps when catching up on the capture ring.
        CapturedPacket packet{now - static_cast<uint32_t>(audio_.captured() / 16), {}};
        auto& samples = packet.samples;
        const size_t count = audio_.read(samples.data(), samples.size());
        if (count != samples.size()) return;
        constexpr unsigned sliceMs = 20;
        constexpr size_t sliceSamples = 16000 * sliceMs / 1000;
        bool speech = !vad_;
        for (size_t offset = 0; vad_ && offset < samples.size(); offset += sliceSamples) {
            speech |= vad_process(vad_, samples.data() + offset, 16000, sliceMs) == VAD_SPEECH;
        }
        if (voiceGate_.send(speech)) {
            while (!preRoll_.empty()) {
                pendingUpload_.push_back(std::move(preRoll_.front()));
                preRoll_.pop_front();
            }
            pendingUpload_.push_back(std::move(packet));
        } else {
            if (preRoll_.size() == 3) preRoll_.pop_front();
            preRoll_.push_back(std::move(packet));
        }
    }
    unsigned expired = 0;
    while (!pendingUpload_.empty() && now - pendingUpload_.front().queuedAt >= maxUploadAgeMs) {
        pendingUpload_.pop_front();
        ++expired;
    }
    if (expired) ESP_LOGW(tag, "Dropped %u ms of stale microphone audio; keeping model session open", expired * 100);
    if (!pendingUpload_.empty()) {
        const auto& samples = pendingUpload_.front().samples;
        if (appendAudio(samples.data(), samples.size(), true)) pendingUpload_.pop_front();
    }
}

bool Realtime::appendAudio(const int16_t* samples, size_t count, bool allowBusy) {
    std::array<unsigned char, uploadSamples * sizeof(int16_t) * 4 / 3 + 8> b64{};
    size_t encoded = 0;
    if (mbedtls_base64_encode(b64.data(), b64.size(), &encoded,
          reinterpret_cast<const unsigned char*>(samples), count * sizeof(int16_t)) != 0) {
        socketFailed_.store(true);
        return false;
    }
    auto* event = eventOf("input_audio_buffer.append");
    cJSON_AddStringToObject(event, "audio", reinterpret_cast<const char*>(b64.data()));
    return send(event, allowBusy);
}

void Realtime::interrupt(bool cancelServer) {
    replies_.interrupt(responseId_.empty() ? playbackId_ : responseId_);
    if (audio_.playing()) audio_.stopPlayback();
    logDownlink("interrupted");
    if (cancelServer && !responseId_.empty()) send("response.cancel");
    if (!cancelServer || responseId_.empty()) thinking_ = false;
}

void Realtime::beginThinking() {
    thinking_ = true;
    replyDeadline_ = millis() + replyIdleTimeoutMs;
}

void Realtime::logDownlink(const char* result) {
    if (!downlink_.chunks) return;
    const auto metrics = audio_.playbackMetrics();
    ESP_LOGI(tag, "Reply audio %s (chunks=%u, audio_ms=%u, max_gap_ms=%lu, queued_ms=%u, "
                  "underruns=%u, I2S_rx_timeouts=%u, I2S_tx_timeouts=%u)",
        result, downlink_.chunks, static_cast<unsigned>(downlink_.samples / 24),
        static_cast<unsigned long>(downlink_.maxGap), static_cast<unsigned>(audio_.bufferedPlayback() / 16),
        metrics.underruns - downlink_.initial.underruns, metrics.readTimeouts - downlink_.initial.readTimeouts,
        metrics.writeTimeouts - downlink_.initial.writeTimeouts);
    downlink_ = {};
}

void Realtime::process(cJSON* event) {
    const auto type = field(event, "type");
    if (type == "session.created") {
        configure();
    } else if (type == "session.updated") {
        if (!ready_) restoreHistory();
    } else if (type == "error") {
        const cJSON* error = value(event, "error");
        const auto kind = field(error, "type");
        ESP_LOGW(tag, "Model returned a session error");
        if (!ready_ || manualTurn_.pending() || kind == "server_error") socketFailed_.store(true);
    } else if (!ready_) {
        return;
    } else if (type == "input_audio_buffer.speech_started" && mode() == Mode::Realtime) {
        speaking_ = true;
        ESP_LOGI(tag, "Model detected speech (reply active=%d)", thinking_ || audio_.playing());
        interrupt(false);
    } else if (type == "input_audio_buffer.speech_stopped") {
        speaking_ = false;
        if (field(event, "reason") != "turn_invalid") {
            if (mode() == Mode::Realtime) {
                ESP_LOGI(tag, "Model ended speech turn; cleared %u ms of pending microphone audio",
                    static_cast<unsigned>(pendingUpload_.size() * uploadSamples / 16));
                resetRealtimeUpload();
            }
            beginThinking();
        }
    } else if (type == "input_audio_buffer.committed") {
        inputId_ = field(event, "item_id");
        if (mode() == Mode::PushToTalk) manualTurn_.acknowledged();
    } else if (type == "conversation.item.input_audio_transcription.completed") {
        const auto id = field(event, "item_id");
        if (!id.empty()) {
            if (turns_.size() > 16) {
                for (auto i = turns_.begin(); i != turns_.end();) {
                    if (i->first != inputId_ && i->first != responseInputId_) i = turns_.erase(i);
                    else ++i;
                }
            }
            turns_[id].input = field(event, "transcript");
            acceptHistory(id);
        }
    } else if (type == "response.created") {
        responseId_ = field(value(event, "response"), "id");
        responseInputId_ = inputId_;
        beginThinking();
        toolResults_.clear();
    } else if (type == "response.audio.delta") {
        const auto id = field(event, "response_id");
        const auto b64 = field(event, "delta");
        if (id != responseId_ || !replies_.acceptsAudio(id) || held_ || b64.empty()) return;
        std::vector<int16_t> pcm((b64.size() + 1) / 2);
        size_t bytes = 0;
        if (mbedtls_base64_decode(reinterpret_cast<unsigned char*>(pcm.data()), pcm.size() * 2,
              &bytes, reinterpret_cast<const unsigned char*>(b64.data()), b64.size()) != 0 || bytes % 2 ||
            !audio_.enqueue24k(pcm.data(), bytes / 2)) {
            socketFailed_.store(true);
        } else {
            const auto now = millis();
            if (downlink_.chunks) {
                downlink_.maxGap = std::max(downlink_.maxGap, now - downlink_.lastAt);
            } else {
                downlink_.initial = audio_.playbackMetrics();
                ESP_LOGI(tag, "First model audio arrived");
            }
            ++downlink_.chunks;
            downlink_.samples += bytes / 2;
            downlink_.lastAt = now;
            replyDeadline_ = now + replyIdleTimeoutMs;
            playbackId_ = id;
        }
    } else if (type == "response.audio.done") {
        if (field(event, "response_id") == playbackId_) audio_.finishPlayback();
    } else if (type == "response.audio_transcript.done") {
        if (!responseInputId_.empty() && field(event, "response_id") == responseId_ && replies_.acceptsAudio(responseId_)) {
            auto& text = turns_[responseInputId_].output;
            if (!text.empty()) text += ' ';
            text += field(event, "transcript");
        }
    } else if (type == "response.function_call_arguments.done") {
        const auto id = field(event, "response_id");
        const auto call = field(event, "call_id");
        const auto name = field(event, "name");
        if (id == responseId_ && replies_.acceptsAudio(id) && replies_.takeToolCall(call)) {
            toolResults_.emplace_back(call, toolResult(name, field(event, "arguments")));
            ESP_LOGI(tag, "Local tool completed (%s)", name == "get_user_info" ? "get_user_info" : "unknown");
        }
    } else if (type == "response.done") {
        finishResponse(value(event, "response"));
    }
}

void Realtime::finishResponse(cJSON* response) {
    const auto id = field(response, "id");
    if (id.empty() || id != responseId_) return;
    const bool completed = field(response, "status") == "completed" && replies_.acceptsAudio(id);
    if (id == playbackId_) {
        audio_.finishPlayback();
        logDownlink(completed ? "completed" : "cancelled");
    }
    if (completed && !toolResults_.empty()) {
        for (const auto& result : toolResults_) {
            auto* event = eventOf("conversation.item.create");
            auto* item = cJSON_AddObjectToObject(event, "item");
            cJSON_AddStringToObject(item, "type", "function_call_output");
            cJSON_AddStringToObject(item, "call_id", result.first.c_str());
            cJSON_AddStringToObject(item, "output", result.second.c_str());
            if (!send(event)) return;
        }
        responseId_.clear();
        toolResults_.clear();
        createResponse();
        return;
    }
    if (completed && !responseInputId_.empty()) {
        auto& turn = turns_[responseInputId_];
        auto answer = answerFrom(response);
        if (!answer.empty()) turn.output = std::move(answer);
        turn.complete = true;
        acceptHistory(responseInputId_);
    }
    responseId_.clear();
    responseInputId_.clear();
    toolResults_.clear();
    thinking_ = manualTurn_.pending();
}

void Realtime::acceptHistory(const std::string& id) {
    auto turn = turns_.find(id);
    if (turn == turns_.end() || !turn->second.complete || turn->second.input.empty() || turn->second.output.empty()) return;
    history_.add(std::move(turn->second.input), std::move(turn->second.output));
    turns_.erase(turn);
}

void Realtime::updateScreen() {
    if (audio_.failed()) screen_.store(Screen::AudioError);
    else if (authRejected_.load()) screen_.store(Screen::AuthError);
    else if (!ready_) screen_.store(failures_ || (!network_.ready() && reached(millis(), networkWaitUntil_))
        ? Screen::NetworkError : Screen::Connecting);
    else if (held_ || speaking_) screen_.store(Screen::Recording);
    else if (audio_.playing()) screen_.store(Screen::Playing);
    else if (thinking_) screen_.store(Screen::Thinking);
    else screen_.store(mode() == Mode::Realtime ? Screen::Recording : Screen::Paused);
}

}  // namespace xia
