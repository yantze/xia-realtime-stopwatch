#pragma once

#include <atomic>
#include <string>

namespace xia {

struct Config {
    std::string ssid;
    std::string password;
    std::string workspace;
    std::string apiKey;

    bool hasWifi() const;
    bool valid() const;
};

bool initStorage();
Config loadConfig();
bool saveConfig(const Config& config);
int batteryPercent();

class Network {
public:
    bool start(const Config& config);
    void update();
    void retry();
    bool ready() const;
    bool hasIp() const { return ip_.load(); }
    int rssi() const;

private:
    bool started_ = false;
    bool ntpStarted_ = false;
    std::atomic_bool ip_{false};
    std::atomic_bool connecting_{false};
    uint32_t retryAt_ = 0;
    unsigned failures_ = 0;
};

}  // namespace xia
