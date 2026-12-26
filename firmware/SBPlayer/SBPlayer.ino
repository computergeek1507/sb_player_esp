#include <Arduino.h>
#include <WiFi.h>
#include <WiFiAP.h>
#include <ETH.h>
#include <LittleFS.h>
#include "sd_card.h"
#include <time.h>
#include <esp_sntp.h>
#include "config.h"
#include "fseq.h"
#include "audio.h"
#include "e131.h"
#include "ddp.h"
#include "multisync.h"
#include "oled.h"
#include "rtc.h"
#include "scheduler.h"
#include "sdupdate.h"
#include "webui.h"
#include "sb_discovery.h"
#include "triggers.h"

// ── Globals shared with webui.h ───────────────────────────────────────────────
PlaybackStatus gStatus;
PlayCommand    gPlayCmd;
volatile bool  gPlayCmdPending = false;
volatile bool  gRebootPending  = false;
SdCardFS         SDCard;          // microSD in the NANO's slot (sd_card.h)
volatile uint8_t gSdState        = SD_NO_CARD;
volatile uint8_t gSdFormatState  = SDFMT_IDLE;
char             gSdDeletePath[160] = {0};
volatile bool    gSdDeletePending = false;
char             gSdInstallPath[160] = {0};
volatile bool    gSdInstallPending = false;
volatile bool    gSdInstallOk      = false;

// ── Subsystem objects ─────────────────────────────────────────────────────────
Config              cfg;   // non-static: triggers.h reads cfg.trigger[]/trigPin[]/fppHost directly
static OutputsCfg  outputs;
static FseqPlayer  fseq;
static AudioPlayer audio;
static E131Sender  e131Senders[MAX_E131_OUTPUTS];
static DDPSender   ddpSenders[MAX_DDP_OUTPUTS];
static MultiSync   msync;
static SbDiscovery discovery;      // UDP + mDNS discovery for SB Show Builder
char gDeviceName[33] = "sb-player";
char gMacStr[18]     = {0};

// Test pattern (POST /api/test, webui.h); applied in playbackTask below.
uint8_t  g_testMode          = 0;
uint32_t g_testChannels      = 150;   // default: 50 RGB pixels
int32_t  g_testOutput        = -1;    // -1 = all outputs; else one output's index
char     g_testOutputLabel[40] = {0};
static OledDisplay oled;
static RtcClock    rtcClock;
static Scheduler   scheduler;
static WebUI       webui;

// ── FreeRTOS inter-task signaling ─────────────────────────────────────────────
static QueueHandle_t     seqDoneQueue;
static SemaphoreHandle_t fseqMutex;

// ── Ethernet state ────────────────────────────────────────────────────────────
bool ethConnected    = false;          // has an IP on Ethernet
bool ethLinkUp       = false;          // cable in and the PHY linked
static uint32_t ethLinkUpMs  = 0;      // when the link came up, or DHCP was last restarted
static uint32_t ethDhcpKicks = 0;
static bool servicesStarted = false;

static void _startNetworkServices();  // forward declaration

static void ethEvent(arduino_event_id_t event) {
    switch (event) {
        case ARDUINO_EVENT_ETH_START:
            ETH.setHostname(gDeviceName);
            break;
        case ARDUINO_EVENT_ETH_CONNECTED:
            Serial.println("[ETH] Link up");
            ethLinkUp   = true;
            ethLinkUpMs = millis();
            break;
        case ARDUINO_EVENT_ETH_GOT_IP:
            Serial.printf("[ETH] IP: %s\n", ETH.localIP().toString().c_str());
            ethConnected = true;
            _startNetworkServices();
            break;
        case ARDUINO_EVENT_ETH_DISCONNECTED:
            Serial.println("[ETH] Disconnected");
            ethConnected = false;
            ethLinkUp    = false;
            break;
        case ARDUINO_EVENT_ETH_LOST_IP:
            Serial.println("[ETH] Lost IP");
            ethConnected = false;
            ethLinkUpMs  = millis();      // the DHCP watchdog starts timing again
            break;
        default: break;
    }
}

