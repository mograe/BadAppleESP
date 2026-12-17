#include <Arduino.h>
#include "project_config.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <driver/i2s_std.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <atomic>
#include <cstdlib>
#include <cstdint>
#include <cstring>

// Restore the Wi-Fi credentials from your working sketch.
const char* SSID = AV_WIFI_SSID;
const char* PASSWORD = AV_WIFI_PASSWORD;
const char* AV_URL = AV_BASE_URL "/" AV_BENCHMARK_FILE;

// ST7735, hardware SPI
constexpr int TFT_CS = 21;
constexpr int TFT_DC = 22;
constexpr int TFT_RST = 16;
constexpr int TFT_SCLK = 18;
constexpr int TFT_MOSI = 23;
constexpr uint32_t TFT_SPI_HZ = 40000000;

// PCM5102, standard Philips I2S
constexpr gpio_num_t I2S_BCK = GPIO_NUM_26;
constexpr gpio_num_t I2S_WS  = GPIO_NUM_25;
constexpr gpio_num_t I2S_DOUT = GPIO_NUM_27;

// Existing badapple.av: each packet is VIDEO then AUDIO.
// Video: 160x128, 1 bit/pixel, row-major, MSB first.
// Audio: 44100 Hz, stereo, signed 16-bit little-endian PCM.
constexpr size_t WIDTH = 160;
constexpr size_t HEIGHT = 128;
constexpr uint32_t FPS = 30;
constexpr uint32_t SAMPLE_RATE = 44100;
constexpr size_t CHANNELS = 2;
constexpr size_t VIDEO_SIZE = WIDTH * HEIGHT / 8;
constexpr size_t AUDIO_FRAMES = SAMPLE_RATE / FPS;
constexpr size_t AUDIO_SAMPLES = AUDIO_FRAMES * CHANNELS;
constexpr size_t AUDIO_SIZE = AUDIO_SAMPLES * sizeof(int16_t);
constexpr size_t PACKET_SIZE = VIDEO_SIZE + AUDIO_SIZE;
constexpr size_t MAX_POOL = 16;
constexpr uint32_t TEST_SECONDS = 30;
constexpr uint32_t TEST_PACKETS = FPS * TEST_SECONDS;

struct Preset {
    const char* name;
    size_t pool;
    size_t prebuffer;
};
constexpr Preset PRESETS[] = {
    {"A", 10, 6},
    {"B", 14, 12},
    {"C", 16, 14}
};
constexpr size_t PRESET_COUNT = sizeof(PRESETS) / sizeof(PRESETS[0]);
// Two passes in opposite order to reduce the influence of changing Wi-Fi.
constexpr size_t TRIAL_ORDER[] = {0, 1, 2, 2, 1, 0};
constexpr uint32_t READ_TIMEOUT_MS = 5000;
constexpr uint32_t SILENCE_MS = 400;
constexpr uint32_t FADE_MS = 500;
constexpr size_t STRIP_ROWS = 8;
constexpr size_t SILENCE_CHUNK = 256;

static_assert(SAMPLE_RATE % FPS == 0, "Audio frames must divide evenly");
static_assert(WIDTH % 8 == 0 && HEIGHT % STRIP_ROWS == 0, "Invalid strip geometry");

static_assert(PACKET_SIZE == 8440, "Wrong file format");

struct Packet {
    uint8_t video[VIDEO_SIZE];
    int16_t audio[AUDIO_SAMPLES];
};
struct VideoFrame {
    bool end;
    uint8_t bits[VIDEO_SIZE];
};
static_assert(sizeof(Packet) == PACKET_SIZE, "Unexpected packet padding");

Adafruit_ST7735 tft(TFT_CS, TFT_DC, TFT_RST);
i2s_chan_handle_t tx = nullptr;
QueueHandle_t freeQueue = nullptr;
QueueHandle_t readyQueue = nullptr;
QueueHandle_t videoQueue = nullptr;
SemaphoreHandle_t startSignal = nullptr;
SemaphoreHandle_t doneSignal = nullptr;
SemaphoreHandle_t videoDoneSignal = nullptr;

std::atomic<uint32_t> framesDrawn{0};
std::atomic<uint32_t> audioWaits{0};
std::atomic<uint32_t> audioPackets{0};
std::atomic<uint32_t> bytesReceived{0};
std::atomic<bool> audioFailed{false};
std::atomic<uint32_t> gapFrames{0};
std::atomic<uint32_t> playStartMs{0};
std::atomic<uint32_t> playEndMs{0};

