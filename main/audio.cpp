#include "audio.hpp"
#include "logic.hpp"

#include <M5Unified.h>
#include <utility/M5IOE1_Class.hpp>
#include <audio_codec_ctrl_if.h>
#include <driver/i2s_std.h>
#include <esp_ae_rate_cvt.h>
#include <esp_aec.h>
#include <esp_codec_dev.h>
#include <esp_codec_dev_defaults.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace xia {
namespace {
constexpr auto tag = "voice-audio";
constexpr int clockRate = 16000;
constexpr size_t dmaFrames = 256;
constexpr size_t dmaDescriptors = 4;
constexpr auto dmaTailMs = dmaFrames * dmaDescriptors * 1000 / clockRate;
constexpr uint8_t codecAddress = 0x18;
constexpr uint32_t i2cFrequency = 100000;

uint32_t millis() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

const audio_codec_ctrl_if_t* sharedCodecBus() {
    static const audio_codec_ctrl_if_t bus = [] {
        audio_codec_ctrl_if_t io{};
        io.is_open = [](const audio_codec_ctrl_if_t*) { return true; };
        io.get_info = [](const audio_codec_ctrl_if_t*, audio_codec_ctrl_info_t* info) {
            info->type = AUDIO_CODEC_CTRL_I2C;
            info->i2c.addr = codecAddress << 1;
            info->i2c.port = 1;
            return ESP_CODEC_DEV_OK;
        };
        io.read_reg = [](const audio_codec_ctrl_if_t*, int reg, int regBytes, void* bytes, int length) {
            return regBytes == 1 && length > 0 &&
                M5.In_I2C.readRegister(codecAddress, reg, static_cast<uint8_t*>(bytes), length, i2cFrequency)
                ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_READ_FAIL;
        };
        io.write_reg = [](const audio_codec_ctrl_if_t*, int reg, int regBytes, void* bytes, int length) {
            return regBytes == 1 && length > 0 &&
                M5.In_I2C.writeRegister(codecAddress, reg, static_cast<const uint8_t*>(bytes), length, i2cFrequency)
                ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_WRITE_FAIL;
        };
        return io;
    }();
    return &bus;
}

bool initCodec(i2s_chan_handle_t rx, i2s_chan_handle_t tx) {
    auto& expander = M5.getIOExpander(0);
    if (!expander.digitalWrite(m5::M5IOE1_Class::gpio10, false) ||
        !expander.digitalWrite(m5::M5IOE1_Class::gpio3, true)) return false;
    vTaskDelay(pdMS_TO_TICKS(20));

    es8311_codec_cfg_t config{};
    config.ctrl_if = sharedCodecBus();
    config.gpio_if = audio_codec_new_gpio();
    config.codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH;
    config.pa_pin = -1;
    config.use_mclk = true;
    config.hw_gain.pa_voltage = 5.0f;
    config.hw_gain.codec_dac_voltage = 3.3f;
    const auto* codec = es8311_codec_new(&config);

    audio_codec_i2s_cfg_t dataConfig{};
    dataConfig.port = I2S_NUM_0;
    dataConfig.rx_handle = rx;
    dataConfig.tx_handle = tx;
    const auto* data = audio_codec_new_i2s_data(&dataConfig);
    if (!codec || !data) return false;

    esp_codec_dev_cfg_t deviceConfig{};
    deviceConfig.dev_type = ESP_CODEC_DEV_TYPE_IN_OUT;
    deviceConfig.codec_if = codec;
    deviceConfig.data_if = data;
    auto device = esp_codec_dev_new(&deviceConfig);
    if (!device) return false;

    esp_codec_dev_sample_info_t format{};
    format.sample_rate = clockRate;
    format.channel = 2;
    format.bits_per_sample = 16;
    if (esp_codec_dev_open(device, &format) != ESP_CODEC_DEV_OK ||
        esp_codec_dev_set_out_vol(device, 100) != ESP_CODEC_DEV_OK ||
        esp_codec_dev_set_in_gain(device, 24.0f) != ESP_CODEC_DEV_OK) {
        return false;
    }
    return expander.digitalWrite(m5::M5IOE1_Class::gpio10, true);
}

uint64_t power(const int16_t* samples, size_t count) {
    uint64_t sum = 0;
    for (size_t i = 0; i < count; ++i) {
        const int32_t sample = samples[i];
        sum += static_cast<uint32_t>(sample * sample);
    }
    return sum;
}
}  // namespace