// ── Network service init (called once Ethernet has an IP) ─────────────────────
static void _startNetworkServices() {
    if (servicesStarted) return;
    servicesStarted = true;

    IPAddress ethIp = ETH.localIP();
    uint8_t   mac[6];
    ETH.macAddress(mac);

    {
        char tz[64];
        effectiveTz(cfg, tz, sizeof(tz));
        configTzTime(tz, cfg.ntpServer);           // daylight saving included
        Serial.printf("[NTP] Syncing from %s, time zone %s\n", cfg.ntpServer, tz);
    }

    // E1.31 outputs
    for (int i = 0; i < outputs.e131Count; i++) {
        E131OutCfg &o = outputs.e131[i];
        if (!o.enabled) continue;
        e131Senders[i].begin(o.universeStart, o.universeSize,
                             o.multicast, o.unicastIp, mac, ethIp);
        Serial.printf("[E1.31] Output %d: universe %d, ch %lu+%lu, %s\n",
                      i, o.universeStart, o.channelStart, o.channelCount,
                      o.multicast ? "multicast" : o.unicastIp);
    }

    // DDP outputs
    for (int i = 0; i < outputs.ddpCount; i++) {
        DDPOutCfg &o = outputs.ddp[i];
        if (!o.enabled) continue;
        ddpSenders[i].begin(o.ip, ethIp);
        Serial.printf("[DDP] Output %d: %s, ch %lu+%lu\n",
                      i, o.ip, o.channelStart, o.channelCount);
    }

    // MultiSync master
    if (cfg.multisyncEnabled) {
        msync.begin(cfg.multisyncPort, ethIp);
        int remotes = msync.setRemotes(cfg.multisyncRemotes);
        if (remotes > 0)       Serial.printf("[MultiSync] Ready, unicast to %d remote(s)\n", remotes);
        else if (remotes == 0) Serial.println("[MultiSync] Ready, broadcast");
        else                   Serial.println("[MultiSync] Bad remote IP list - broadcasting");
    }
}

// ── Playback helpers ──────────────────────────────────────────────────────────
static uint8_t *frameBuf   = nullptr;
static uint32_t frameBufSz = 0;

// Returns false if the sequence could not be opened.
static bool playSequence(const char *path) {
    xSemaphoreTake(fseqMutex, portMAX_DELAY);
    fseq.close();
    char fullPath[140];
    snprintf(fullPath, sizeof(fullPath), "/sequences/%s", path);
    if (!fseq.open(fullPath)) {
        Serial.printf("[FSEQ] Failed to open: %s\n", fullPath);
        xSemaphoreGive(fseqMutex);
        return false;
    }
    if (fseq.channelCount > frameBufSz) {
        free(frameBuf);
        frameBuf   = (uint8_t*)malloc(fseq.channelCount);
        frameBufSz = fseq.channelCount;
    }
    strlcpy(gStatus.seqFile, path, sizeof(gStatus.seqFile));
    gStatus.frameCount = fseq.frameCount;
    gStatus.frame      = 0;
    gStatus.playing    = true;
    xSemaphoreGive(fseqMutex);

    audio.stop();
    if (audio.openForSequence(fseq.mediaFile)) {
        strlcpy(gStatus.audioFile, fseq.mediaFile, sizeof(gStatus.audioFile));
        gStatus.audioPlaying = true;
    } else {
        gStatus.audioFile[0] = 0;
        gStatus.audioPlaying = false;
    }

    if (cfg.multisyncEnabled) msync.sendOpen(path);
    Serial.printf("[Play] %s  ch=%lu  frames=%lu  step=%dms\n",
                  path, fseq.channelCount, fseq.frameCount, fseq.stepTimeMs);
    return true;
}

static void stopPlayback() {
    xSemaphoreTake(fseqMutex, portMAX_DELAY);
    if (gStatus.playing && cfg.multisyncEnabled)
        msync.sendStop(gStatus.seqFile);
    fseq.close();
    gStatus.playing    = false;
    gStatus.frame      = 0;
    gStatus.seqFile[0] = 0;
    xSemaphoreGive(fseqMutex);
    audio.stop();
    gStatus.audioPlaying = false;
}

// ── Test pattern ──────────────────────────────────────────────────────────────
#define TEST_REFRESH_MS 40     // ~25fps, fast enough to animate and to keep a
                                // receiver's own data-timeout from blanking it

// Fills [chStart, chStart+chCount) of a buffer of size n (chCount 0 = to the
// end, same convention as E131Sender/DDPSender::sendFrame), leaving the rest
// at whatever memset() put there (callers start every frame with memset(0)).
static void testFillSolid(uint8_t *buf, uint32_t n, uint32_t chStart, uint32_t chCount,
                           uint8_t r, uint8_t g, uint8_t b) {
    if (chStart >= n) return;
    uint32_t count = (chCount == 0 || chStart + chCount > n) ? (n - chStart) : chCount;
    for (uint32_t c = 0; c + 2 < count; c += 3) {
        buf[chStart + c + 0] = r; buf[chStart + c + 1] = g; buf[chStart + c + 2] = b;
    }
}

