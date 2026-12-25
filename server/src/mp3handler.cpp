#include "mp3handler.h"
#include "config.h"
#include "relayhandler.h"
#include <LittleFS.h>
#include <Audio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static Audio    audio;
static uint8_t  curVol     = DEFAULT_VOLUME;
static bool     ramping    = false;
static uint32_t rampStart  = 0;
// Only for a PC817C wired to TPA3118 MUTE, not a mechanical relay.
// Trial interval measured from connecttoFS return. 0 disables the guard.
static constexpr uint32_t kStartMuteMs = 60;
static bool startMutePending = false;
static uint32_t startMuteAt = 0;
static uint8_t  loopTrack  = 0;
static uint8_t  loopRemain = 0;

// ── The Audio object is NOT thread-safe ───────────────────────────────────
// It is touched from two Core-1 tasks: audioFeederTask (priority 24, calls
// mp3_loop() every ms) and loopTask (web handlers / scheduler call mp3_play,
// mp3_stop, mp3_setVolume). The priority-24 task can preempt loopTask in the
// middle of connecttoFS()/stopSong() and then run audio.loop() on
// half-initialised decoder state — a classic source of rare heap crashes.
// Every public entry point therefore serialises access through audioMtx.
// FreeRTOS mutexes use priority inheritance, so the feeder blocking here
// briefly boosts loopTask instead of stalling audio.
static SemaphoreHandle_t audioMtx = nullptr;

static inline bool audioLock() {
    return audioMtx && xSemaphoreTake(audioMtx, portMAX_DELAY) == pdTRUE;
}
static inline void audioUnlock() { xSemaphoreGive(audioMtx); }

// ESP32-audioI2S volume 0–21; we use 0–30 externally. VOLUME_LIMIT
// (config.h) scales the whole range down: 30 → VOLUME_LIMIT.
static uint8_t libVolume(uint8_t vol) {
    if (vol > 30) vol = 30;
    return (uint8_t)((uint32_t)vol * VOLUME_LIMIT * 21 / (30 * 30));
}

static void applyVolume() {
    audio.setVolume(libVolume(curVol));
}

static void trackPath(uint8_t track, char (&path)[16]) {
    snprintf(path, sizeof(path), "/%04d.mp3", track);
}

bool mp3_trackExists(uint8_t track) {
    char path[16];
    trackPath(track, path);
    return LittleFS.exists(path);
}

// Caller must hold audioMtx.
static bool _startPlay(uint8_t track) {
    if (audio.isRunning()) audio.stopSong();
    ramping = false;

    char path[16];
    trackPath(track, path);

    if (!LittleFS.exists(path)) {
        // A scheduled gong whose file vanished (e.g. uploadfs with a different
        // data/ set) used to be silence plus one log line. A different gong
        // sound beats no gong at 04:00.
        if (track != DEFAULT_TRACK) {
            char fb[16];
            trackPath(DEFAULT_TRACK, fb);
            if (LittleFS.exists(fb)) {
                logPrintf("[MP3] File not found: %s — playing %s instead\n", path, fb);
                loopTrack = DEFAULT_TRACK;
                memcpy(path, fb, sizeof(path));
            }
        }
        if (!LittleFS.exists(path)) {
            logPrintf("[MP3] File not found: %s\n", path);
            loopRemain = 0;
            return false;
        }
    }

    if (kStartMuteMs) relay_setStartMute(true);
    audio.setVolume(0);
    const bool opened = audio.connecttoFS(LittleFS, path);
    // Also release on open failure or Stop. mp3_loop runs even when idle.
    startMuteAt = millis();
    startMutePending = kStartMuteMs != 0;
    if (opened) {
        ramping   = true;
        rampStart = millis();
        logPrintf("[MP3] Playing: %s\n", path);
        return true;
    }
    logPrintf("[MP3] Failed to start: %s\n", path);
    loopRemain = 0;
    return false;
}

void mp3_setup() {
    logPrintf("[MP3] Initializing I2S (ESP32-audioI2S, MAX98357A)...\n");

    // Mutex is created before any task that could call into this module.
    static StaticSemaphore_t storage;
    audioMtx = xSemaphoreCreateMutexStatic(&storage);
    if (!audioMtx) return;  // mp3_startAudioTask reports the startup failure

    audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
    // MAX98357A играет один канал или (L+R)/2 — смотря по напряжению на SD
    // (резистор на breakout, у клонов бывает разный). Сводим в моно сами,
    // тогда на выходе вся запись при любом выборе канала.
    audio.forceMono(true);
    applyVolume();

    logPrintf("[MP3] Ready — BCLK=%d LRC=%d DOUT=%d volume=%d/30, limit %d/30 (max lib step %d/21)\n",
                  I2S_BCLK, I2S_LRC, I2S_DOUT, curVol, VOLUME_LIMIT, libVolume(30));
}

void mp3_setVolume(uint8_t vol) {
    if (vol > 30) vol = 30;
    if (!audioLock()) return;
    curVol = vol;
    if (!ramping) applyVolume();
    audioUnlock();
    logPrintf("[MP3] Volume = %d/30\n", vol);
}

uint8_t mp3_getVolume() {
    if (!audioLock()) return curVol;
    uint8_t v = curVol;
    audioUnlock();
    return v;
}

// Активная ошибка аудио: последняя попытка запуска не удалась (нет файла или
// декодер не принял трек). Снимается первым успешным стартом.
static bool audioErrorLatched = false;

bool mp3_errorActive() { return audioErrorLatched; }

