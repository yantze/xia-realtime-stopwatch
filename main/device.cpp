#include "device.hpp"

#include <M5Unified.h>
#include <cJSON.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_netif_sntp.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <nvs.h>
#include <nvs_flash.h>

#include <algorithm>
#include <array>
#include <ctime>
#include <cstring>
#include <memory>

namespace xia {
namespace {
constexpr auto tag = "voice-net";
constexpr auto configNamespace = "xia_voice";
constexpr auto configKey = "settings";
constexpr auto maxConfig = 4096;
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

std::string field(cJSON* json, const char* key) {
    const char* text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, key));
    return text ? text : "";
}

Json readSettings(const char* name) {
    nvs_handle_t nvs;
    if (nvs_open(name, NVS_READONLY, &nvs) != ESP_OK) return Json(nullptr, cJSON_Delete);
    size_t length = 0;
    std::array<char, maxConfig> data{};
    const bool ok = nvs_get_str(nvs, configKey, nullptr, &length) == ESP_OK &&
        length > 1 && length <= data.size() &&
        nvs_get_str(nvs, configKey, data.data(), &length) == ESP_OK;
    nvs_close(nvs);
    return Json(ok ? cJSON_Parse(data.data()) : nullptr, cJSON_Delete);
}
}  // namespace

int batteryPercent() { return M5.Power.getBatteryLevel(); }

bool Config::hasWifi() const {
    return !ssid.empty() && ssid.size() <= 32 &&
        (password.empty() || (password.size() >= 8 && password.size() <= 64));
}

bool Config::valid() const {
    return hasWifi() && !workspace.empty() && workspace.size() <= 63 &&
        workspace.front() != '-' && workspace.back() != '-' &&
        std::all_of(workspace.begin(), workspace.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '-';
        }) && apiKey.size() > 8 && apiKey.size() <= 256 &&
        apiKey.compare(0, 3, "sk-") == 0 &&
        std::all_of(apiKey.begin(), apiKey.end(), [](unsigned char c) { return c > 32 && c < 127; });
}

bool initStorage() {
    const auto result = nvs_flash_init();
    if (result == ESP_OK) return true;
    // An existing StopWatch may contain settings and application data. Keep it intact on failure.
    ESP_LOGE(tag, "NVS initialization: %s", esp_err_to_name(result));
    return false;
}

Config loadConfig() {
    Config config;
    if (const auto json = readSettings(configNamespace)) {
        config.ssid = field(json.get(), "ssid");
        config.password = field(json.get(), "password");
        config.workspace = field(json.get(), "workspace");
        config.apiKey = field(json.get(), "key");
    }
    if (!config.hasWifi()) {
        // Retain this board's previous Wi-Fi setup when switching from the StopWatch coloop firmware.
        if (const auto previous = readSettings("xia")) {
            config.ssid = field(previous.get(), "ssid");
            config.password = field(previous.get(), "wifiPassword");
        }
    }
    return config;
}

bool saveConfig(const Config& config) {
    if (!config.valid()) return false;
    Json object(cJSON_CreateObject(), cJSON_Delete);
    if (!object || !cJSON_AddStringToObject(object.get(), "ssid", config.ssid.c_str()) ||
        !cJSON_AddStringToObject(object.get(), "password", config.password.c_str()) ||
        !cJSON_AddStringToObject(object.get(), "workspace", config.workspace.c_str()) ||
        !cJSON_AddStringToObject(object.get(), "key", config.apiKey.c_str())) return false;
    std::unique_ptr<char, decltype(&cJSON_free)> data(cJSON_PrintUnformatted(object.get()), cJSON_free);
    nvs_handle_t nvs;
    if (!data || nvs_open(configNamespace, NVS_READWRITE, &nvs) != ESP_OK) return false;
    const bool saved = nvs_set_str(nvs, configKey, data.get()) == ESP_OK && nvs_commit(nvs) == ESP_OK;
    nvs_close(nvs);
    return saved;
}

bool Network::start(const Config& config) {
    if (esp_netif_init() != ESP_OK || esp_event_loop_create_default() != ESP_OK ||
        !esp_netif_create_default_wifi_sta()) return false;
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&init) != ESP_OK || esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK) return false;

    if (esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
        [](void* context, esp_event_base_t, int32_t, void* info) {
            auto& network = *static_cast<Network*>(context);
            network.ip_.store(false);
            network.connecting_.store(false);
            const auto* event = static_cast<const wifi_event_sta_disconnected_t*>(info);
            ESP_LOGW(tag, "Wi-Fi disconnected (reason %u)", event ? event->reason : 0);
        }, this) != ESP_OK ||
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
        [](void* context, esp_event_base_t, int32_t, void*) {
            auto& network = *static_cast<Network*>(context);
            network.ip_.store(true);
            network.connecting_.store(false);
        }, this) != ESP_OK) return false;

    wifi_config_t station{};
    std::memcpy(station.sta.ssid, config.ssid.data(), config.ssid.size());
    std::memcpy(station.sta.password, config.password.data(), config.password.size());
    station.sta.threshold.authmode = config.password.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    station.sta.pmf_cfg.capable = true;

    esp_sntp_config_t time = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
    time.start = false;
    if (esp_netif_sntp_init(&time) != ESP_OK ||
        esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
        esp_wifi_set_config(WIFI_IF_STA, &station) != ESP_OK ||
        esp_wifi_start() != ESP_OK || esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK) return false;
    started_ = true;
    return true;
}

void Network::update() {
    if (!started_) return;
    if (hasIp()) {
        failures_ = 0;
        if (!ntpStarted_) {
            ntpStarted_ = esp_netif_sntp_start() == ESP_OK;
            ESP_LOGI(tag, "Wi-Fi acquired an IP address (RSSI %d dBm)", rssi());
        }
        return;
    }
    const auto now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    if (static_cast<int32_t>(now - retryAt_) < 0) return;
    if (connecting_.exchange(true)) {
        // Recover if association succeeded without ever receiving a DHCP lease.
        esp_wifi_disconnect();
        retryAt_ = now + 1000;
        return;
    }
    if (esp_wifi_connect() != ESP_OK) connecting_.store(false);
    retryAt_ = now + (connecting_.load() ? 15000u : std::min(1000u << std::min(failures_, 4u), 15000u));
    ++failures_;
}

void Network::retry() {
    if (!started_) return;
    ip_.store(false);
    connecting_.store(false);
    esp_wifi_disconnect();
    failures_ = 0;
    retryAt_ = static_cast<uint32_t>(esp_timer_get_time() / 1000) + 350;
}

int Network::rssi() const {
    wifi_ap_record_t accessPoint{};
    return esp_wifi_sta_get_ap_info(&accessPoint) == ESP_OK ? accessPoint.rssi : 0;
}

bool Network::ready() const {
    return hasIp() && std::time(nullptr) >= 1704067200;
}

}  // namespace xia