// Simple full-saturation HSV -> RGB, same as SBPixel16's.
static void testHsv2rgb(uint8_t h, uint8_t v, uint8_t &r, uint8_t &g, uint8_t &b) {
    uint8_t region = h / 43;
    uint8_t rem    = (uint8_t)((h % 43) * 6);
    uint8_t q = (uint8_t)((uint16_t)v * (255 - rem) >> 8);
    uint8_t t = (uint8_t)((uint16_t)v * rem >> 8);
    switch (region) {
        case 0: r = v; g = t; b = 0; break;
        case 1: r = q; g = v; b = 0; break;
        case 2: r = 0; g = v; b = t; break;
        case 3: r = 0; g = q; b = v; break;
        case 4: r = t; g = 0; b = v; break;
        default:r = v; g = 0; b = q; break;
    }
}

static void testFillRainbow(uint8_t *buf, uint32_t n, uint32_t chStart, uint32_t chCount) {
    static uint8_t hue = 0;
    if (chStart < n) {
        uint32_t count = (chCount == 0 || chStart + chCount > n) ? (n - chStart) : chCount;
        for (uint32_t c = 0; c + 2 < count; c += 3) {
            uint8_t r, g, b;
            testHsv2rgb((uint8_t)(hue + (c / 3) * 8), 200, r, g, b);
            buf[chStart + c + 0] = r; buf[chStart + c + 1] = g; buf[chStart + c + 2] = b;
        }
    }
    hue++;
}

// g_testOutput >= 0 selects one configured output (E1.31 outputs first, then
// DDP, in their configured order - same combined index /api/outputs' arrays
// use) so the pattern only lights that output's channel range; -1 (default)
// fills the whole buffer, i.e. every output at once.
static bool testOutputRange(int32_t outIdx, uint32_t &chStart, uint32_t &chCount,
                             char *label, size_t labelSz) {
    if (outIdx < 0) return false;
    uint32_t idx = 0;
    for (int i = 0; i < outputs.e131Count; i++) {
        if (idx == (uint32_t)outIdx) {
            chStart = outputs.e131[i].channelStart;
            chCount = outputs.e131[i].channelCount;
            if (label) snprintf(label, labelSz, "E1.31 universe %u", outputs.e131[i].universeStart);
            return true;
        }
        idx++;
    }
    for (int i = 0; i < outputs.ddpCount; i++) {
        if (idx == (uint32_t)outIdx) {
            chStart = outputs.ddp[i].channelStart;
            chCount = outputs.ddp[i].channelCount;
            if (label) snprintf(label, labelSz, "DDP %s", outputs.ddp[i].ip);
            return true;
        }
        idx++;
    }
    return false;   // out of range: treat as "nothing selected", stay dark
}

static void applyTestPattern(uint8_t *buf, uint32_t n) {
    memset(buf, 0, n);
    uint32_t chStart = 0, chCount = 0;   // 0,0 = the whole buffer, unless narrowed below
    if (g_testOutput >= 0) {
        if (!testOutputRange(g_testOutput, chStart, chCount, g_testOutputLabel, sizeof(g_testOutputLabel)))
            return;                      // bad/stale output index: nothing to light
    } else {
        g_testOutputLabel[0] = 0;
    }
    switch (g_testMode) {
        case 1: testFillSolid(buf, n, chStart, chCount, 255, 0, 0);     break;
        case 2: testFillSolid(buf, n, chStart, chCount, 0, 255, 0);     break;
        case 3: testFillSolid(buf, n, chStart, chCount, 0, 0, 255);     break;
        case 4: testFillSolid(buf, n, chStart, chCount, 255, 255, 255); break;
        case 5: testFillRainbow(buf, n, chStart, chCount);              break;
        default: break;
    }
}