uint32_t lastMs = 0;
uint32_t lastFrames = 0;
uint32_t lastBytes = 0;
uint32_t minHeap = UINT32_MAX;

struct Result {
    bool ok;
    uint32_t frames;
    uint32_t elapsedMs;
    uint32_t waits;
    uint32_t silenceFrames;
    uint32_t minFreeHeap;
    uint32_t startupMs;
};

// Only 8 RGB565 rows, instead of an entire 40 KiB RGB565 framebuffer.
static uint16_t strip[WIDTH * STRIP_ROWS];
static VideoFrame frameToDraw;
static VideoFrame frameToSend;
static const int16_t zeros[SILENCE_CHUNK * CHANNELS] = {};

void fatal(const char* message) {
    Serial.println(message);
    Serial.printf("Free heap: %u | Largest block: %u\n",
                  ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    for (;;) delay(1000);
}

void checkI2S(esp_err_t err, const char* stage) {
    if (err != ESP_OK) {
        Serial.printf("%s: %s (%d)\n", stage, esp_err_to_name(err), int(err));
        fatal("I2S initialization failed");
    }
}

void initDisplay() {
    SPI.begin(TFT_SCLK, -1, TFT_MOSI, TFT_CS);
    tft.initR(INITR_BLACKTAB);
    tft.setRotation(1);
    tft.setSPISpeed(TFT_SPI_HZ);
    tft.fillScreen(ST77XX_BLACK);
}

void connectWiFi() {
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(true); // retain the previously working setting
    WiFi.begin(SSID, PASSWORD);
    Serial.printf("Connecting to %s\n", SSID);
    uint32_t started = millis();
    while (WiFi.status() != WL_CONNECTED) {
        Serial.printf("WiFi status: %d\n", int(WiFi.status()));
        if (millis() - started >= 30000) fatal("WiFi connection timeout");
        delay(1000);
    }
    Serial.print("WiFi connected! IP: ");
    Serial.println(WiFi.localIP());
    Serial.printf("RSSI: %d dBm\n", WiFi.RSSI());
}

void initI2S() {
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.dma_desc_num = 6;
    chan.dma_frame_num = 256;
    chan.auto_clear = true;
    checkI2S(i2s_new_channel(&chan, &tx, nullptr), "i2s_new_channel");

    i2s_std_config_t config = {};
    i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE);
    i2s_std_slot_config_t slot =
        I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                           I2S_SLOT_MODE_STEREO);
    config.clk_cfg = clk;
    config.slot_cfg = slot;
    config.gpio_cfg.mclk = static_cast<gpio_num_t>(I2S_GPIO_UNUSED);
    config.gpio_cfg.bclk = I2S_BCK;
    config.gpio_cfg.ws = I2S_WS;
    config.gpio_cfg.dout = I2S_DOUT;
    config.gpio_cfg.din = static_cast<gpio_num_t>(I2S_GPIO_UNUSED);
    checkI2S(i2s_channel_init_std_mode(tx, &config), "i2s_channel_init_std_mode");
    // Enabled only by the audio task, once prebuffering has completed.
}

void sampleHeap() {
    uint32_t heap = ESP.getFreeHeap();
    if (heap < minHeap) minHeap = heap;
}

void resetStats() {
    framesDrawn.store(0);
    audioWaits.store(0);
    audioPackets.store(0);
    bytesReceived.store(0);
    audioFailed.store(false);
    gapFrames.store(0);
    playStartMs.store(0);
    playEndMs.store(0);
    lastMs = millis();
    lastFrames = 0;
    lastBytes = 0;
    minHeap = UINT32_MAX;
}

void reportStats() {
    const uint32_t now = millis();
    const uint32_t elapsed = now - lastMs;
    if (elapsed < 1000) return;
    sampleHeap();

    const uint32_t frames = framesDrawn.load();
    const uint32_t bytes = bytesReceived.load();
    const float fps = (frames - lastFrames) * 1000.0f / elapsed;
    const float kbps = (bytes - lastBytes) * 1.0f / elapsed;
    Serial.printf("FPS: %.2f | Buffered: %u | Waits: %u | Gap: %.1f ms | "
                  "Net: %.1f kB/s | Heap: %u | RSSI: %d dBm\n",
                  fps, unsigned(uxQueueMessagesWaiting(readyQueue)),
                  unsigned(audioWaits.load()),
                  gapFrames.load() * 1000.0 / SAMPLE_RATE, kbps,
                  ESP.getFreeHeap(), WiFi.RSSI());
    lastMs = now;
    lastFrames = frames;
    lastBytes = bytes;
}

