#include <Arduino.h>
#include "project_config.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <driver/i2s_std.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <cstdint>

// Bad Apple AV player: stable v2.0 (audio first, R2 / R3)
// Configuration
constexpr int WIDTH = 160;
constexpr int HEIGHT = 128;
constexpr int FPS = 30;

constexpr int SAMPLE_RATE = 44100;
constexpr int SILENCE_MS = 400;
constexpr int FADE_MS = 500;

constexpr int VIDEO_SIZE = WIDTH * HEIGHT / 8;

constexpr int AUDIO_FRAMES = SAMPLE_RATE / FPS;
constexpr int AUDIO_SAMPLES = AUDIO_FRAMES * 2;
constexpr int AUDIO_SIZE = AUDIO_SAMPLES * 2;

constexpr int POOL_SIZE = 8;
constexpr int PREBUFFER = 6;
constexpr int DMA_DESC_NUM = 6;
constexpr int DMA_FRAMES = 245;
constexpr uint32_t TFT_SPI_HZ = 24000000;
constexpr bool REPEAT_PLAYBACK = AV_REPEAT_PLAYBACK;

#ifndef RENDER_MODE
#define RENDER_MODE 2
#endif
static_assert(RENDER_MODE == 2 || RENDER_MODE == 3, "Select R2 or R3");
constexpr int STRIP_ROWS = 8;
constexpr size_t RENDER_ROWS = RENDER_MODE == 2 ? HEIGHT : STRIP_ROWS;
constexpr const char* RENDER_NAME = RENDER_MODE == 2 ? "R2 fast full" : "R3 fast strips";
static_assert(HEIGHT % STRIP_ROWS == 0, "Invalid strip geometry");

static_assert(PREBUFFER < POOL_SIZE, "Invalid prebuffer");
static_assert(SAMPLE_RATE % FPS == 0, "Invalid audio frames per packet");

static_assert(WIDTH % 8 == 0, "Invalid monochrome geometry");

constexpr int FADE_SAMPLES =
    SAMPLE_RATE * FADE_MS / 1000;

const char* SSID = AV_WIFI_SSID;
const char* PASSWORD = AV_WIFI_PASSWORD;
const char* AV_URL = AV_BASE_URL "/" AV_PLAYBACK_FILE;

Adafruit_ST7735 tft(21, 22, 16);

i2s_chan_handle_t tx = nullptr;

struct Packet {
    uint8_t video[VIDEO_SIZE];
    int16_t audio[AUDIO_SAMPLES];
};

static_assert(
    sizeof(Packet) == VIDEO_SIZE + AUDIO_SIZE,
    "Invalid packet size"
);

static_assert(sizeof(Packet) == 8440, "Unexpected AV packet size");

struct VideoFrame {
    bool end;
    uint8_t bits[VIDEO_SIZE];
};

// Allocate only the active renderer: R2=40960 bytes, R3=2560 bytes.
std::atomic<uint16_t*> renderPixels{nullptr};
// Each nibble expands into four black/white RGB565 pixels.
alignas(4) static uint16_t nibbleLut[16][4];

int16_t silence[AUDIO_SAMPLES] = {};

QueueHandle_t freeQueue;
QueueHandle_t readyQueue;
QueueHandle_t videoQueue;

SemaphoreHandle_t startSignal;
SemaphoreHandle_t doneSignal;
SemaphoreHandle_t videoDoneSignal;

std::atomic<uint32_t> shownFrames{0};
std::atomic<uint32_t> drawTimeUs{0};
std::atomic<uint32_t> maxDrawUs{0};
std::atomic<uint32_t> audioPackets{0};
std::atomic<uint32_t> audioWaits{0};
std::atomic<uint32_t> totalWaitUs{0};
std::atomic<uint32_t> maxWaitUs{0};
std::atomic<uint32_t> mediaElapsedUs{0};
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
    shownFrames.store(0);
    drawTimeUs.store(0);
    maxDrawUs.store(0);
    audioPackets.store(0);
    audioWaits.store(0);
    totalWaitUs.store(0);
    maxWaitUs.store(0);
    mediaElapsedUs.store(0);
    i2sErrors.store(0);
    minHeap = UINT32_MAX;
    sampleHeap(true);
}

void fatal(const char* reason) {
    Serial.println(reason);
    while (true) delay(1000);
}