// ── Playback task (core 0) ────────────────────────────────────────────────────
static void playbackTask(void *) {
    TickType_t lastWake  = xTaskGetTickCount();
    uint8_t  readFails   = 0;      // frame reads in a row that came back short
    uint32_t fpsCounter  = 0;
    uint32_t fpsLastMs   = millis();

    while (true) {
        if (gPlayCmdPending) {
            gPlayCmdPending = false;
            if (gPlayCmd.stop)        stopPlayback();
            else if (gPlayCmd.file[0]) {
                stopPlayback();
                // Missing or unplayable (e.g. deleted from the card): tell loop()
                // so a playlist moves on to its next entry instead of stalling.
                if (!playSequence(gPlayCmd.file)) {
                    uint8_t failed = 2;
                    xQueueSend(seqDoneQueue, &failed, 0);
                }
            }
        }

        if (g_testMode != 0) {
            if (g_testChannels > frameBufSz) {
                free(frameBuf);
                frameBuf   = (uint8_t*)malloc(g_testChannels);
                frameBufSz = g_testChannels;
            }
            if (frameBuf) {
                applyTestPattern(frameBuf, g_testChannels);
                for (int i = 0; i < outputs.e131Count; i++) {
                    E131OutCfg &o = outputs.e131[i];
                    if (o.enabled)
                        e131Senders[i].sendFrame(frameBuf, g_testChannels, o.channelStart, o.channelCount);
                }
                for (int i = 0; i < outputs.ddpCount; i++) {
                    DDPOutCfg &o = outputs.ddp[i];
                    if (o.enabled)
                        ddpSenders[i].sendFrame(frameBuf, g_testChannels, o.channelStart, o.channelCount);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(TEST_REFRESH_MS));
            lastWake = xTaskGetTickCount();
            continue;
        }

        if (!gStatus.playing) {
            vTaskDelay(pdMS_TO_TICKS(10));
            lastWake = xTaskGetTickCount();
            continue;
        }

        xSemaphoreTake(fseqMutex, portMAX_DELAY);
        bool     ok     = fseq.isOpen() && !fseq.atEnd();
        uint32_t stepMs = fseq.stepTimeMs;
        uint32_t frame  = fseq.currentFrame;
        xSemaphoreGive(fseqMutex);

        if (!ok) {
            gStatus.playing = false;
            audio.stop();
            gStatus.audioPlaying = false;
            if (cfg.multisyncEnabled) msync.sendStop(gStatus.seqFile);
            uint8_t done = 1;
            xQueueSend(seqDoneQueue, &done, 0);
            vTaskDelay(pdMS_TO_TICKS(10));
            lastWake = xTaskGetTickCount();
            continue;
        }

        xSemaphoreTake(fseqMutex, portMAX_DELAY);
        bool     frameOk   = fseq.readFrame(frameBuf);
        uint32_t chanCount = fseq.channelCount;
        xSemaphoreGive(fseqMutex);

        if (!frameOk) {
            // A short read: retry the frame on the next tick. Ten in a row
            // means the card stopped returning data, so give up on the
            // sequence and tell loop() (3), which remounts the card.
            if (++readFails >= 10) {
                readFails = 0;
                Serial.printf("[FSEQ] Read failed at frame %lu of %s\n",
                              (unsigned long)frame, gStatus.seqFile);
                gStatus.playing = false;
                audio.stop();
                gStatus.audioPlaying = false;
                if (cfg.multisyncEnabled) msync.sendStop(gStatus.seqFile);
                uint8_t err = 3;
                xQueueSend(seqDoneQueue, &err, 0);
            } else {
                xSemaphoreTake(fseqMutex, portMAX_DELAY);
                fseq.seekToFrame(frame);
                xSemaphoreGive(fseqMutex);
            }
        } else {
            readFails = 0;
            // Send to all enabled E1.31 outputs
            for (int i = 0; i < outputs.e131Count; i++) {
                E131OutCfg &o = outputs.e131[i];
                if (o.enabled)
                    e131Senders[i].sendFrame(frameBuf, chanCount,
                                            o.channelStart, o.channelCount);
            }
            // Send to all enabled DDP outputs
            for (int i = 0; i < outputs.ddpCount; i++) {
                DDPOutCfg &o = outputs.ddp[i];
                if (o.enabled)
                    ddpSenders[i].sendFrame(frameBuf, chanCount,
                                           o.channelStart, o.channelCount);
            }
            if (cfg.multisyncEnabled) msync.sendSync(frame, stepMs, gStatus.seqFile);

            gStatus.frame = frame + 1;
            fpsCounter++;
            uint32_t now = millis();
            if (now - fpsLastMs >= 1000) {
                gStatus.fps = fpsCounter;
                fpsCounter  = 0;
                fpsLastMs   = now;
            }
        }

        vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(stepMs));
    }
}

// ── Audio task (core 1) ───────────────────────────────────────────────────────
static void audioTask(void *) {
    while (true) { audio.loop(); vTaskDelay(1); }
}