// Read exactly 'size' bytes, even when TCP delivers them in small chunks.
// The timeout measures lack of progress, rather than total packet time.
bool readExact(Client& client, uint8_t* dst, size_t size) {
    size_t received = 0;
    uint32_t lastData = millis();
    while (received < size) {
        if (audioFailed.load()) return false;
        int available = client.available();
        if (available > 0) {
            size_t remaining = size - received;
            size_t chunk = static_cast<size_t>(available);
            if (chunk > remaining) chunk = remaining;
            int n = client.read(dst + received, chunk);
            if (n > 0) {
                received += static_cast<size_t>(n);
                bytesReceived.fetch_add(static_cast<uint32_t>(n));
                lastData = millis();
                continue;
            }
        }
        // Check EOF after trying to consume already buffered bytes.
        if (!client.connected() && client.available() <= 0) {
            Serial.printf("TCP disconnected: %u/%u bytes, WiFi=%d\n",
                          unsigned(received), unsigned(size), int(WiFi.status()));
            return false;
        }
        if (millis() - lastData >= READ_TIMEOUT_MS) {
            Serial.printf("TCP read timeout: %u/%u bytes, heap=%u, RSSI=%d\n",
                          unsigned(received), unsigned(size),
                          ESP.getFreeHeap(), WiFi.RSSI());
            return false;
        }
        reportStats();
        vTaskDelay(1);
    }
    return true;
}

bool writeAudio(const int16_t* data, size_t frames) {
    const uint8_t* src = reinterpret_cast<const uint8_t*>(data);
    size_t remaining = frames * CHANNELS * sizeof(int16_t);
    while (remaining > 0) {
        size_t written = 0;
        esp_err_t err = i2s_channel_write(tx, src, remaining, &written, 1000);
        if (err != ESP_OK || written == 0 || written > remaining) {
            Serial.printf("I2S write error: %s, written=%u, remaining=%u\n",
                          esp_err_to_name(err), unsigned(written), unsigned(remaining));
            audioFailed.store(true);
            return false;
        }
        src += written;
        remaining -= written;
    }
    return true;
}

bool writeSilence(size_t frames) {
    while (frames > 0) {
        const size_t count = frames > SILENCE_CHUNK ? SILENCE_CHUNK : frames;
        if (!writeAudio(zeros, count)) return false;
        frames -= count;
    }
    return true;
}

void applyFade(Packet* p, uint32_t& fadePosition) {
    constexpr uint32_t total = SAMPLE_RATE * FADE_MS / 1000;
    for (size_t i = 0; i < AUDIO_FRAMES && fadePosition < total;
         ++i, ++fadePosition) {
        int32_t gain = static_cast<int32_t>(fadePosition);
        p->audio[2 * i] =
            int16_t(int32_t(p->audio[2 * i]) * gain / int32_t(total));
        p->audio[2 * i + 1] =
            int16_t(int32_t(p->audio[2 * i + 1]) * gain / int32_t(total));
    }
}

