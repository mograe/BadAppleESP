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

constexpr int MAX_POOL = 8;
constexpr int TEST_SECONDS = 30;
constexpr int TEST_PACKETS = FPS * TEST_SECONDS;
constexpr int DMA_FRAMES = 245;  // unchanged from the working version
constexpr int TRIAL_ORDER[] = {0, 1, 2, 2, 1, 0};

struct Preset {
    const char* name;
    int pool;
    int prebuffer;
    int dmaDesc;
    int spiMHz;
    int renderMode;
};

const Preset RENDER_PRESETS[] = {
    {"R1 Original full", 8, 6, 6, 24, 0},
    {"R2 Fast full", 8, 6, 6, 24, 1},
    {"R3 Fast strips", 8, 6, 6, 24, 2}
};

constexpr int STRIP_ROWS = 8;
static_assert(WIDTH % 8 == 0 && HEIGHT % STRIP_ROWS == 0,
              "Invalid monochrome/strip geometry");

constexpr int FADE_SAMPLES =
    SAMPLE_RATE * FADE_MS / 1000;

const char* SSID = AV_WIFI_SSID;
const char* PASSWORD = AV_WIFI_PASSWORD;
const char* AV_URL = AV_BASE_URL "/" AV_BENCHMARK_FILE;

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

// Only allocate the render memory required by the current preset.
std::atomic<uint16_t*> renderPixels{nullptr};
std::atomic<int> renderMode{0};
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

