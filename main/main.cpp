#include "audio.hpp"
#include "device.hpp"
#include "logic.hpp"
#include "realtime.hpp"

#include <M5Unified.h>
#include <cJSON.h>
#include <driver/usb_serial_jtag.h>
#include <driver/usb_serial_jtag_vfs.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <array>
#include <cstdio>
#include <memory>
#include <string>

namespace {
using namespace xia;

struct Visual {
    Screen state;
    const char* title;
    const char* machineName;
    uint8_t red;
    uint8_t green;
    uint8_t blue;
};

constexpr Visual visuals[] = {
    {Screen::Setup, "等待配网", "setup", 133, 173, 255},
    {Screen::Connecting, "连接中", "connecting", 133, 173, 255},
    {Screen::Recording, "录音中", "recording", 248, 101, 113},
    {Screen::Thinking, "处理中", "thinking", 252, 191, 92},
    {Screen::Playing, "播放中", "playing", 101, 219, 179},
    {Screen::Paused, "已暂停", "paused", 133, 173, 255},
    {Screen::NetworkError, "网络异常", "network_error", 252, 191, 92},
    {Screen::AuthError, "鉴权失败", "auth_error", 248, 101, 113},
    {Screen::AudioError, "音频异常", "audio_error", 248, 101, 113},
};

const Visual& visual(Screen state) {
    for (const auto& item : visuals) if (item.state == state) return item;
    return visuals[0];
}

uint32_t nowMs() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

void show(Screen state, Mode mode) {
    auto& display = M5.Display;
    const auto& selected = visual(state);
    const auto background = display.color888(7, 15, 22);
    const auto foreground = display.color888(233, 241, 246);
    const auto accent = display.color888(selected.red, selected.green, selected.blue);
    const int x = display.width() / 2;
    const int y = display.height() / 2;

    display.startWrite();
    display.fillScreen(background);
    display.setTextDatum(m5gfx::textdatum_t::middle_center);
    display.setFont(&m5gfx::fonts::efontCN_24);
    display.setTextSize(1);
    display.setTextColor(foreground, background);
    display.drawString(mode == Mode::Realtime ? "实时对话" : "按住说话", x, y - 133);
    display.fillCircle(x, y - 75, 9, accent);
    display.setTextSize(2);
    display.setTextColor(accent, background);
    display.drawString(selected.title, x, y - 5);
    display.setTextSize(1);
    display.setTextColor(foreground, background);
    if (state == Screen::Setup) {
        display.drawString("用 USB 配置网络", x, y + 92);
    } else if (state == Screen::NetworkError) {
        display.drawString("点按 A 重试", x, y + 85);
        display.drawString("长按 B 重新配网", x, y + 118);
    } else if (state == Screen::AuthError) {
        display.drawString("长按 B 可重新配网", x, y + 92);
    } else if (mode == Mode::Realtime) {
        display.drawString("双击 A 暂停录音", x, y + 92);
    } else {
        display.drawString("长按 A 录音", x, y + 88);
        display.drawString("双击 A 恢复实时", x, y + 121);
    }
    display.endWrite();
}

bool startUsb() {
    usb_serial_jtag_driver_config_t config{};
    config.rx_buffer_size = 4096;
    config.tx_buffer_size = 4096;
    if (usb_serial_jtag_driver_install(&config) != ESP_OK) return false;
    usb_serial_jtag_vfs_use_driver();
    return true;
}

std::string jsonString(cJSON* root, const char* name) {
    const char* value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, name));
    return value ? value : "";
}

