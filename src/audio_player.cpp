#include <Arduino.h>
#include "project_config.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <driver/i2s_std.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <atomic>
#include <cstdlib>
#include <cstdint>

// Audio-only mode. There is deliberately no display driver or video task.
#ifndef AUDIO_FROM_AV
#define AUDIO_FROM_AV 0
#endif
#ifndef AV_AUDIO_FILE
#define AV_AUDIO_FILE "audio.pcm"
#endif

constexpr int SAMPLE_RATE = 44100;
constexpr int BLOCKS_PER_SECOND = 30;
constexpr size_t AUDIO_FRAMES = SAMPLE_RATE / BLOCKS_PER_SECOND;
constexpr size_t AUDIO_SAMPLES = AUDIO_FRAMES * 2;
constexpr size_t AUDIO_SIZE = AUDIO_SAMPLES * sizeof(int16_t);
constexpr int VIDEO_SIZE = 2560; // skipped only for AV source
constexpr int POOL_SIZE = 8;
constexpr int PREBUFFER = 6;
constexpr int DMA_DESC_NUM = 6;
constexpr int DMA_FRAMES = 245;
constexpr int SILENCE_MS = 400;
constexpr int FADE_MS = 500;
constexpr int FADE_SAMPLES = SAMPLE_RATE * FADE_MS / 1000;
constexpr bool REPEAT_PLAYBACK = AV_REPEAT_PLAYBACK;

static_assert(PREBUFFER < POOL_SIZE, "Invalid prebuffer");
static_assert(SAMPLE_RATE % BLOCKS_PER_SECOND == 0, "Invalid block geometry");
static_assert(AUDIO_SIZE == 5880, "Unexpected PCM block size");

const char* SSID = AV_WIFI_SSID;
const char* PASSWORD = AV_WIFI_PASSWORD;
#if AUDIO_FROM_AV
const char* AUDIO_URL = AV_BASE_URL "/" AV_PLAYBACK_FILE;
static uint8_t discardVideo[VIDEO_SIZE];
#else
const char* AUDIO_URL = AV_BASE_URL "/" AV_AUDIO_FILE;
#endif

struct Packet {
    int16_t audio[AUDIO_SAMPLES];
    uint16_t validBytes;
};
static_assert(AUDIO_SIZE <= UINT16_MAX, "validBytes overflow");

i2s_chan_handle_t tx = nullptr;
int16_t silence[AUDIO_SAMPLES] = {};
QueueHandle_t freeQueue;
QueueHandle_t readyQueue;
SemaphoreHandle_t startSignal;
SemaphoreHandle_t doneSignal;

std::atomic<uint32_t> audioPackets{0};
std::atomic<uint32_t> audioBytes{0};
std::atomic<uint32_t> audioWaits{0};
std::atomic<uint32_t> totalWaitUs{0};
std::atomic<uint32_t> maxWaitUs{0};
std::atomic<uint32_t> elapsedMs{0};
std::atomic<uint32_t> i2sErrors{0};
uint32_t minHeap = UINT32_MAX;
uint32_t lastHeapSampleMs = 0;

void sampleHeap(bool force = false) {
    uint32_t now = millis();
    if (!force && now - lastHeapSampleMs < 1000) return;
    lastHeapSampleMs = now;
    uint32_t heap = ESP.getFreeHeap();
    if (heap < minHeap) minHeap = heap;
}

void resetMetrics() {
    audioPackets.store(0);
    audioBytes.store(0);
    audioWaits.store(0);
    totalWaitUs.store(0);
    maxWaitUs.store(0);
    elapsedMs.store(0);
    i2sErrors.store(0);
    minHeap = UINT32_MAX;
    sampleHeap(true);
}

void fatal(const char* reason) {
    Serial.println(reason);
    while (true) delay(1000);
}

// Winning audio/DMA settings.
bool initI2S() {
    tx = nullptr;
    i2s_chan_config_t channel =
        I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_desc_num = DMA_DESC_NUM;
    channel.dma_frame_num = DMA_FRAMES;
    channel.auto_clear = true;

    esp_err_t err = i2s_new_channel(&channel, &tx, nullptr);
    if (err != ESP_OK) {
        Serial.printf("i2s_new_channel failed: %s\n", esp_err_to_name(err));
        tx = nullptr;
        return false;
    }

    i2s_std_config_t config = {};
    config.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE);
    config.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
        I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
    config.gpio_cfg.mclk = static_cast<gpio_num_t>(I2S_GPIO_UNUSED);
    config.gpio_cfg.bclk = GPIO_NUM_26;
    config.gpio_cfg.ws = GPIO_NUM_25;
    config.gpio_cfg.dout = GPIO_NUM_27;
    config.gpio_cfg.din = static_cast<gpio_num_t>(I2S_GPIO_UNUSED);

    err = i2s_channel_init_std_mode(tx, &config);
    if (err == ESP_OK) err = i2s_channel_enable(tx);
    if (err != ESP_OK) {
        Serial.printf("I2S init/enable failed: %s\n", esp_err_to_name(err));
        if (i2s_del_channel(tx) != ESP_OK) fatal("Cannot release failed I2S channel");
        tx = nullptr;
        return false;
    }
    return true;
}