void audioTask(void*) {
    // Persistent worker: each test starts with an empty set of queues.
    for (;;) {
        xSemaphoreTake(startSignal, portMAX_DELAY);
        Packet* p = nullptr;
        xQueueReceive(readyQueue, &p, portMAX_DELAY);

        bool enabled = false;
        if (p != nullptr) {
            esp_err_t err = i2s_channel_enable(tx);
            if (err != ESP_OK) {
                Serial.printf("I2S enable failed: %s\n", esp_err_to_name(err));
                audioFailed.store(true);
            } else {
                enabled = true;
                writeSilence(SAMPLE_RATE * SILENCE_MS / 1000);
            }
            playStartMs.store(millis());
        }

        uint32_t fadePosition = 0;
        while (p != nullptr) {
            if (!audioFailed.load()) {
                applyFade(p, fadePosition);
                if (writeAudio(p->audio, AUDIO_FRAMES)) {
                    frameToSend.end = false;
                    memcpy(frameToSend.bits, p->video, VIDEO_SIZE);
                    xQueueOverwrite(videoQueue, &frameToSend);
                    audioPackets.fetch_add(1);
                }
            }
            xQueueSend(freeQueue, &p, portMAX_DELAY);

            bool waiting = false;
            while (xQueueReceive(readyQueue, &p, 0) != pdTRUE) {
                if (!waiting && !audioFailed.load()) {
                    audioWaits.fetch_add(1);
                    waiting = true;
                }
                if (!audioFailed.load()) {
                    if (writeSilence(SILENCE_CHUNK)) {
                        gapFrames.fetch_add(SILENCE_CHUNK);
                    }
                } else {
                    vTaskDelay(1);
                }
            }
        }

        if (playStartMs.load() != 0) playEndMs.store(millis());
        if (enabled && !audioFailed.load()) writeSilence(SAMPLE_RATE / 10);
        if (enabled) {
            esp_err_t err = i2s_channel_disable(tx);
            if (err != ESP_OK) {
                Serial.printf("I2S disable failed: %s\n", esp_err_to_name(err));
                audioFailed.store(true);
            }
        }
        // End marker is sent (not overwritten) after the last real frame.
        // This lets the video worker finish before the next test resets stats.
        frameToSend.end = true;
        xQueueSend(videoQueue, &frameToSend, portMAX_DELAY);
        xSemaphoreGive(doneSignal);
    }
}

void drawFrame(const VideoFrame& frame) {
    tft.startWrite();
    tft.setAddrWindow(0, 0, WIDTH, HEIGHT);
    for (size_t y = 0; y < HEIGHT; y += STRIP_ROWS) {
        const uint8_t* input = frame.bits + y * (WIDTH / 8);
        uint16_t* output = strip;
        for (size_t j = 0; j < WIDTH * STRIP_ROWS / 8; ++j) {
            const uint8_t bits = input[j];
            for (int bit = 7; bit >= 0; --bit) {
                *output++ = (bits & (1u << bit)) ? ST77XX_WHITE : ST77XX_BLACK;
            }
        }
        tft.writePixels(strip, WIDTH * STRIP_ROWS, true);
    }
    tft.endWrite();
}

void videoTask(void*) {
    for (;;) {
        if (xQueueReceive(videoQueue, &frameToDraw, portMAX_DELAY) == pdTRUE) {
            if (frameToDraw.end) {
                xSemaphoreGive(videoDoneSignal);
            } else {
                drawFrame(frameToDraw);
                framesDrawn.fetch_add(1);
            }
        }
    }
}

bool streamMovie(size_t prebuffer, uint32_t& startupMs) {
    WiFiClient client;
    HTTPClient http;
    http.useHTTP10(true);
    http.setConnectTimeout(READ_TIMEOUT_MS);
    http.setTimeout(READ_TIMEOUT_MS);
    const uint32_t requestedAt = millis();

    if (!http.begin(client, AV_URL)) {
        Serial.println("HTTP begin failed");
        return false;
    }
    const int status = http.GET();
    sampleHeap();
    Serial.printf("HTTP status: %d | Heap: %u\n", status, ESP.getFreeHeap());
    if (status != HTTP_CODE_OK) {
        Serial.println("HTTP request failed; check the URL and server");
        http.end();
        return false;
    }

    const int length = http.getSize();
    auto* stream = http.getStreamPtr();
    const size_t expectedSize = TEST_PACKETS * PACKET_SIZE;
    if (length != static_cast<int>(expectedSize) || stream == nullptr) {
        Serial.printf("Wrong test file size: %d; expected %u bytes\n",
                      length, unsigned(expectedSize));
        http.end();
        return false;
    }

    bool ok = true;
    bool started = false;
    uint32_t queued = 0;

    while (ok && queued < TEST_PACKETS && !audioFailed.load()) {
        Packet* p = nullptr;
        while (xQueueReceive(freeQueue, &p, pdMS_TO_TICKS(50)) != pdTRUE) {
            reportStats();
            if (audioFailed.load()) break;
        }
        if (audioFailed.load()) {
            if (p) xQueueSend(freeQueue, &p, portMAX_DELAY);
            ok = false;
            break;
        }
        if (!readExact(*stream, reinterpret_cast<uint8_t*>(p), PACKET_SIZE)) {
            xQueueSend(freeQueue, &p, portMAX_DELAY);
            Serial.printf("Read failed at packet %u/%u\n",
                          unsigned(queued + 1), unsigned(TEST_PACKETS));
            ok = false;
            break;
        }
        xQueueSend(readyQueue, &p, portMAX_DELAY);
        ++queued;
        if (!started && queued >= prebuffer) {
            started = true;
            startupMs = millis() - requestedAt;
            Serial.printf("Prebuffer ready: %u packets in %u ms\n",
                          unsigned(queued), unsigned(startupMs));
            xSemaphoreGive(startSignal);
        }
        reportStats();
    }

    // One extra queue slot is reserved for the end marker.
    Packet* end = nullptr;
    xQueueSend(readyQueue, &end, portMAX_DELAY);
    if (!started) xSemaphoreGive(startSignal);

    http.end();
    while (xSemaphoreTake(doneSignal, pdMS_TO_TICKS(100)) != pdTRUE) {
        reportStats();
    }
    while (xSemaphoreTake(videoDoneSignal, pdMS_TO_TICKS(100)) != pdTRUE) {
        reportStats();
    }
    return ok && queued == TEST_PACKETS && audioPackets.load() == TEST_PACKETS
           && !audioFailed.load();
}