// ── Setup ─────────────────────────────────────────────────────────────────────
void setup() {
    Serial.begin(115200);
    delay(500);
    Serial.println("ESP32-P4 SB Player starting");

    if (!LittleFS.begin(true)) Serial.println("[FS] LittleFS mount failed");

    loadConfig(cfg);
    loadOutputs(outputs);
    Serial.printf("[Config] Hostname: %s  E1.31 outputs: %d  DDP outputs: %d\n",
                  cfg.hostname, outputs.e131Count, outputs.ddpCount);

    if (sdMount()) Serial.printf("[SD] %.1f MB\n", SDCard.totalBytes() / 1048576.0);
    else if (gSdState == SD_UNFORMATTED)
        Serial.println("[SD] Card has no FAT filesystem (exFAT?) — format it as FAT32 on the SD Card page");
    else Serial.println("[SD] Mount failed — check card");

    // /littlefs.bin and /firmware.bin on the card (written by the card builder) are
    // flashed here; the device restarts if either was installed.
    applySdUpdates();

    // One-shot import of /outputs.json from the SD card (written by tools/sb_card_builder.py).
    // The file is renamed afterwards so later web UI edits are not overwritten on the next boot.
    if (SDCard.exists("/outputs.json")) {
        File f = SDCard.open("/outputs.json");
        JsonDocument doc;
        bool parsed = f && !deserializeJson(doc, f);
        if (f) f.close();
        if (parsed) {
            outputsFromJson(outputs, doc);
            saveOutputs(outputs);
            SDCard.remove("/outputs.imported.json");
            SDCard.rename("/outputs.json", "/outputs.imported.json");
            Serial.printf("[Config] Imported outputs from SD: %d E1.31, %d DDP\n",
                          outputs.e131Count, outputs.ddpCount);
        } else {
            Serial.println("[Config] SD outputs.json could not be parsed - ignored");
        }
    }

    applyTimeZone(cfg);    // before the RTC sets the clock and the scheduler reads it
    if (cfg.oledEnabled) oled.begin(cfg.oledSda, cfg.oledScl);

    if (cfg.rtcEnabled) {
        // OLED already called Wire.begin(); if OLED is off, start Wire here
        if (!cfg.oledEnabled) Wire.begin(cfg.oledSda, cfg.oledScl);
        if (rtcClock.begin(rtcTypeFromStr(cfg.rtcType), &Wire)) {
            time_t t = rtcClock.getTime();
            if (t) {
                struct timeval tv = { t, 0 };
                settimeofday(&tv, nullptr);
                Serial.println("[RTC] System time set from RTC");
            }
        }
    }

    audio.begin(cfg.i2sBclk, cfg.i2sLrclk, cfg.i2sData, cfg.audioVolume);

    {   // device name and MAC (the chip's base MAC: the same on every interface)
        uint64_t efuse = ESP.getEfuseMac();
        uint8_t mac[6];
        for (int i = 0; i < 6; i++) mac[i] = (efuse >> (8 * i)) & 0xFF;
        if (strcmp(cfg.hostname, "sb-player") == 0 || !cfg.hostname[0])
            sbUniqueName(gDeviceName, sizeof(gDeviceName), "sb-player", mac);
        else
            strlcpy(gDeviceName, cfg.hostname, sizeof(gDeviceName));
        sbMacString(gMacStr, sizeof(gMacStr), mac);
    }

    bool apOk = WiFi.softAP(cfg.apSsid, cfg.apPassword[0] ? cfg.apPassword : nullptr);
    Serial.printf("[WiFi] AP %s: %s  IP: %s\n",
                  apOk ? "OK" : "FAILED",
                  cfg.apSsid, WiFi.softAPIP().toString().c_str());

    if (cfg.ethEnabled) {
        if (cfg.ethStatic) {
            IPAddress ip, gw, sn, dns;
            ip.fromString(cfg.ethIp); gw.fromString(cfg.ethGateway);
            sn.fromString(cfg.ethSubnet); dns.fromString(cfg.ethDns);
            ETH.config(ip, gw, sn, dns);
        }
        Network.onEvent(ethEvent);
        ETH.begin(ETH_PHY_TYPE, cfg.ethPhyAddr, cfg.ethMdcPin, cfg.ethMdioPin,
                  cfg.ethPowerPin, ETH_CLK_MODE);
    } else {
        Serial.println("[ETH] Disabled");
    }

    // Answers on the AP straight away, and on Ethernet once it has an IP.
    discovery.begin("sbplayer", gDeviceName, gMacStr, FW_VERSION, FW_BUILD);

    scheduler.loadSchedule();
    webui.begin(cfg, outputs, scheduler, &rtcClock);
    setupTriggers();

    fseqMutex    = xSemaphoreCreateMutex();
    seqDoneQueue = xQueueCreate(4, sizeof(uint8_t));
    xTaskCreatePinnedToCore(playbackTask, "playback", 8192, nullptr, 5, nullptr, 0);
    xTaskCreatePinnedToCore(audioTask,    "audio",    4096, nullptr, 5, nullptr, 1);

    Serial.println("[SB] Ready");
}

// ── Loop ──────────────────────────────────────────────────────────────────────
static uint32_t lastOledMs    = 0;
static uint32_t lastSchedMs   = 0;
static uint32_t lastWsMs      = 0;
static uint32_t lastRtcSyncMs = 0;
static bool     scheduledPlay = false;
static bool     bootPlay      = false;   // playing scheduler.bootPlaylist (no clock needed)
static bool     bootChecked   = false;
static bool     rtcNtpSynced  = false;

// ── Trigger inputs (see triggers.h) ───────────────────────────────────────────