void connectWiFi() {
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(true);
    WiFi.begin(SSID, PASSWORD);

    while (WiFi.status() != WL_CONNECTED) {
        delay(500);
        Serial.print(".");
    }

    Serial.println("\nWiFi connected!");
}

// Accept the last partial PCM block, but only complete stereo frames.
bool writePCM(const int16_t* data, size_t bytes) {
    size_t written = 0;
    esp_err_t result = i2s_channel_write(tx, data, bytes, &written, 1000);
    bool ok = result == ESP_OK && written == bytes;
    if (!ok) i2sErrors.fetch_add(1);
    return ok;
}

void playSilence() {
    const int blocks = (SILENCE_MS * BLOCKS_PER_SECOND + 999) / 1000;
    for (int i = 0; i < blocks; ++i) {
        if (!writePCM(silence, AUDIO_SIZE)) break;
    }
}

void applyFade(Packet* packet, int& position) {
    const size_t frames = packet->validBytes / 4;
    for (size_t i = 0; i < frames && position < FADE_SAMPLES; ++i, ++position) {
        float gain = static_cast<float>(position) / FADE_SAMPLES;
        packet->audio[i * 2] *= gain;
        packet->audio[i * 2 + 1] *= gain;
    }
}

void audioTask(void*) {
    while (true) {
        xSemaphoreTake(startSignal, portMAX_DELAY);
        playSilence();
        int fadePosition = 0;
        uint32_t processed = 0;
        const uint32_t mediaStart = millis();
        while (true) {
            Packet* packet = nullptr;
            if (xQueueReceive(readyQueue, &packet, 0) != pdTRUE) {
                uint32_t began = micros();
                xQueueReceive(readyQueue, &packet, portMAX_DELAY);
                uint32_t waited = micros() - began;
                if (packet != nullptr) {
                    audioWaits.fetch_add(1);
                    totalWaitUs.fetch_add(waited);
                    if (waited > maxWaitUs.load()) maxWaitUs.store(waited);
                }
            }
            if (!packet) break;
            applyFade(packet, fadePosition);
            if (writePCM(packet->audio, packet->validBytes)) {
                audioPackets.fetch_add(1);
                audioBytes.fetch_add(packet->validBytes);
            } else {
                Serial.println("I2S write error");
            }
            xQueueSend(freeQueue, &packet, portMAX_DELAY);
            if (++processed % 150 == 0) {
                Serial.printf("Buffered: %u | Audio waits: %u | Wait ms: %.1f | Heap: %u\n",
                    unsigned(uxQueueMessagesWaiting(readyQueue)),
                    unsigned(audioWaits.load()), totalWaitUs.load() / 1000.0,
                    ESP.getFreeHeap());
            }
        }
        elapsedMs.store(millis() - mediaStart);
        // Flush the final audio through DMA and preserve the stable 400 ms tail.
        playSilence();
        xSemaphoreGive(doneSignal);
    }
}