Result runTrial(const Preset& preset) {
    resetStats();
    Result result = {};
    Serial.printf("\n----- TEST %s | pool=%u | prebuffer=%u -----\n",
                  preset.name, unsigned(preset.pool), unsigned(preset.prebuffer));

    Packet* pool[MAX_POOL] = {};
    size_t allocated = 0;
    for (; allocated < preset.pool; ++allocated) {
        pool[allocated] = static_cast<Packet*>(malloc(sizeof(Packet)));
        if (!pool[allocated]) break;
        Packet* p = pool[allocated];
        xQueueSend(freeQueue, &p, portMAX_DELAY);
    }
    sampleHeap();
    Serial.printf("Allocated %u/%u | Heap: %u | Largest block: %u\n",
                  unsigned(allocated), unsigned(preset.pool),
                  ESP.getFreeHeap(), ESP.getMaxAllocHeap());

    uint32_t startupMs = 0;
    if (allocated == preset.pool) {
        result.ok = streamMovie(preset.prebuffer, startupMs);
    } else {
        Serial.println("Not enough memory for this preset");
    }
    // Both workers have confirmed completion if streaming started.
    const uint32_t from = playStartMs.load();
    const uint32_t to = playEndMs.load();
    result.elapsedMs = from && to ? to - from : 0;
    result.frames = framesDrawn.load();
    result.waits = audioWaits.load();
    result.silenceFrames = gapFrames.load();
    result.minFreeHeap = minHeap;
    result.startupMs = startupMs;
    if (result.elapsedMs == 0) result.ok = false;

    const float effectiveFps = result.elapsedMs ?
        result.frames * 1000.0f / result.elapsedMs : 0.0f;
    Serial.printf("RESULT %s: %s | frames=%u/%u | FPS=%.2f | waits=%u | "
                  "gap=%.1f ms | heap_min_sampled=%u | prebuffer_ms=%u\n",
                  preset.name, result.ok ? "PASS" : "FAIL",
                  unsigned(result.frames), unsigned(TEST_PACKETS), effectiveFps,
                  unsigned(result.waits),
                  result.silenceFrames * 1000.0 / SAMPLE_RATE,
                  unsigned(result.minFreeHeap), unsigned(result.startupMs));

    // No active task holds these packets after both completion markers.
    xQueueReset(freeQueue);
    xQueueReset(readyQueue);
    for (size_t i = 0; i < allocated; ++i) free(pool[i]);
    return result;
}

struct Totals {
    uint32_t passes;
    uint32_t frames;
    uint32_t elapsedMs;
    uint32_t waits;
    uint32_t gapFrames;
    uint32_t minFreeHeap;
    uint32_t startupMs;
};