bool mp3_play(uint8_t track, uint8_t loops) {
    if (loops < 1) loops = 1;
    logPrintf("[MP3] mp3_play track=%d loops=%d\n", track, loops);
    if (!audioLock()) return false;
    loopTrack  = track;
    loopRemain = loops - 1;  // first play counts as one
    const bool started = _startPlay(track);
    audioErrorLatched = !started;
    audioUnlock();
    return started;
}

bool mp3_start(uint8_t track, uint8_t vol, uint8_t loops) {
    mp3_setVolume(vol);
    return mp3_play(track, loops);
}

bool mp3_manualPlay(int track, int vol, int loop) {
    if (!mp3_manualTrackValid(track)) return false;
    // Единственный путь ручного воспроизведения: реле включается заранее и
    // звук ждёт прогрева (или стартует сразу, если реле отключено/уже греется).
    uint32_t tag = 0;
    return relay_play((uint8_t)track, mp3_manualVolume(vol), mp3_manualLoops(loop), &tag, false) ||
           (tag && relay_pendingTag() == tag);
}

void mp3_stop() {
    if (!audioLock()) return;
    if (audio.isRunning()) {
        audio.stopSong();
    }
    ramping    = false;
    loopRemain = 0;
    audioUnlock();
}

void mp3_loop() {
    if (!audioLock()) return;
    audio.loop();
    if (startMutePending && (uint32_t)(millis() - startMuteAt) >= kStartMuteMs) {
        startMutePending = false;
        relay_setStartMute(false);
    }

    // M-2: logPrintf() takes logMtx and writes to Serial — doing that while
    // holding audioMtx established an undocumented lock order
    // (audioMtx -> logMtx -> UART) on the highest-priority task in the
    // system. A congested UART buffer would then block audio decoding
    // indirectly through a lock nobody would think to suspect. Log order:
    // audioMtx is always released BEFORE logMtx is ever taken.
    int pendingLoopLog = -1;

    if (ramping) {
        if (millis() - rampStart >= 40) {
            applyVolume();
            ramping = false;
        }
    } else {
        // Mute only after sustained silence to avoid glitches between DMA
        // chunks. M8: counted mp3_loop() calls, not real time — correct only
        // as long as the feeder task's cadence stays exactly ~1ms (it does
        // today, see audioFeederTask), but that coupling was implicit and
        // silent. millis()-based makes the 20ms threshold explicit and
        // independent of however often this happens to get called.
        static uint32_t idleSinceMs = 0;
        static bool     muted       = false;
        if (audio.isRunning()) {
            idleSinceMs = 0;
            muted       = false;
        } else if (idleSinceMs == 0) {
            idleSinceMs = millis() ? millis() : 1;   // 0 means "not idle yet"
        } else if (millis() - idleSinceMs < 20) {
            // still within the debounce window
        } else {
            // Track finished — check if we need to repeat
            if (loopRemain > 0) {
                loopRemain--;
                idleSinceMs = 0;
                pendingLoopLog = loopRemain;
                _startPlay(loopTrack);
            } else if (!muted) {
                // Low: this branch used to run audio.setVolume(0) on every
                // 1ms feeder tick forever while idle — harmless but pointless.
                audio.setVolume(0);
                muted = true;
            }
        }
    }
    audioUnlock();

    if (pendingLoopLog >= 0) logPrintf("[MP3] Loop repeat — remaining=%d\n", pendingLoopLog);
}

bool mp3_isPlaying() {
    if (!audioLock()) return false;
    bool r = audio.isRunning();
    audioUnlock();
    return r;
}

String mp3_listTracksJSON() {
    String s = "[";
    bool first = true;
    File root = LittleFS.open("/");
    File f = root.openNextFile();
    while (f) {
        String name = f.name();
        int slash = name.lastIndexOf('/');
        if (slash >= 0) name = name.substring(slash + 1);
        if (name.length() == 8 && name.endsWith(".mp3")) {
            bool numeric = true;
            for (int i = 0; i < 4; i++) if (!isDigit(name[i])) { numeric = false; break; }
            if (numeric) {
                if (!first) s += ",";
                s += String(name.substring(0, 4).toInt());
                first = false;
            }
        }
        f = root.openNextFile();
    }
    s += "]";
    return s;
}

// ────────────────────────────────────────────────────────────────
// Dedicated audio feeder task (Core 1, high priority)
// ────────────────────────────────────────────────────────────────
static TaskHandle_t audioTaskHandle = nullptr;

static void audioFeederTask(void*) {
    for (;;) {
        mp3_loop();
        vTaskDelay(pdMS_TO_TICKS(1));  // ~1 kHz feed rate
    }
}

// M-1: configMAX_PRIORITIES-1 (24) sat above every task on Core 1, including
// loopTask (web handlers, scheduler) — mp3_loop() holding audioMtx while a
// priority-24 task preempted everything else starved the HTTP server and
// scheduler down to scraps. Priority 10 is still comfortably above loopTask
// (1); Wi-Fi tasks stay on Core 0.
#define AUDIO_TASK_PRIORITY 10

bool mp3_startAudioTask() {
    if (audioTaskHandle) return true;
    if (!audioMtx) return false;
    // Stack 8192: MP3 decoding happens INSIDE audio.loop() in this library
    // and 4096 was borderline (typical working sizes are 5–8 KB).
    if (xTaskCreatePinnedToCore(audioFeederTask, "audio_feed", 8192, nullptr,
                            AUDIO_TASK_PRIORITY, &audioTaskHandle, 1) != pdPASS) return false;
    logPrintf("[MP3] Audio feeder task started on Core 1 (priority %d)\n", AUDIO_TASK_PRIORITY);
    return true;
}