// Plays over whatever is showing, exactly like POST /api/play (which this is
// the same as): scheduledPlay/bootPlay and the scheduler are left alone, so
// whatever was chaining before resumes on its own once this file ends and the
// playlist/schedule machinery below sees gStatus.playing go false again.
bool startTriggeredPlay(const char *file) {
    strlcpy(gPlayCmd.file, file, sizeof(gPlayCmd.file));
    gPlayCmd.stop   = false;
    gPlayCmdPending = true;
    return true;
}

// Takes over like a schedule window would: loads the named playlist into the
// scheduler and lets the normal nextSequence() chaining in loop() play it, one
// entry per seqDoneQueue "done" event, looping if the playlist says so.
// forgetActive() makes the next checkSchedule() reload the real window's
// playlist fresh, since loadPlaylist() below just overwrote it; clearing
// bootPlay stops the boot playlist from fighting this once it ends.
bool startTriggeredPlaylist(const char *playlistName) {
    if (!scheduler.loadPlaylist(playlistName)) return false;
    const char *first = scheduler.nextSequence();
    if (!first) return false;          // empty playlist
    scheduler.forgetActive();
    scheduledPlay = true;
    bootPlay      = false;
    strlcpy(gPlayCmd.file, first, sizeof(gPlayCmd.file));
    gPlayCmd.stop   = false;
    gPlayCmdPending = true;
    return true;
}

// ── SD card work requested by the web UI (format / delete) ───────────────────
// Runs here, not in the web task: playback must stop first when the file is in
// use, and a format blocks for up to a minute.

// Stop playback and wait (up to 2 s) for the playback task to close its files.
static void stopPlaybackAndWait() {
    gPlayCmd.stop = true;
    gPlayCmd.file[0] = 0;
    gPlayCmdPending = true;
    for (int i = 0; i < 200 && (gPlayCmdPending || gStatus.playing || gStatus.audioPlaying); i++)
        delay(10);
}

static String baseName(const char *p) {
    const char *s = strrchr(p, '/');
    return String(s ? s + 1 : p);
}

// Is [path] open for playback? The playing sequence is /sequences/<seqFile>;
// its audio file name is in audioFile. FatFs must not delete or replace an
// open file.
static bool sdFileInUse(const String &path) {
    return gStatus.playing &&
           ((path == String("/sequences/") + gStatus.seqFile) ||
            (gStatus.audioPlaying && baseName(path.c_str()) == baseName(gStatus.audioFile)));
}

static void sdPendingWork() {
    if (gSdFormatState == SDFMT_RUNNING) {
        stopPlaybackAndWait();
        scheduledPlay = bootPlay = false;      // the card is about to be empty
        Serial.println("[SD] Formatting as FAT32...");
        uint32_t t0 = millis();
        bool ok = sdFormat();
        Serial.printf("[SD] Format %s in %lu ms\n", ok ? "done" : "FAILED", (unsigned long)(millis() - t0));
        gSdFormatState = ok ? SDFMT_OK : SDFMT_FAILED;
    }
    if (gSdInstallPending) {
        // An upload finished (POST /api/files): replace the file with its
        // .part, closing it first if it's playing, as for a delete.
        String path = gSdInstallPath;
        bool inUse  = sdFileInUse(path);
        bool resume = inUse && (scheduledPlay || bootPlay);
        if (inUse) stopPlaybackAndWait();
        String part = path + ".part";
        bool ok = (!SDCard.exists(path) || SDCard.remove(path)) && SDCard.rename(part, path);
        if (!ok) SDCard.remove(part);
        Serial.printf("[SD] Install %s %s\n", path.c_str(), ok ? "done" : "FAILED");
        // A new schedule or playlist takes effect now: reload, and let the
        // schedule check load the active window's playlist again.
        if (ok && (path == "/schedule.json" || path.startsWith("/playlists/"))) {
            scheduler.loadSchedule();
            scheduler.forgetActive();
        }
        gSdInstallOk      = ok;
        gSdInstallPending = false;
        if (resume) {                          // carry on with the playlist
            uint8_t d = 1;
            xQueueSend(seqDoneQueue, &d, 0);
        }
    }
    if (gSdDeletePending) {
        String path = gSdDeletePath;
        bool inUse  = sdFileInUse(path);
        bool resume = inUse && (scheduledPlay || bootPlay);
        if (inUse) stopPlaybackAndWait();
        bool ok = SDCard.remove(path);
        Serial.printf("[SD] Delete %s %s\n", path.c_str(), ok ? "done" : "FAILED");
        gSdDeletePending = false;
        if (resume) {                          // carry on with the playlist
            uint8_t d = 1;
            xQueueSend(seqDoneQueue, &d, 0);
        }
    }
}