void benchmarkTask(void*) {
    Totals totals[PRESET_COUNT] = {};
    for (size_t i = 0; i < PRESET_COUNT; ++i) totals[i].minFreeHeap = UINT32_MAX;

    constexpr size_t trialCount = sizeof(TRIAL_ORDER) / sizeof(TRIAL_ORDER[0]);
    for (size_t trial = 0; trial < trialCount; ++trial) {
        const size_t index = TRIAL_ORDER[trial];
        Serial.printf("\nTRIAL %u/%u\n", unsigned(trial + 1), unsigned(trialCount));
        Result r = runTrial(PRESETS[index]);
        Totals& t = totals[index];
        // Failed tests are excluded from FPS/gap aggregates and cannot win.
        if (r.ok) {
            ++t.passes;
            t.frames += r.frames;
            t.elapsedMs += r.elapsedMs;
            t.waits += r.waits;
            t.gapFrames += r.silenceFrames;
            t.startupMs += r.startupMs;
            if (r.minFreeHeap < t.minFreeHeap) t.minFreeHeap = r.minFreeHeap;
        }
        delay(1500);
    }

    Serial.println("\n========== BENCHMARK SUMMARY ==========");
    Serial.println("Preset | Pool | Prebuffer | Pass | FPS | Waits | Gap ms | Min heap | Avg prebuffer ms");
    int best = -1;
    for (size_t i = 0; i < PRESET_COUNT; ++i) {
        const Totals& t = totals[i];
        const float fps = t.elapsedMs ? t.frames * 1000.0f / t.elapsedMs : 0.0f;
        const double gapMs = t.gapFrames * 1000.0 / SAMPLE_RATE;
        Serial.printf("%s | %u | %u | %u/2 | %.2f | %u | %.1f | %u | %u\n",
                      PRESETS[i].name, unsigned(PRESETS[i].pool),
                      unsigned(PRESETS[i].prebuffer), unsigned(t.passes),
                      fps, unsigned(t.waits), gapMs,
                      unsigned(t.passes ? t.minFreeHeap : 0),
                      unsigned(t.passes ? t.startupMs / t.passes : 0));
        if (t.passes != 2) continue;
        if (best < 0) {
            best = static_cast<int>(i);
            continue;
        }
        const Totals& b = totals[best];
        const float bestFps = b.elapsedMs ? b.frames * 1000.0f / b.elapsedMs : 0.0f;
        // Quality first: fewer inserted silence samples, then more rendered
        // frames (allow a 0.2 FPS tolerance), then more remaining memory.
        if (t.gapFrames < b.gapFrames ||
            (t.gapFrames == b.gapFrames &&
             (fps > bestFps + 0.2f ||
              ((fps <= bestFps + 0.2f && fps >= bestFps - 0.2f) &&
               t.minFreeHeap > b.minFreeHeap)))) {
            best = static_cast<int>(i);
        }
    }
    if (best >= 0) {
        Serial.printf("WINNER: %s | POOL_SIZE=%u | PREBUFFER=%u\n",
                      PRESETS[best].name, unsigned(PRESETS[best].pool),
                      unsigned(PRESETS[best].prebuffer));
    } else {
        Serial.println("NO WINNER: no preset completed both runs");
    }
    Serial.println("Benchmark finished. Press EN/RESET to run again.");
    vTaskDelete(nullptr);
}

void setup() {
    Serial.begin(115200);
    delay(300);
    initDisplay();
    connectWiFi();
    initI2S();

    freeQueue = xQueueCreate(MAX_POOL, sizeof(Packet*));
    readyQueue = xQueueCreate(MAX_POOL + 1, sizeof(Packet*));
    videoQueue = xQueueCreate(1, sizeof(VideoFrame));
    startSignal = xSemaphoreCreateBinary();
    doneSignal = xSemaphoreCreateBinary();
    videoDoneSignal = xSemaphoreCreateBinary();
    if (!freeQueue || !readyQueue || !videoQueue || !startSignal || !doneSignal ||
        !videoDoneSignal) fatal("Queue allocation failed");

    if (xTaskCreatePinnedToCore(audioTask, "Audio", 4096, nullptr, 3,
                                nullptr, 1) != pdPASS) {
        fatal("Audio task creation failed");
    }
    if (xTaskCreatePinnedToCore(videoTask, "Video", 4096, nullptr, 2,
                                nullptr, 1) != pdPASS) {
        fatal("Video task creation failed");
    }
    if (xTaskCreatePinnedToCore(benchmarkTask, "Network", 6144, nullptr, 2,
                                nullptr, 0) != pdPASS) {
        fatal("Network task creation failed");
    }
}

void loop() {
    delay(1000);
}