bool PcmRing::push(const int16_t* samples, size_t count) {
    const std::lock_guard<std::mutex> guard(lock_);
    if (count > samples_.size() - fill_) return false;
    const size_t at = (start_ + fill_) % samples_.size();
    const size_t first = std::min(count, samples_.size() - at);
    std::copy_n(samples, first, samples_.data() + at);
    std::copy_n(samples + first, count - first, samples_.data());
    fill_ += count;
    return true;
}

size_t PcmRing::pop(int16_t* output, size_t limit) {
    const std::lock_guard<std::mutex> guard(lock_);
    const size_t count = std::min(limit, fill_);
    const size_t first = std::min(count, samples_.size() - start_);
    std::copy_n(samples_.data() + start_, first, output);
    std::copy_n(samples_.data(), count - first, output + first);
    start_ = (start_ + count) % samples_.size();
    fill_ -= count;
    return count;
}

void PcmRing::clear() {
    const std::lock_guard<std::mutex> guard(lock_);
    start_ = fill_ = 0;
}

size_t PcmRing::size() const {
    const std::lock_guard<std::mutex> guard(lock_);
    return fill_;
}

bool Audio::start() {
    auto* aec = aec_create(clockRate, 4, 1, AEC_MODE_FD_LOW_COST);
    if (!aec) return false;
    aec_ = aec;
    const auto aecFrames = aec_get_chunksize(aec);
    if (aecFrames <= 0 || aecFrames % dmaFrames != 0) {
        ESP_LOGE(tag, "AEC frame %d does not align with I2S DMA", aecFrames);
        return false;
    }
    i2s_chan_config_t channels = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    // Keep every read and write aligned to complete DMA descriptors.
    channels.dma_desc_num = dmaDescriptors;
    channels.dma_frame_num = dmaFrames;
    channels.auto_clear_after_cb = true;
    i2s_chan_handle_t tx = nullptr;
    i2s_chan_handle_t rx = nullptr;
    if (i2s_new_channel(&channels, &tx, &rx) != ESP_OK) return false;
    i2s_std_config_t standard{};
    standard.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(clockRate);
    standard.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
    standard.gpio_cfg.mclk = GPIO_NUM_18;
    standard.gpio_cfg.bclk = GPIO_NUM_17;
    standard.gpio_cfg.ws = GPIO_NUM_15;
    standard.gpio_cfg.dout = GPIO_NUM_21;
    standard.gpio_cfg.din = GPIO_NUM_16;
    i2s_event_callbacks_t txEvents{};
    txEvents.on_send_q_ovf = [](i2s_chan_handle_t, i2s_event_data_t*, void* context) {
        static_cast<Audio*>(context)->txDmaOverflows_.fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    i2s_event_callbacks_t rxEvents{};
    rxEvents.on_recv_q_ovf = [](i2s_chan_handle_t, i2s_event_data_t*, void* context) {
        static_cast<Audio*>(context)->rxDmaOverflows_.fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    if (i2s_channel_init_std_mode(tx, &standard) != ESP_OK ||
        i2s_channel_init_std_mode(rx, &standard) != ESP_OK ||
        i2s_channel_register_event_callback(tx, &txEvents, this) != ESP_OK ||
        i2s_channel_register_event_callback(rx, &rxEvents, this) != ESP_OK ||
        i2s_channel_enable(tx) != ESP_OK || i2s_channel_enable(rx) != ESP_OK ||
        !initCodec(rx, tx)) {
        ESP_LOGE(tag, "I2S/ES8311 initialization failed");
        return false;
    }
    rx_ = rx;
    tx_ = tx;

    esp_ae_rate_cvt_cfg_t rate{};
    rate.src_rate = 24000;
    rate.dest_rate = clockRate;
    rate.channel = 1;
    rate.bits_per_sample = 16;
    rate.complexity = 2;
    rate.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED;
    if (esp_ae_rate_cvt_open(&rate, &resampler_) != ESP_AE_ERR_OK) return false;
    ESP_LOGI(tag, "ES8311 full duplex, AEC frame %d samples, DMA %u ms", aecFrames,
        static_cast<unsigned>(dmaTailMs));
    return xTaskCreatePinnedToCore(runTask, "voice-pcm", 8192, this, 10, nullptr, 1) == pdPASS;
}

void Audio::capture(bool enabled) {
    captureEpoch_.fetch_add(1);
    captureEnabled_.store(enabled);
    if (!enabled) captureOverflow_.store(false);
}

bool Audio::enqueue24k(const int16_t* samples, size_t count) {
    if (!count) return true;
    uint32_t capacity = 0;
    if (esp_ae_rate_cvt_get_max_out_sample_num(resampler_, count, &capacity) != ESP_AE_ERR_OK) return false;
    std::vector<int16_t> output(capacity);
    if (esp_ae_rate_cvt_process(resampler_, reinterpret_cast<esp_ae_sample_t>(const_cast<int16_t*>(samples)),
                                count, reinterpret_cast<esp_ae_sample_t>(output.data()), &capacity) != ESP_AE_ERR_OK) {
        return false;
    }
    playbackFinished_.store(false);
    return speaker_.push(output.data(), capacity);
}

void Audio::stopPlayback() {
    speaker_.clear();
    if (resampler_) esp_ae_rate_cvt_reset(resampler_);
    playbackFinished_.store(true);
    playbackGeneration_.fetch_add(1);
    tailUntilMs_.store(millis());
}

bool Audio::playing() const {
    return speaker_.size() || speakerActive();
}

bool Audio::speakerActive() const {
    return static_cast<int32_t>(tailUntilMs_.load() - millis()) > 0;
}

bool Audio::runDiagnostic() {
    if (!aec_ || diagnostic_.load() || playing() || captureEnabled_.load()) return false;
    diagnosticReady_.store(false);
    diagnostic_.store(true);
    return true;
}

AudioMetrics Audio::takeDiagnostic() {
    if (!diagnosticReady_.load()) return {};
    const AudioMetrics result = metrics_;
    diagnosticReady_.store(false);
    return result;
}

void Audio::runTask(void* self) {
    static_cast<Audio*>(self)->run();
    vTaskDelete(nullptr);
}

void Audio::run() {
    const auto tx = static_cast<i2s_chan_handle_t>(tx_);
    const auto rx = static_cast<i2s_chan_handle_t>(rx_);
    const auto* aec = static_cast<aec_handle_t*>(aec_);
    const size_t count = aec_get_chunksize(aec);
    auto* raw = static_cast<int16_t*>(heap_caps_aligned_calloc(16, count, sizeof(int16_t), MALLOC_CAP_INTERNAL));
    auto* clean = static_cast<int16_t*>(heap_caps_aligned_calloc(16, count, sizeof(int16_t), MALLOC_CAP_INTERNAL));
    auto* reference = static_cast<int16_t*>(heap_caps_aligned_calloc(16, count, sizeof(int16_t), MALLOC_CAP_INTERNAL));
    if (!raw || !clean || !reference) {
        ESP_LOGE(tag, "Cannot allocate AEC frames");
        failure_.store(true);
        return;
    }
    std::vector<int16_t> stereo(count * 2);
    std::vector<int16_t> output(count);
    PlayoutBuffer playout;
    uint32_t playbackGeneration = playbackGeneration_.load();
    size_t diagnosticAt = 0;
    uint32_t testNoise = 38197;
    int32_t filteredNoise = 0;
    unsigned ioFailures = 0;
    size_t playedSamples = 0;
    PlaybackMetrics playbackStart{};
    for (;;) {
        const auto captureEpoch = captureEpoch_.load();
        const bool recording = captureEnabled_.load();
        size_t readBytes = 0;
        const size_t bytes = stereo.size() * sizeof(int16_t);
        if (i2s_channel_read(rx, stereo.data(), bytes, &readBytes, 70) != ESP_OK || readBytes != bytes) {
            ++readTimeouts_;
            if (++ioFailures >= 20) {
                ESP_LOGE(tag, "I2S receive timed out");
                failure_.store(true);
                return;
            }
            continue;
        }
        for (size_t i = 0; i < count; ++i) raw[i] = stereo[i * 2];

        const uint32_t generation = playbackGeneration_.load();
        if (generation != playbackGeneration) {
            playbackGeneration = generation;
            playout.reset();
            if (i2s_channel_disable(tx) == ESP_OK) {
                // Replace any queued speech with silence before restarting the speaker.
                std::fill(stereo.begin(), stereo.end(), 0);
                constexpr size_t dmaBytes = dmaFrames * dmaDescriptors * 2 * sizeof(int16_t);
                for (size_t cleared = 0; cleared < dmaBytes;) {
                    size_t loaded = 0;
                    if (i2s_channel_preload_data(tx, stereo.data(), std::min(bytes, dmaBytes - cleared),
                                                 &loaded) != ESP_OK || !loaded) break;
                    cleared += loaded;
                }
                i2s_channel_enable(tx);
            }
        }
        const auto available = speaker_.size();
        const bool draining = playbackFinished_.load();
        const auto limit = playout.next(available, count, draining);
        underruns_.store(playout.underruns());
        size_t activeSamples = limit ? speaker_.pop(output.data(), limit) : 0;
        if (activeSamples && !playedSamples) {
            playbackStart = playbackMetrics();
            ESP_LOGI(tag, "Starting speaker (buffered_ms=%u, input_complete=%d)",
                static_cast<unsigned>(available / (clockRate / 1000)), draining);
        }
        const auto level = volume();
        if (level != maxVolume) {
            const auto gain = static_cast<int32_t>(level);
            for (size_t i = 0; i < activeSamples; ++i) {
                output[i] = static_cast<int32_t>(output[i]) * gain / static_cast<int32_t>(maxVolume);
            }
        }
        std::fill(output.begin() + activeSamples, output.end(), 0);
        if (diagnostic_.load()) {
            if (diagnosticAt == 0) metrics_ = {};
            constexpr size_t diagnosticSamples = clockRate * 3;
            if (diagnosticAt < diagnosticSamples) {
                for (size_t i = 0; i < count; ++i) {
                    testNoise = testNoise * 1664525u + 1013904223u;
                    filteredNoise += (static_cast<int32_t>(testNoise >> 20) - 2048 - filteredNoise) / 4;
                    output[i] = static_cast<int16_t>(filteredNoise * 5);
                }
                activeSamples = count;
                diagnosticAt += count;
            } else {
                diagnosticAt = 0;
                diagnostic_.store(false);
                diagnosticReady_.store(true);
            }
        }
        for (size_t i = 0; i < count; ++i) stereo[i * 2] = stereo[i * 2 + 1] = output[i];
        size_t written = 0;
        if (i2s_channel_write(tx, stereo.data(), bytes, &written, 70) == ESP_OK && written == bytes) {
            // Feed the newly submitted samples. The AEC filter models the positive
            // delay through the TX DMA, speaker, air and RX DMA.
            std::copy_n(output.data(), count, reference);
            if (activeSamples) tailUntilMs_.store(millis() + dmaTailMs);
            if (limit) playedSamples += limit;
            ioFailures = 0;
        } else {
            std::fill_n(reference, count, 0);
            ++writeTimeouts_;
            if (++ioFailures >= 20) {
                ESP_LOGE(tag, "I2S transmit timed out");
                failure_.store(true);
                return;
            }
        }
        const bool measure = diagnosticAt > clockRate;
        if (measure) {
            ++metrics_.blocks;
            const auto referencePower = power(reference, count);
            if (referencePower) ++metrics_.referenceBlocks;
            metrics_.rawPower += power(raw, count);
            metrics_.referencePower += referencePower;
        }
        aec_process(aec, raw, reference, clean);
        if (measure) metrics_.cleanPower += power(clean, count);
        if (recording && captureEnabled_.load() && captureEpoch == captureEpoch_.load() &&
            !microphone_.push(clean, count)) {
            captureOverflow_.store(true);
        }
        if (playedSamples && !activeSamples && !playing()) {
            const auto metrics = playbackMetrics();
            ESP_LOGI(tag, "Speaker drained (audio_ms=%u, underruns=%u, RX_DMA_overflows=%u, TX_DMA_overflows=%u, "
                         "I2S_rx_timeouts=%u, I2S_tx_timeouts=%u)",
                static_cast<unsigned>(playedSamples / (clockRate / 1000)), metrics.underruns - playbackStart.underruns,
                metrics.rxDmaOverflows - playbackStart.rxDmaOverflows, metrics.txDmaOverflows - playbackStart.txDmaOverflows,
                metrics.readTimeouts - playbackStart.readTimeouts, metrics.writeTimeouts - playbackStart.writeTimeouts);
            playedSamples = 0;
        }
    }
}

}  // namespace xia