bool playAudio() {
    WiFiClient client;
    HTTPClient http;
    const uint32_t requestedAt = millis();
    if (!http.begin(client, AUDIO_URL)) {
        Serial.println("HTTP begin failed");
        return false;
    }
    http.setTimeout(5000);
    const int status = http.GET();
    sampleHeap(true);
    if (status != HTTP_CODE_OK) {
        Serial.printf("HTTP error: %d\n", status);
        http.end();
        return false;
    }

    auto* stream = http.getStreamPtr();
    int remaining = http.getSize();
#if AUDIO_FROM_AV
    constexpr int inputBlock = VIDEO_SIZE + AUDIO_SIZE;
    constexpr int alignment = inputBlock;
#else
    constexpr int alignment = 4;
#endif
    if (!stream || remaining <= 0 || remaining % alignment != 0) {
        Serial.printf("Invalid file length: %d; expected positive multiple of %d\n",
                      remaining, alignment);
        http.end();
        return false;
    }
#if AUDIO_FROM_AV
    const uint32_t expectedAudioBytes = (remaining / inputBlock) * AUDIO_SIZE;
#else
    const uint32_t expectedAudioBytes = remaining;
#endif
    Serial.printf("\nSource: %d bytes | Audio: %u bytes | Duration: %.2f s | RSSI: %d dBm\n",
                  remaining, unsigned(expectedAudioBytes),
                  expectedAudioBytes / (4.0 * SAMPLE_RATE), WiFi.RSSI());

    bool started = false, ok = true;
    int buffered = 0;
    uint32_t startupMs = 0;
    while (remaining > 0) {
        Packet* packet = nullptr;
        xQueueReceive(freeQueue, &packet, portMAX_DELAY);
#if AUDIO_FROM_AV
        if (stream->readBytes(discardVideo, VIDEO_SIZE) != VIDEO_SIZE) {
            Serial.println("Network read error while skipping video");
            xQueueSend(freeQueue, &packet, portMAX_DELAY);
            ok = false;
            break;
        }
        const size_t bytes = AUDIO_SIZE;
#else
        const size_t bytes = remaining < int(AUDIO_SIZE) ? size_t(remaining) : AUDIO_SIZE;
#endif
        size_t received = stream->readBytes(reinterpret_cast<uint8_t*>(packet->audio), bytes);
        if (received != bytes) {
            Serial.printf("Network read error: %u/%u bytes\n", unsigned(received), unsigned(bytes));
            xQueueSend(freeQueue, &packet, portMAX_DELAY);
            ok = false;
            break;
        }
        packet->validBytes = static_cast<uint16_t>(bytes);
        xQueueSend(readyQueue, &packet, portMAX_DELAY);
#if AUDIO_FROM_AV
        remaining -= inputBlock;
#else
        remaining -= int(bytes);
#endif
        if (!started && ++buffered >= PREBUFFER) {
            started = true;
            startupMs = millis() - requestedAt;
            xSemaphoreGive(startSignal);
            Serial.printf("Playback started | Prebuffer: %u ms\n", unsigned(startupMs));
        }
        sampleHeap();
    }
    // A short file or an early error still needs to release the audio task.
    Packet* end = nullptr;
    xQueueSend(readyQueue, &end, portMAX_DELAY);
    if (!started) {
        startupMs = millis() - requestedAt;
        xSemaphoreGive(startSignal);
    }
    http.end();
    xSemaphoreTake(doneSignal, portMAX_DELAY);
    sampleHeap(true);

    const uint32_t played = audioBytes.load();
    const bool success = ok && remaining == 0 && played == expectedAudioBytes &&
                         i2sErrors.load() == 0;
    Serial.println("\n========== AUDIO PLAYBACK SUMMARY ==========");
    Serial.printf("Result: %s | Audio blocks: %u | PCM: %u/%u bytes\n",
                  success ? "PASS" : "FAIL", unsigned(audioPackets.load()),
                  unsigned(played), unsigned(expectedAudioBytes));
    Serial.printf("Audio waits: %u | Wait ms: %.1f | Max wait ms: %.1f\n",
                  unsigned(audioWaits.load()), totalWaitUs.load() / 1000.0,
                  maxWaitUs.load() / 1000.0);
    Serial.printf("PCM duration: %.2f s | Feed duration: %.2f s | I2S errors: %u\n",
                  played / (4.0 * SAMPLE_RATE), elapsedMs.load() / 1000.0,
                  unsigned(i2sErrors.load()));
    Serial.printf("Min sampled heap: %u bytes | Prebuffer: %u ms\n",
                  unsigned(minHeap), unsigned(startupMs));
    Serial.println("============================================");
    return success;
}

void setup() {
    Serial.begin(115200);
    connectWiFi();
    freeQueue = xQueueCreate(POOL_SIZE, sizeof(Packet*));
    readyQueue = xQueueCreate(POOL_SIZE + 1, sizeof(Packet*));
    startSignal = xSemaphoreCreateBinary();
    doneSignal = xSemaphoreCreateBinary();
    if (!freeQueue || !readyQueue || !startSignal || !doneSignal)
        fatal("Queue allocation failed");

    if (xTaskCreatePinnedToCore(audioTask, "Audio", 6144, nullptr, 3,
                                nullptr, 1) != pdPASS)
        fatal("Audio task creation failed");
    if (!initI2S()) fatal("I2S initialization failed");

    for (int i = 0; i < POOL_SIZE; ++i) {
        Packet* packet = static_cast<Packet*>(malloc(sizeof(Packet)));
        if (!packet) fatal("Packet buffer allocation failed");
        xQueueSend(freeQueue, &packet, portMAX_DELAY);
    }

    Serial.printf("\nAudio Only | %s | %d Hz | Stereo | 16 bit\n",
                  AUDIO_FROM_AV ? "AV (skip video)" : "Raw PCM", SAMPLE_RATE);
    Serial.printf("Pool: %d | Prebuffer: %d | DMA: %dx%d | Pool bytes: %u\n",
                  POOL_SIZE, PREBUFFER, DMA_DESC_NUM, DMA_FRAMES,
                  unsigned(POOL_SIZE * sizeof(Packet)));
    Serial.printf("Free heap: %u | Largest block: %u\n",
                  ESP.getFreeHeap(), ESP.getMaxAllocHeap());
}

void loop() {
    static bool attempted = false;
    if (attempted && !REPEAT_PLAYBACK) {
        delay(1000);
        return;
    }
    attempted = true;
    if (WiFi.status() != WL_CONNECTED) connectWiFi();
    resetMetrics();
    const bool ok = playAudio();
    Serial.println(ok ? "Playback finished" : "Playback failed");
    delay(ok ? 1000 : 3000);
}