class UsbCommands {
public:
    void poll(Audio& audio, const Config& current, bool canProvision, bool audioReady,
              Screen screen, Mode mode) {
        const auto metrics = audio.takeDiagnostic();
        if (metrics.blocks) {
            std::printf("XIA_AUDIO blocks=%lu reference=%lu raw=%llu clean=%llu played=%llu\n",
                static_cast<unsigned long>(metrics.blocks), static_cast<unsigned long>(metrics.referenceBlocks),
                static_cast<unsigned long long>(metrics.rawPower), static_cast<unsigned long long>(metrics.cleanPower),
                static_cast<unsigned long long>(metrics.referencePower));
            std::fflush(stdout);
        }
        std::array<char, 256> bytes{};
        const int count = usb_serial_jtag_read_bytes(bytes.data(), bytes.size(), 0);
        for (int i = 0; i < count; ++i) {
            const char byte = bytes[i];
            if (byte == '\n') {
                if (!discarding_) command(audio, current, canProvision, audioReady, screen, mode);
                discarding_ = false;
                line_.clear();
            } else if (byte != '\r' && !discarding_) {
                if (line_.size() == 2048) {
                    discarding_ = true;
                    line_.clear();
                } else {
                    line_ += byte;
                }
            }
        }
    }

private:
    void command(Audio& audio, const Config& current, bool canProvision, bool audioReady,
                 Screen screen, Mode mode) {
        if (line_ == "xia-status") {
            std::printf("XIA_STATUS wifi=%s configured=%s audio=%s state=%s mode=%s reset_reason=%d\n",
                current.hasWifi() ? "stored" : "missing", current.valid() ? "yes" : "no",
                audioReady && !audio.failed() ? "ready" : "error", visual(screen).machineName,
                mode == Mode::Realtime ? "realtime" : "push-to-talk", static_cast<int>(esp_reset_reason()));
        } else if (line_ == "xia-audio-test") {
            std::puts(audio.runDiagnostic() ? "XIA_AUDIO started" : "XIA_AUDIO busy or unavailable");
        } else if (line_.compare(0, 11, "xia-config ") == 0) {
            if (!canProvision) {
                std::puts("XIA_CONFIG locked");
            } else {
                std::unique_ptr<cJSON, decltype(&cJSON_Delete)> message(cJSON_Parse(line_.c_str() + 11), cJSON_Delete);
                Config candidate = current;
                if (cJSON_IsObject(message.get())) {
                    if (cJSON_HasObjectItem(message.get(), "ssid")) {
                        candidate.ssid = jsonString(message.get(), "ssid");
                        candidate.password = jsonString(message.get(), "password");
                    }
                    candidate.workspace = jsonString(message.get(), "workspace");
                    candidate.apiKey = jsonString(message.get(), "key");
                }
                if (cJSON_IsObject(message.get()) && saveConfig(candidate)) {
                    std::puts("XIA_CONFIG saved");
                    std::fflush(stdout);
                    vTaskDelay(pdMS_TO_TICKS(300));
                    esp_restart();
                }
                std::puts("XIA_CONFIG invalid or storage unavailable");
            }
        }
        std::fflush(stdout);
    }

    std::string line_;
    bool discarding_ = false;
};
}  // namespace

extern "C" void app_main() {
    auto board = M5.config();
    board.internal_mic = false;
    board.internal_spk = false;
    M5.begin(board);
    M5.Display.setBrightness(105);

    const bool storageReady = initStorage();
    const bool usb = startUsb();
    const Config config = storageReady ? loadConfig() : Config{};
    static Audio audio;
    static Realtime realtime(audio);
    const bool audioReady = M5.getBoard() == m5::board_t::board_M5StopWatch && audio.start();
    const bool started = audioReady && config.valid() && realtime.launch(config);
    Screen last = Screen::AuthError;
    Mode lastMode = Mode::PushToTalk;
    ButtonA button;
    UsbCommands commands;
    bool setupRequested = false;

    for (;;) {
        M5.update();
        const auto mode = realtime.mode();
        if (started && !setupRequested) {
            realtime.handleButton(button.update(M5.BtnA.isPressed(), nowMs(), mode,
                realtime.screen() == Screen::NetworkError));
        }
        if (!setupRequested && M5.BtnB.pressedFor(3000)) {
            setupRequested = true;
            realtime.pauseForSetup();
        }
        Screen screen = !audioReady || audio.failed() ? Screen::AudioError :
            (setupRequested || !config.valid() ? Screen::Setup : started ? realtime.screen() : Screen::NetworkError);
        if (screen != last || mode != lastMode) {
            show(screen, mode);
            ESP_LOGI("voice-ui", "%s", visual(screen).machineName);
            last = screen;
            lastMode = mode;
        }
        if (usb) commands.poll(audio, config, storageReady && (!config.valid() || setupRequested),
                               audioReady, screen, mode);
        vTaskDelay(pdMS_TO_TICKS(10) + 1);
    }
}