// Load the boot playlist and queue its first sequence. Returns false if there is none.
static bool startBootPlaylist() {
    if (!scheduler.bootPlaylist[0] || !scheduler.loadPlaylist(scheduler.bootPlaylist)) return false;
    const char *next = scheduler.nextSequence();
    if (!next) return false;
    strlcpy(gPlayCmd.file, next, sizeof(gPlayCmd.file));
    gPlayCmd.stop   = false;
    gPlayCmdPending = true;
    bootPlay        = true;
    Serial.printf("[Sched] Boot playlist: %s\n", scheduler.bootPlaylist);
    return true;
}

// ── SD card recovery ─────────────────────────────────────────────────────────
// The card is mounted at boot. If it later stops reading back (a glitch, or a
// card that goes bad sitting idle between schedule windows), playback fails
// until it is mounted again: close everything on it, remount, and start the
// schedule over as if just booted. While no card mounts, retry with a backoff.
#define SD_RETRY_MIN_MS    5000u      // remount retries while no card mounts
#define SD_RETRY_MAX_MS    60000u
#define SD_RECOVER_MIN_MS  60000u     // gap between recoveries that didn't help
#define SD_RECOVER_MAX_MS  1800000u

static uint32_t sdRetryAt       = 0;
static uint32_t sdRetryGap      = SD_RETRY_MIN_MS;
static uint32_t sdLastRecoverMs = 0;  // 0: no recovery since the last good sequence
static uint32_t sdRecoverGap    = SD_RECOVER_MIN_MS;
static uint32_t sdRemounts      = 0;
static bool     sdLost          = false;  // a card that worked failed to remount

// The card is mounted again: reload the schedule and start over from it.
static void sdAfterRemount() {
    sdRemounts++;
    Serial.printf("[SD] Remounted (%lu since boot)\n", (unsigned long)sdRemounts);
    sdRetryAt  = 0;
    sdRetryGap = SD_RETRY_MIN_MS;
    sdLost     = false;
    scheduler.loadSchedule();
    scheduler.forgetActive();
    scheduledPlay = bootPlay = false;
    bootChecked   = false;              // loop() reruns the boot-time start
    lastSchedMs   = millis() - 10000;   // and the schedule check, now
}

// Playback failed in a way that points at the card. Remount it. The first time
// runs at once; repeats wait SD_RECOVER_MIN_MS, doubling, until a sequence
// plays through. False if it's too soon or the card isn't mounted to begin with.
static bool sdRecover(const char *why) {
    if (gSdState != SD_OK || gSdFormatState == SDFMT_RUNNING) return false;
    uint32_t now = millis();
    if (sdLastRecoverMs) {
        if (now - sdLastRecoverMs < sdRecoverGap) return false;
        sdRecoverGap = sdRecoverGap * 2 > SD_RECOVER_MAX_MS ? SD_RECOVER_MAX_MS : sdRecoverGap * 2;
    }
    sdLastRecoverMs = now ? now : 1;
    Serial.printf("[SD] %s - remounting the card\n", why);
    stopPlaybackAndWait();
    if (sdRemount()) { sdAfterRemount(); return true; }
    Serial.printf("[SD] Remount failed (%s)\n", sdStateName());
    sdLost    = true;
    sdRetryAt = millis() + sdRetryGap;
    return true;
}

// No card mounted (none at boot, or a remount failed): try again now and then.
// A card with no FAT at boot (exFAT) is left alone; one that worked is retried.
static void sdRetryMount() {
    if (gSdFormatState == SDFMT_RUNNING) return;
    if (gSdState != SD_NO_CARD && !(gSdState == SD_UNFORMATTED && sdLost)) return;
    uint32_t now = millis();
    if (sdRetryAt && (int32_t)(now - sdRetryAt) < 0) return;
    if (sdRemount()) { sdAfterRemount(); return; }
    sdRetryAt  = millis() + sdRetryGap;
    sdRetryGap = sdRetryGap * 2 > SD_RETRY_MAX_MS ? SD_RETRY_MAX_MS : sdRetryGap * 2;
}

// The link is up but DHCP hasn't produced an address in 10 s (seen with the
// cable plugged in after boot): restart the DHCP client, and keep doing so
// every 10 s until an address arrives.
static void ethDhcpWatchdog() {
    if (!cfg.ethEnabled || cfg.ethStatic || !ethLinkUp || ethConnected) return;
    uint32_t now = millis();
    if (now - ethLinkUpMs < 10000) return;
    ethLinkUpMs = now;
    esp_netif_t *nif = ETH.netif();
    if (!nif) return;
    esp_netif_dhcpc_stop(nif);
    esp_err_t err = esp_netif_dhcpc_start(nif);
    ethDhcpKicks++;
    Serial.printf("[ETH] Link up but no IP - DHCP restarted (%s, %lu so far)\n",
                  esp_err_to_name(err), (unsigned long)ethDhcpKicks);
}