// Display initialization
void initDisplay() {
    SPI.begin(18, 19, 23);

    tft.initR(INITR_BLACKTAB);
    tft.setRotation(1);
    tft.fillScreen(ST77XX_BLACK);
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

// Write PCM data
bool writePCM(const int16_t* data) {
    size_t written = 0;

    esp_err_t result = i2s_channel_write(
        tx,
        data,
        AUDIO_SIZE,
        &written,
        1000
    );

    bool ok = result == ESP_OK && written == AUDIO_SIZE;
    if (!ok) i2sErrors.fetch_add(1);
    return ok;
}

void playSilence() {
    int blocks =
        (SILENCE_MS * FPS + 999) / 1000;

    for (int i = 0; i < blocks; i++) {
        if (!writePCM(silence))
            break;
    }
}

void applyFade(Packet* packet, int& position) {
    for (int i = 0; i < AUDIO_FRAMES; i++) {
        if (position >= FADE_SAMPLES)
            break;

        float gain =
            static_cast<float>(position)
            / FADE_SAMPLES;

        packet->audio[i * 2] *= gain;
        packet->audio[i * 2 + 1] *= gain;

        position++;
    }
}

void initLookup() {
    for (int n = 0; n < 16; ++n) {
        for (int i = 0; i < 4; ++i) {
            nibbleLut[n][i] = (n & (8 >> i)) ? ST77XX_WHITE : ST77XX_BLACK;
        }
    }
}

void expandMonochrome(const uint8_t* src, size_t byteCount, uint16_t* dst) {
    for (size_t i = 0; i < byteCount; ++i) {
        uint8_t b = src[i];
        memcpy(dst,     nibbleLut[b >> 4], sizeof(nibbleLut[0]));
        memcpy(dst + 4, nibbleLut[b & 15], sizeof(nibbleLut[0]));
        dst += 8;
    }
}

void drawFrame(const uint8_t* frame) {
    uint16_t* pixels = renderPixels.load();

    // Both renderers use a single address window for each frame.
    // Black (0x0000) and white (0xFFFF) are byte-order independent.
#if RENDER_MODE == 2
    expandMonochrome(frame, VIDEO_SIZE, pixels);
    tft.startWrite();
    tft.setAddrWindow(0, 0, WIDTH, HEIGHT);
    tft.writePixels(pixels, WIDTH * HEIGHT, true, true);
#else
    tft.startWrite();
    tft.setAddrWindow(0, 0, WIDTH, HEIGHT);
    for (int y = 0; y < HEIGHT; y += STRIP_ROWS) {
        const uint8_t* src = frame + y * (WIDTH / 8);
        expandMonochrome(src, WIDTH * STRIP_ROWS / 8, pixels);
        tft.writePixels(pixels, WIDTH * STRIP_ROWS, true, true);
    }
#endif
    tft.endWrite();
}

// Core 0 video task. Yield after each frame so IDLE0 can run.
void videoTask(void*) {
    static VideoFrame frame;
    uint32_t frames = 0;
    uint32_t lastReport = 0;
    while (true) {
        if (xQueueReceive(videoQueue, &frame, portMAX_DELAY) == pdTRUE) {
            if (frame.end) {
                frames = 0;
                lastReport = 0;
                xSemaphoreGive(videoDoneSignal);
                continue;
            }

            if (lastReport == 0) lastReport = millis();
            const uint32_t drawStart = micros();
            drawFrame(frame.bits);
            const uint32_t elapsedDraw = micros() - drawStart;
            drawTimeUs.fetch_add(elapsedDraw);
            if (elapsedDraw > maxDrawUs.load()) maxDrawUs.store(elapsedDraw);
            shownFrames.fetch_add(1);
            ++frames;
            // Do not starve IDLE0 when video is continuously queued.
            vTaskDelay(1);
            uint32_t now = millis();
            if (now - lastReport >= 1000) {
                Serial.printf("FPS: %.2f\n", frames * 1000.0f / (now - lastReport));
                frames = 0;
                lastReport = now;
            }
        }
    }
}

// Same blocking audio-queue policy and one-frame video delay as stable.
void audioTask(void*) {
    static VideoFrame previous;
    while (true) {
        xSemaphoreTake(startSignal, portMAX_DELAY);
        playSilence();

        bool havePrevious = false;
        int fadePosition = 0;
        uint32_t processed = 0;
        const uint32_t mediaStart = micros();

        while (true) {
            Packet* packet = nullptr;

            if (xQueueReceive(readyQueue, &packet, 0) != pdTRUE) {
                uint32_t began = micros();
                xQueueReceive(readyQueue, &packet, portMAX_DELAY);
                uint32_t waited = micros() - began;
                // Do not count waiting for the end-of-stream marker.
                if (packet != nullptr) {
                    audioWaits.fetch_add(1);
                    totalWaitUs.fetch_add(waited);
                    if (waited > maxWaitUs.load()) maxWaitUs.store(waited);
                }
            }

            if (packet == nullptr) break;
            applyFade(packet, fadePosition);

            if (writePCM(packet->audio)) {
                if (havePrevious) {
                    xQueueOverwrite(videoQueue, &previous);
                }
                previous.end = false;
                memcpy(previous.bits, packet->video, VIDEO_SIZE);
                havePrevious = true;
                audioPackets.fetch_add(1);
            } else {
                Serial.println("I2S write error");
            }

            xQueueSend(freeQueue, &packet, portMAX_DELAY);
            ++processed;

            if (processed % 150 == 0) {
                Serial.printf("Buffered: %u | Audio waits: %u | Wait ms: %.1f\n",
                    unsigned(uxQueueMessagesWaiting(readyQueue)),
                    unsigned(audioWaits.load()), totalWaitUs.load() / 1000.0);
            }
        }

        // Exclude the initial and final programmed silence from media time.
        mediaElapsedUs.store(micros() - mediaStart);
        if (havePrevious) {
            writePCM(silence);
            xQueueOverwrite(videoQueue, &previous);
        }
        playSilence();

        // Allow the last queued image to be drawn before resetting metrics.
        previous.end = true;
        xQueueSend(videoQueue, &previous, portMAX_DELAY);
        xSemaphoreGive(doneSignal);
    }
}

// Network runs in Arduino loop, like the saved working version.
// Use the original blocking readBytes() strategy for a fair comparison.
bool playVideo() {
    WiFiClient client;
    HTTPClient http;
    uint32_t requestedAt = millis();

    if (!http.begin(client, AV_URL)) {
        Serial.println("HTTP begin failed");
        return false;
    }
    http.setTimeout(5000);

    int status = http.GET();
    sampleHeap(true);
    if (status != HTTP_CODE_OK) {
        Serial.printf("HTTP error: %d\n", status);
        http.end();
        return false;
    }

    auto* stream = http.getStreamPtr();
    int remaining = http.getSize();
    constexpr int packetSize = sizeof(Packet);
    if (!stream || remaining <= 0 || remaining % packetSize != 0) {
        Serial.printf("Invalid AV file: %d bytes; expected a positive multiple of %d\n",
                      remaining, packetSize);
        http.end();
        return false;
    }

    const uint32_t totalPackets = remaining / packetSize;
    Serial.printf("\nAV file: %d bytes | Frames: %u | Duration: %.2f s | RSSI: %d dBm\n",
                  remaining, unsigned(totalPackets), totalPackets / double(FPS), WiFi.RSSI());
    uint32_t startupMs = 0;
    bool started = false;
    bool ok = true;
    int buffered = 0;

    while (remaining >= packetSize) {
        Packet* packet = nullptr;
        xQueueReceive(freeQueue, &packet, portMAX_DELAY);

        size_t received = stream->readBytes(
            reinterpret_cast<uint8_t*>(packet), packetSize);
        if (received != static_cast<size_t>(packetSize)) {
            Serial.printf("Network read error: %u/%d bytes\n", unsigned(received), packetSize);
            xQueueSend(freeQueue, &packet, portMAX_DELAY);
            ok = false;
            break;
        }

        xQueueSend(readyQueue, &packet, portMAX_DELAY);
        remaining -= packetSize;
        ++buffered;

        if (!started && buffered >= PREBUFFER) {
            started = true;
            startupMs = millis() - requestedAt;
            xSemaphoreGive(startSignal);
            Serial.printf("Playback started | Prebuffer: %u ms\n", unsigned(startupMs));
        }
        sampleHeap();
    }

    Packet* end = nullptr;
    xQueueSend(readyQueue, &end, portMAX_DELAY);
    if (!started) {
        startupMs = millis() - requestedAt;
        xSemaphoreGive(startSignal);
    }

    http.end();
    xSemaphoreTake(doneSignal, portMAX_DELAY);
    xSemaphoreTake(videoDoneSignal, portMAX_DELAY);
    sampleHeap(true);
    const uint32_t played = audioPackets.load();
    const uint32_t shown = shownFrames.load();
    const uint32_t elapsedUs = mediaElapsedUs.load();
    const double nominalMs = played * 1000.0 / FPS;
    const double elapsedMs = elapsedUs / 1000.0;
    const double extraMs = elapsedMs > nominalMs ? elapsedMs - nominalMs : 0.0;
    const bool success = ok && remaining == 0 && played == totalPackets &&
                         i2sErrors.load() == 0 && elapsedUs != 0;
    Serial.println("\n========== PLAYBACK SUMMARY ==========");
    Serial.printf("Result: %s | Audio packets: %u/%u\n",
                  success ? "PASS" : "FAIL", unsigned(played), unsigned(totalPackets));
    Serial.printf("FPS: %.2f | Displayed: %u/%u | Dropped: %u\n",
                  elapsedUs ? shown * 1000000.0 / elapsedUs : 0.0,
                  unsigned(shown), unsigned(played),
                  unsigned(played > shown ? played - shown : 0));
    Serial.printf("Audio waits: %u | Wait ms: %.1f | Max wait ms: %.1f\n",
                  unsigned(audioWaits.load()), totalWaitUs.load() / 1000.0,
                  maxWaitUs.load() / 1000.0);
    Serial.printf("Playback extra ms: %.1f | I2S errors: %u\n",
                  extraMs, unsigned(i2sErrors.load()));
    Serial.printf("Min sampled heap: %u bytes | Prebuffer: %u ms\n",
                  unsigned(minHeap), unsigned(startupMs));
    Serial.printf("Draw avg: %.2f ms | Draw max: %.2f ms\n",
                  shown ? drawTimeUs.load() / (1000.0 * shown) : 0.0,
                  maxDrawUs.load() / 1000.0);
    Serial.println("======================================");
    return success;
}

void setup() {
    Serial.begin(115200);
    initDisplay();
    initLookup();
    connectWiFi();

    freeQueue = xQueueCreate(POOL_SIZE, sizeof(Packet*));
    readyQueue = xQueueCreate(POOL_SIZE + 1, sizeof(Packet*));
    videoQueue = xQueueCreate(1, sizeof(VideoFrame));
    startSignal = xSemaphoreCreateBinary();
    doneSignal = xSemaphoreCreateBinary();
    videoDoneSignal = xSemaphoreCreateBinary();

    if (!freeQueue || !readyQueue || !videoQueue || !startSignal ||
        !doneSignal || !videoDoneSignal) fatal("Queue allocation failed");

    // Same task distribution and stack sizes as badapple_stable.cpp.
    if (xTaskCreatePinnedToCore(audioTask, "Audio", 6144, nullptr, 3,
                                nullptr, 1) != pdPASS) fatal("Audio task creation failed");
    if (xTaskCreatePinnedToCore(videoTask, "Video", 6144, nullptr, 1,
                                nullptr, 0) != pdPASS) fatal("Video task creation failed");
    tft.setSPISpeed(TFT_SPI_HZ);
    constexpr size_t pixelBytes = WIDTH * RENDER_ROWS * sizeof(uint16_t);
    uint16_t* pixelMemory = static_cast<uint16_t*>(malloc(pixelBytes));
    if (!pixelMemory) fatal("Render buffer allocation failed");
    renderPixels.store(pixelMemory);
    if (!initI2S()) fatal("I2S initialization failed");

    for (int i = 0; i < POOL_SIZE; ++i) {
        Packet* packet = static_cast<Packet*>(malloc(sizeof(Packet)));
        if (!packet) fatal("Packet buffer allocation failed");
        xQueueSend(freeQueue, &packet, portMAX_DELAY);
    }

    Serial.printf("\nBad Apple stable v2.0 | %s | Audio first\n", RENDER_NAME);
    Serial.printf("Audio: %d Hz | Stereo | 16 bit\n", SAMPLE_RATE);
    Serial.printf("Pool: %d | Prebuffer: %d | DMA: %dx%d\n",
                  POOL_SIZE, PREBUFFER, DMA_DESC_NUM, DMA_FRAMES);
    Serial.printf("SPI: %u Hz | Render buffer: %u bytes\n",
                  unsigned(TFT_SPI_HZ), unsigned(pixelBytes));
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
    const bool ok = playVideo();
    Serial.println(ok ? "Playback finished" : "Playback failed");
    delay(ok ? 1000 : 3000);
}