// Restore the winning audio/DMA settings on every SPI trial.
bool initI2S(int dmaDesc) {
    tx = nullptr;
    i2s_chan_config_t channel =
        I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_desc_num = dmaDesc;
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

void deinitI2S() {
    if (tx == nullptr) return;
    if (i2s_channel_disable(tx) != ESP_OK) fatal("I2S disable failed");
    if (i2s_del_channel(tx) != ESP_OK) fatal("I2S cleanup failed");
    tx = nullptr;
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

size_t renderBufferBytes(int mode) {
    const size_t rows = mode == 2 ? STRIP_ROWS : HEIGHT;
    return WIDTH * rows * sizeof(uint16_t);
}

void drawFrame(const uint8_t* frame) {
    uint16_t* pixels = renderPixels.load();
    const int mode = renderMode.load();

    // R1: exactly the saved original per-pixel conversion and bitmap call.
    if (mode == 0) {
        for (int i = 0; i < WIDTH * HEIGHT; ++i) {
            bool white = frame[i / 8] & (0x80 >> (i % 8));
            pixels[i] = white ? ST77XX_WHITE : ST77XX_BLACK;
        }
        tft.drawRGBBitmap(0, 0, pixels, WIDTH, HEIGHT);
        return;
    }

    // Only black (0x0000) and white (0xFFFF) are used. Their bytes are
    // identical, so data is already valid in either byte order.
    // The true bigEndian flag requests raw bytes instead of swapping.
    if (mode == 1) {
        expandMonochrome(frame, VIDEO_SIZE, pixels);
        tft.startWrite();
        tft.setAddrWindow(0, 0, WIDTH, HEIGHT);
        tft.writePixels(pixels, WIDTH * HEIGHT, true, true);
        tft.endWrite();
        return;
    }

    // R3: same fast expansion, but just 8 RGB565 rows in RAM at a time.
    // One address window/transaction is used for the entire frame.
    tft.startWrite();
    tft.setAddrWindow(0, 0, WIDTH, HEIGHT);
    for (int y = 0; y < HEIGHT; y += STRIP_ROWS) {
        const uint8_t* src = frame + y * (WIDTH / 8);
        expandMonochrome(src, WIDTH * STRIP_ROWS / 8, pixels);
        tft.writePixels(pixels, WIDTH * STRIP_ROWS, true, true);
    }
    tft.endWrite();
}

// Same Core 0 video task, with selectable rendering method.
void videoTask(void*) {
    static VideoFrame frame;
    uint32_t frames = 0;
    uint32_t lastReport = millis();
    while (true) {
        if (xQueueReceive(videoQueue, &frame, portMAX_DELAY) == pdTRUE) {
            if (frame.end) {
                frames = 0;
                lastReport = millis();
                xSemaphoreGive(videoDoneSignal);
                continue;
            }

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
bool playTest(int prebuffer, uint32_t& startupMs) {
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
    constexpr int expectedSize = TEST_PACKETS * packetSize;

    if (!stream || remaining != expectedSize) {
        Serial.printf("Invalid test file: %d bytes; expected %d\n", remaining, expectedSize);
        http.end();
        return false;
    }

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

        if (!started && buffered >= prebuffer) {
            started = true;
            startupMs = millis() - requestedAt;
            xSemaphoreGive(startSignal);
            Serial.printf("Playback started | Prebuffer: %u ms\n", unsigned(startupMs));
        }
        sampleHeap();
    }

    Packet* end = nullptr;
    xQueueSend(readyQueue, &end, portMAX_DELAY);
    if (!started) xSemaphoreGive(startSignal);

    http.end();
    xSemaphoreTake(doneSignal, portMAX_DELAY);
    xSemaphoreTake(videoDoneSignal, portMAX_DELAY);
    return ok && remaining == 0 && audioPackets.load() == TEST_PACKETS &&
           i2sErrors.load() == 0;
}

struct Result {
    bool pass;
    uint32_t frames;
    uint32_t drawUs;
    uint32_t maxDrawUs;
    uint32_t elapsedUs;
    uint32_t extraUs;
    uint32_t waits;
    uint32_t waitUs;
    uint32_t maxWaitUs;
    uint32_t minHeap;
    uint32_t startupMs;
};

Result runTrial(const Preset& p) {
    resetMetrics();
    Result r = {};
    // Previous trial's video worker has acknowledged its end marker.
    // The screen is idle here, so changing the SPI setting is safe.
    tft.setSPISpeed(uint32_t(p.spiMHz) * 1000000UL);
    Serial.printf("\n----- %s | SPI=%d MHz | pool=%d | prebuffer=%d | DMA=%dx%d -----\n",
                  p.name, p.spiMHz, p.pool, p.prebuffer, p.dmaDesc, DMA_FRAMES);
    Serial.printf("Nominal DMA capacity: %.1f ms | RSSI: %d dBm\n",
                  p.dmaDesc * DMA_FRAMES * 1000.0 / SAMPLE_RATE, WiFi.RSSI());

    Packet* pool[MAX_POOL] = {};
    int allocated = 0;
    uint32_t startupMs = 0;
    size_t pixelBytes = renderBufferBytes(p.renderMode);
    uint16_t* pixelMemory = static_cast<uint16_t*>(malloc(pixelBytes));
    renderPixels.store(pixelMemory);
    renderMode.store(p.renderMode);
    sampleHeap(true);
    Serial.printf("Render buffer: %u bytes | Allocated: %s\n",
                  unsigned(pixelBytes), pixelMemory ? "yes" : "no");
    if (!pixelMemory) {
        Serial.println("Not enough memory for this renderer");
    } else if (initI2S(p.dmaDesc)) {
        sampleHeap(true);
        for (; allocated < p.pool; ++allocated) {
            pool[allocated] = static_cast<Packet*>(malloc(sizeof(Packet)));
            if (!pool[allocated]) break;
            xQueueSend(freeQueue, &pool[allocated], portMAX_DELAY);
        }
        sampleHeap(true);
        Serial.printf("Packet buffers: %d/%d | Heap: %u | Largest block: %u\n",
                      allocated, p.pool, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
        if (allocated == p.pool) {
            r.pass = playTest(p.prebuffer, startupMs);
        } else {
            Serial.println("Not enough memory for this preset");
        }
        // Both workers have confirmed completion if streaming started.
        deinitI2S();
    }

    r.frames = shownFrames.load();
    r.drawUs = drawTimeUs.load();
    r.maxDrawUs = maxDrawUs.load();
    r.elapsedUs = mediaElapsedUs.load();
    constexpr uint32_t nominalUs = TEST_SECONDS * 1000000u;
    r.extraUs = r.elapsedUs > nominalUs ? r.elapsedUs - nominalUs : 0;
    r.waits = audioWaits.load();
    r.waitUs = totalWaitUs.load();
    r.maxWaitUs = maxWaitUs.load();
    r.minHeap = minHeap;
    r.startupMs = startupMs;
    if (r.elapsedUs == 0) r.pass = false;

    const float fps = r.elapsedUs ? r.frames * 1000000.0f / r.elapsedUs : 0.0f;
    Serial.printf("RESULT %s: %s | Frames=%u/%d | FPS=%.2f | waits=%u | "
                  "wait_ms=%.1f | max_wait_ms=%.1f | extra_ms=%.1f | "
                  "heap_min_sampled=%u | prebuffer_ms=%u | I2S errors=%u\n",
                  p.name, r.pass ? "PASS" : "FAIL", unsigned(r.frames), TEST_PACKETS,
                  fps, unsigned(r.waits), r.waitUs / 1000.0, r.maxWaitUs / 1000.0,
                  r.extraUs / 1000.0, unsigned(r.minHeap), unsigned(r.startupMs),
                  unsigned(i2sErrors.load()));

    Serial.printf("Draw avg: %.2f ms | Draw max: %.2f ms | Dropped frames: %u\n",
                  r.frames ? r.drawUs / (1000.0 * r.frames) : 0.0,
                  r.maxDrawUs / 1000.0,
                  unsigned(r.frames < TEST_PACKETS ? TEST_PACKETS - r.frames : 0));
    xQueueReset(freeQueue);
    xQueueReset(readyQueue);
    for (int i = 0; i < allocated; ++i) free(pool[i]);
    // Both workers have confirmed completion (or streaming was never started).
    renderPixels.store(nullptr);
    free(pixelMemory);
    return r;
}

struct Totals {
    uint32_t passes;
    uint32_t frames;
    uint64_t drawUs;
    uint32_t maxDrawUs;
    uint64_t elapsedUs;
    uint64_t extraUs;
    uint64_t waitUs;
    uint32_t waits;
    uint32_t maxWaitUs;
    uint32_t minHeap;
    uint32_t startupMs;
};

// Audio first: near-real-time playback, then zero queue waits, then
// duration of waits; only then compare video. The measured queue waits
// are not direct DAC underrun measurements.
bool better(const Totals& a, const Totals& b) {
    constexpr uint32_t EXTRA_TOLERANCE_US = 100000;
    if (a.extraUs + EXTRA_TOLERANCE_US < b.extraUs) return true;
    if (b.extraUs + EXTRA_TOLERANCE_US < a.extraUs) return false;
    if ((a.waits == 0) != (b.waits == 0)) return a.waits == 0;
    constexpr uint32_t WAIT_TOLERANCE_US = 10000;
    if (a.waitUs + WAIT_TOLERANCE_US < b.waitUs) return true;
    if (b.waitUs + WAIT_TOLERANCE_US < a.waitUs) return false;
    if (a.maxWaitUs + WAIT_TOLERANCE_US < b.maxWaitUs) return true;
    if (b.maxWaitUs + WAIT_TOLERANCE_US < a.maxWaitUs) return false;
    if (a.frames > b.frames + 2) return true;
    if (b.frames > a.frames + 2) return false;
    return a.minHeap > b.minHeap;
}

int runPhase(const char* title, const Preset* presets) {
    Totals total[3] = {};
    for (int i = 0; i < 3; ++i) total[i].minHeap = UINT32_MAX;

    Serial.printf("\n========== %s ==========\n", title);
    for (int trial = 0; trial < 6; ++trial) {
        const int index = TRIAL_ORDER[trial];
        Serial.printf("\nTRIAL %d/6\n", trial + 1);
        Result r = runTrial(presets[index]);
        if (r.pass) {
            Totals& t = total[index];
            ++t.passes;
            t.frames += r.frames;
            t.drawUs += r.drawUs;
            if (r.maxDrawUs > t.maxDrawUs) t.maxDrawUs = r.maxDrawUs;
            t.elapsedUs += r.elapsedUs;
            t.extraUs += r.extraUs;
            t.waitUs += r.waitUs;
            t.waits += r.waits;
            if (r.maxWaitUs > t.maxWaitUs) t.maxWaitUs = r.maxWaitUs;
            if (r.minHeap < t.minHeap) t.minHeap = r.minHeap;
            t.startupMs += r.startupMs;
        }
        delay(1500);
    }

    Serial.printf("\n========== %s SUMMARY ==========\n", title);
    Serial.println("Preset | Render bytes | Pass | FPS | Dropped | Waits | Wait ms | Max wait ms | Extra ms | Draw avg ms | Draw max ms | Min heap");
    int best = -1;
    for (int i = 0; i < 3; ++i) {
        const Totals& t = total[i];
        double fps = t.elapsedUs ? t.frames * 1000000.0 / t.elapsedUs : 0.0;
        uint32_t expected = t.passes * TEST_PACKETS;
        uint32_t dropped = expected > t.frames ? expected - t.frames : 0;
        Serial.printf("%s | %u | %u/2 | %.2f | %u | %u | %.1f | %.1f | %.1f | %.2f | %.2f | %u\n",
                      presets[i].name, unsigned(renderBufferBytes(presets[i].renderMode)),
                      unsigned(t.passes), fps,
                      unsigned(dropped), unsigned(t.waits), t.waitUs / 1000.0,
                      t.maxWaitUs / 1000.0, t.extraUs / 1000.0,
                      t.frames ? t.drawUs / (1000.0 * t.frames) : 0.0,
                      t.maxDrawUs / 1000.0,
                      unsigned(t.passes ? t.minHeap : 0));
        if (t.passes != 2) continue;
        if (best < 0 || better(t, total[best])) best = i;
    }
    if (best >= 0) {
        Serial.printf("WINNER: %s | RENDER_MODE=%d | TFT_SPI_HZ=%u\n",
                      presets[best].name, presets[best].renderMode,
                      unsigned(presets[best].spiMHz * 1000000UL));
    } else {
        Serial.println("NO WINNER: no preset completed both runs");
    }
    return best;
}

void runBenchmark() {
    runPhase("RENDER BENCHMARK", RENDER_PRESETS);
    Serial.println("Check the display visually for corruption, and listen for audio dropouts.");
    Serial.println("Benchmark complete. Press EN/RESET to run again.");
}

void setup() {
    Serial.begin(115200);
    initDisplay();
    initLookup();
    connectWiFi();

    freeQueue = xQueueCreate(MAX_POOL, sizeof(Packet*));
    readyQueue = xQueueCreate(MAX_POOL + 1, sizeof(Packet*));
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
}

void loop() {
    static bool attempted = false;
    if (!attempted) {
        attempted = true;
        runBenchmark();
    }
    delay(1000);
}