void loop() {
    if (gRebootPending) { delay(100); ESP.restart(); }

    uint32_t now = millis();

    // Start the boot playlist once, unless the clock is already valid (RTC) and a
    // schedule window is active - the schedule check below starts that one instead.
    if (!bootChecked) {
        bootChecked = true;
        if (!scheduler.checkSchedule()) startBootPlaylist();
    }

    sdPendingWork();
    sdRetryMount();
    ethDhcpWatchdog();
    discovery.poll();
    checkTriggers();

    // done: 1 = a sequence finished, 2 = one failed to open, 3 = the card
    // stopped reading mid-sequence. A read failure, or a whole pass of open
    // failures, remounts the card (sdRecover). If that's not allowed yet, a
    // read failure counts as a failed sequence, and a whole pass of failures
    // stops the playlist instead of spinning.
    static int failStreak = 0;
    uint8_t done;
    while (xQueueReceive(seqDoneQueue, &done, 0) == pdTRUE) {
        if (done == 1) { sdLastRecoverMs = 0; sdRecoverGap = SD_RECOVER_MIN_MS; }
        if (done == 3 && sdRecover("Sequence stopped reading")) { failStreak = 0; continue; }
        failStreak = done != 1 ? failStreak + 1 : 0;
        if (failStreak > scheduler.playlistCount && (scheduledPlay || bootPlay) &&
            sdRecover("No sequence in the playlist would open")) { failStreak = 0; continue; }
        if (scheduledPlay || bootPlay) {
            const char *next = failStreak > scheduler.playlistCount ? nullptr
                                                                    : scheduler.nextSequence();
            if (next) { strlcpy(gPlayCmd.file, next, sizeof(gPlayCmd.file)); gPlayCmd.stop=false; gPlayCmdPending=true; }
            else {
                if (failStreak) Serial.println("[Sched] No playable sequence in the playlist - stopped");
                scheduledPlay = bootPlay = false;
                failStreak = 0;
            }
        }
    }

    if (now - lastSchedMs >= 10000) {
        lastSchedMs = now;
        bool inWindow = scheduler.checkSchedule();
        if (inWindow && bootPlay) {
            // checkSchedule() has loaded the scheduled playlist; it takes over when the
            // current sequence ends.
            bootPlay = false; scheduledPlay = true;
        } else if (inWindow && !gStatus.playing && scheduler.playlistLoadFailed &&
                   sdRecover("Schedule playlist would not load")) {
            // remounted: the schedule check runs again on the next pass
        } else if (inWindow && !gStatus.playing) {
            const char *next = scheduler.nextSequence();
            if (next) { scheduledPlay=true; strlcpy(gPlayCmd.file,next,sizeof(gPlayCmd.file)); gPlayCmd.stop=false; gPlayCmdPending=true; }
        } else if (!inWindow && scheduledPlay) {
            // Window ended: go back to the boot playlist if there is one (and it
            // isn't only for "until the clock is set"), otherwise stop.
            scheduledPlay = false;
            if (scheduler.bootUntilClock || !startBootPlaylist()) { gPlayCmd.stop=true; gPlayCmdPending=true; }
        } else if (!inWindow && bootPlay && scheduler.bootUntilClock &&
                   time(nullptr) > (time_t)1577836800) {
            // The clock is set now and no window is open: the schedule rules.
            Serial.println("[Sched] Clock set, outside the schedule - boot playlist stopped");
            bootPlay = false;
            gPlayCmd.stop = true; gPlayCmdPending = true;
        }
    }

    // Write NTP time back to RTC once after first successful sync
    if (cfg.rtcEnabled && rtcClock.isAvailable() && !rtcNtpSynced && ethConnected) {
        if (now - lastRtcSyncMs >= 30000) {
            lastRtcSyncMs = now;
            if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
                rtcClock.setTime(time(nullptr));
                rtcNtpSynced = true;
            }
        }
    }

    if (now - lastWsMs >= 500) {
        lastWsMs = now;
        webui.pushStatus();
        webui.cleanupWs();
    }

    if (now - lastOledMs >= 500) {
        lastOledMs = now;
        // Without an Ethernet IP, say why before the access point's address:
        // "NoLink" (no cable / PHY didn't link) or "DHCP.." (linked, no lease).
        String ipStr = cfg.ethEnabled && ethConnected
            ? ETH.localIP().toString()
            : String(!cfg.ethEnabled ? "" : ethLinkUp ? "DHCP.. " : "NoLink ")
              + WiFi.softAPIP().toString();
        oled.update(ipStr.c_str(),
                    gStatus.seqFile, gStatus.frame, gStatus.frameCount, gStatus.fps,
                    gStatus.playing, scheduledPlay,
                    outputs.e131Count, outputs.ddpCount, cfg.multisyncEnabled,
                    gStatus.audioFile, gDeviceName);
    }

    delay(10);
}
