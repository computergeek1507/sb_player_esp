#pragma once
#include <Arduino.h>
#include <ESPAsyncWebServer.h>
#include <Update.h>
#include <LittleFS.h>
#include "sd_card.h"
#include <ETH.h>
#include <time.h>
#include <ArduinoJson.h>
#include "config.h"
#include "multisync.h"
#include "rtc.h"
#include "scheduler.h"
#include "sd_tools.h"
#include "triggers.h"

extern bool ethConnected;
extern bool ethLinkUp;

// Shared playback state
struct PlaybackStatus {
    volatile bool     playing    = false;
    volatile uint32_t frame      = 0;
    volatile uint32_t frameCount = 0;
    volatile uint8_t  fps        = 0;
    char              seqFile[128]  = {0};
    char              audioFile[64] = {0};
    volatile bool     audioPlaying  = false;
};

struct PlayCommand {
    bool stop    = false;
    char file[128] = {0};
};

extern PlaybackStatus    gStatus;
extern PlayCommand       gPlayCmd;
extern volatile bool     gPlayCmdPending;
extern volatile bool     gRebootPending;

// Test pattern (POST /api/test) - see applyTestPattern() in the .ino.
// 0 off, 1 red, 2 green, 3 blue, 4 white, 5 rainbow.
extern uint8_t  g_testMode;
extern uint32_t g_testChannels;      // channel buffer the test fills and sends
extern int32_t  g_testOutput;        // -1 = all outputs; else one output's index
extern char     g_testOutputLabel[40];

// Helper: serialize a JsonDocument directly into an HTTP response stream
static void _sendJson(AsyncWebServerRequest *req, JsonDocument &doc, int code = 200) {
    AsyncResponseStream *resp = req->beginResponseStream("application/json");
    serializeJson(doc, *resp);
    req->send(resp);
}

class WebUI {
public:
    void begin(Config &cfg, OutputsCfg &outputs, Scheduler &sched, RtcClock *rtc = nullptr) {
        _cfg     = &cfg;
        _outputs = &outputs;
        _sched   = &sched;
        _rtc     = rtc;

        _ws = new AsyncWebSocket("/ws");
        _ws->onEvent([](AsyncWebSocket*, AsyncWebSocketClient*, AwsEventType, void*, uint8_t*, size_t){});
        _server.addHandler(_ws);

        // ── Status ────────────────────────────────────────────────────────────
        _server.on("/api/status", HTTP_GET, [this](AsyncWebServerRequest *req){
            JsonDocument doc;
            doc["playing"]       = gStatus.playing;
            doc["frame"]         = gStatus.frame;
            doc["frame_count"]   = gStatus.frameCount;
            doc["fps"]           = gStatus.fps;
            doc["sequence"]      = gStatus.seqFile;
            doc["audio"]         = gStatus.audioFile;
            doc["audio_playing"] = gStatus.audioPlaying;
            doc["eth_ip"]        = ethConnected ? ETH.localIP().toString().c_str() : "";
            doc["eth_link"]      = ethLinkUp;
            doc["time_epoch"]    = (long)time(nullptr);
            doc["sd"]            = sdStateName();
            doc["name"]          = gDeviceName;
            doc["mac"]           = gMacStr;
            doc["version"]       = FW_VERSION;
            doc["build"]         = FW_BUILD;
            doc["sd_format"]     = _fmtName();
            doc["trigger"]       = g_trigStatus;
            doc["test_mode"]         = g_testMode;
            doc["test_channels"]     = g_testChannels;
            doc["test_output"]       = g_testOutput;
            doc["test_output_label"] = g_testOutputLabel;
            _sendJson(req, doc);
        });

        // ── Trigger (Test button / GPIO input simulation) ───────────────────────
        _server.on("/api/trigger", HTTP_POST, api_trigger);

        // ── Test pattern ──────────────────────────────────────────────────────
        // POST /api/test {"mode":0-5,"channels":N,"output":-1|i} - fills a channel
        // buffer with a test pattern and sends it to every enabled E1.31/DDP
        // output, the same way a playing sequence would. Overrides playback
        // until mode is set back to 0. "channels" (optional) is the buffer size;
        // it must cover an output's channelStart+channelCount for that output
        // to receive anything. "output" (optional, default -1 = all outputs)
        // selects one configured output by its combined index - E1.31 outputs
        // first, then DDP, in the order /api/outputs lists them - so only that
        // output's channel range lights up; everything else stays dark.
        // Modes: 0 off, 1 red, 2 green, 3 blue, 4 white, 5 rainbow.
        _server.on("/api/test", HTTP_POST,
            [](AsyncWebServerRequest *req){},
            nullptr,
            [this](AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t index, size_t total){
                JsonDocument doc;
                if (deserializeJson(doc, data, len)) {
                    req->send(400, "application/json", "{\"error\":\"parse\"}"); return;
                }
                long mode = doc["mode"] | -1L;
                if (mode < 0 || mode > 5) {
                    req->send(400, "application/json", "{\"error\":\"mode must be 0-5\"}"); return;
                }
                long channels = doc["channels"] | -1L;
                if (channels >= 0) {
                    if (channels < 3 || channels > MAX_TEST_CHANNELS) {
                        char err[64];
                        snprintf(err, sizeof(err), "{\"error\":\"channels must be 3-%u\"}", MAX_TEST_CHANNELS);
                        req->send(400, "application/json", err);
                        return;
                    }
                    g_testChannels = (uint32_t)channels;
                }
                if (doc["output"].is<long>()) {
                    long out = doc["output"].as<long>();
                    long total = (long)_outputs->e131Count + (long)_outputs->ddpCount;
                    if (out < -1 || out >= total) {
                        req->send(400, "application/json", "{\"error\":\"bad output index\"}"); return;
                    }
                    g_testOutput = (int32_t)out;
                }
                if (mode != 0 && g_testMode == 0 && gStatus.playing) {
                    gPlayCmd.stop   = true;
                    gPlayCmdPending = true;   // let the playback task close the sequence first
                }
                g_testMode = (uint8_t)mode;
                req->send(200, "application/json", "{\"ok\":true}");
            });

        // ── RTC GET ───────────────────────────────────────────────────────────
        _server.on("/api/rtc", HTTP_GET, [this](AsyncWebServerRequest *req){
            JsonDocument doc;
            bool avail = _rtc && _rtc->isAvailable();
            doc["available"] = avail;
            if (avail) doc["epoch"] = (long)_rtc->getTime();
            _sendJson(req, doc);
        });

        // ── RTC SET TIME ──────────────────────────────────────────────────────
        _server.on("/api/rtc/time", HTTP_POST,
            [](AsyncWebServerRequest *req){},
            nullptr,
            [this](AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t, size_t){
                JsonDocument doc;
                if (deserializeJson(doc, data, len) || !doc["epoch"].is<long>()) {
                    req->send(400, "application/json", "{\"error\":\"bad request\"}"); return;
                }
                time_t t = (time_t)doc["epoch"].as<long>();
                if (_rtc && _rtc->isAvailable()) _rtc->setTime(t);
                struct timeval tv = { t, 0 };
                settimeofday(&tv, nullptr);
                req->send(200, "application/json", "{\"ok\":true}");
            });

        // ── Config GET ────────────────────────────────────────────────────────
        _server.on("/api/config", HTTP_GET, [this](AsyncWebServerRequest *req){
            Serial.printf("[WebUI] GET /api/config (url=%s)\n", req->url().c_str());
            JsonDocument doc;
            configToJson(*_cfg, doc);
            _sendJson(req, doc);
        });

        // ── Config POST ───────────────────────────────────────────────────────
        _server.on("/api/config", HTTP_POST,
            [](AsyncWebServerRequest *req){},
            nullptr,
            [this](AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t index, size_t total){
                static String body;          // may arrive in more than one piece
                if (index == 0) body = "";
                body.concat((const char *)data, len);
                if (index + len < total) return;
                JsonDocument doc;
                if (deserializeJson(doc, body)) {
                    req->send(400, "application/json", "{\"error\":\"parse\"}");
                    return;
                }
                const char *remotes = doc["multisync_remotes"] | "";
                IPAddress ips[MAX_SYNC_REMOTES];
                if (strlen(remotes) >= sizeof(_cfg->multisyncRemotes) ||
                    MultiSync::parseRemotes(remotes, ips) < 0) {
                    req->send(400, "application/json", "{\"error\":\"multisync_remotes\"}");
                    return;
                }
                configFromJson(*_cfg, doc);
                saveConfig(*_cfg);
                applyTimeZone(*_cfg);   // takes effect now, NTP or not
                req->send(200, "application/json", "{\"ok\":true}");
            });

        // ── Sequences ─────────────────────────────────────────────────────────
        _server.on("/api/sequences", HTTP_GET, [](AsyncWebServerRequest *req){
            JsonDocument doc;
            bool sdOk = SDCard.mounted();
            doc["sd_ok"] = sdOk;
            JsonArray arr = doc["files"].to<JsonArray>();
            if (sdOk) {
                File dir = SDCard.open("/sequences");
                if (dir) {
                    for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
                        if (!f.isDirectory()) {
                            const char *name = f.name();
                            size_t n = strlen(name);
                            if (n > 5 && strcasecmp(name + n - 5, ".fseq") == 0)
                                arr.add(name);
                        }
                    }
                    dir.close();
                }
            }
            _sendJson(req, doc);
        });

        // ── Playlists GET (list or fetch one with ?name=) ─────────────────────
        _server.on("/api/playlists", HTTP_GET, [](AsyncWebServerRequest *req){
            if (req->hasParam("name")) {
                char path[128];
                snprintf(path, sizeof(path), "/playlists/%s",
                         req->getParam("name")->value().c_str());
                File f = SDCard.open(path);
                if (!f) { req->send(404, "application/json", "{\"error\":\"not found\"}"); return; }
                AsyncResponseStream *resp = req->beginResponseStream("application/json");
                while (f.available()) resp->write(f.read());
                f.close();
                req->send(resp);
            } else {
                JsonDocument doc;
                JsonArray arr = doc.to<JsonArray>();
                File dir = SDCard.open("/playlists");
                if (dir) {
                    for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
                        if (!f.isDirectory()) arr.add(f.name());
                    }
                    dir.close();
                }
                _sendJson(req, doc);
            }
        });

        // ── Playlists POST ?name= ─────────────────────────────────────────────
        _server.on("/api/playlists", HTTP_POST,
            [](AsyncWebServerRequest *req){},
            nullptr,
            [](AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t index, size_t total){
                if (!req->hasParam("name", true)) {
                    req->send(400, "application/json", "{\"error\":\"missing name\"}"); return;
                }
                char path[128];
                snprintf(path, sizeof(path), "/playlists/%s",
                         req->getParam("name", true)->value().c_str());
                File f = SDCard.open(path, FILE_WRITE);
                if (!f) { req->send(500, "application/json", "{\"error\":\"write failed\"}"); return; }
                f.write(data, len);
                f.close();
                req->send(200, "application/json", "{\"ok\":true}");
            });

        // ── Schedule GET ──────────────────────────────────────────────────────
        _server.on("/api/schedule", HTTP_GET, [this](AsyncWebServerRequest *req){
            JsonDocument doc;
            doc["boot_playlist"]    = _sched->bootPlaylist;
            doc["boot_until_clock"] = _sched->bootUntilClock;
            JsonArray arr = doc["entries"].to<JsonArray>();
            for (int i = 0; i < _sched->scheduleCount; i++) {
                auto &se = _sched->schedule[i];
                JsonObject o = arr.add<JsonObject>();
                o["days"]       = se.days;
                o["start_hour"] = se.startHour;
                o["start_min"]  = se.startMin;
                o["end_hour"]   = se.endHour;
                o["end_min"]    = se.endMin;
                o["playlist"]   = se.playlist;
            }
            _sendJson(req, doc);
        });

        // ── Schedule POST ─────────────────────────────────────────────────────
        _server.on("/api/schedule", HTTP_POST,
            [](AsyncWebServerRequest *req){},
            nullptr,
            [this](AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t index, size_t total){
                JsonDocument doc;
                if (deserializeJson(doc, data, len)) {
                    req->send(400, "application/json", "{\"error\":\"parse\"}"); return;
                }
                if (doc["boot_playlist"].is<const char*>())   // takes effect on next boot
                    strlcpy(_sched->bootPlaylist, doc["boot_playlist"], sizeof(_sched->bootPlaylist));
                if (doc["boot_until_clock"].is<bool>())
                    _sched->bootUntilClock = doc["boot_until_clock"];
                _sched->scheduleCount = 0;
                for (JsonVariantConst e : doc["entries"].as<JsonArrayConst>()) {
                    if (_sched->scheduleCount >= MAX_SCHEDULE_ENTRIES) break;
                    auto &se = _sched->schedule[_sched->scheduleCount++];
                    se.days      = e["days"]       | 0x7F;
                    se.startHour = e["start_hour"] | 0;
                    se.startMin  = e["start_min"]  | 0;
                    se.endHour   = e["end_hour"]   | 23;
                    se.endMin    = e["end_min"]    | 59;
                    strlcpy(se.playlist, e["playlist"] | "", sizeof(se.playlist));
                }
                _sched->saveSchedule();
                req->send(200, "application/json", "{\"ok\":true}");
            });

        // ── Outputs GET ───────────────────────────────────────────────────────
        _server.on("/api/outputs", HTTP_GET, [this](AsyncWebServerRequest *req){
            JsonDocument doc;
            outputsToJson(*_outputs, doc);
            _sendJson(req, doc);
        });

        // ── Outputs POST ──────────────────────────────────────────────────────
        _server.on("/api/outputs", HTTP_POST,
            [](AsyncWebServerRequest *req){},
            nullptr,
            [this](AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t index, size_t total){
                JsonDocument doc;
                if (deserializeJson(doc, data, len)) {
                    req->send(400, "application/json", "{\"error\":\"parse\"}"); return;
                }
                outputsFromJson(*_outputs, doc);
                saveOutputs(*_outputs);
                req->send(200, "application/json", "{\"ok\":true}");
            });

        // ── Play ──────────────────────────────────────────────────────────────
        _server.on("/api/play", HTTP_POST,
            [](AsyncWebServerRequest *req){},
            nullptr,
            [](AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t index, size_t total){
                JsonDocument doc;
                if (!deserializeJson(doc, data, len) && doc["file"].is<const char*>()) {
                    strlcpy(gPlayCmd.file, doc["file"], sizeof(gPlayCmd.file));
                    gPlayCmd.stop   = false;
                    gPlayCmdPending = true;
                    req->send(200, "application/json", "{\"ok\":true}");
                } else {
                    req->send(400, "application/json", "{\"error\":\"missing file\"}");
                }
            });

        // ── Stop ──────────────────────────────────────────────────────────────
        _server.on("/api/stop", HTTP_POST, [](AsyncWebServerRequest *req){
            gPlayCmd.stop   = true;
            gPlayCmdPending = true;
            req->send(200, "application/json", "{\"ok\":true}");
        });

        // ── Reboot (flag → main loop calls ESP.restart()) ─────────────────────
        _server.on("/api/reboot", HTTP_POST, [](AsyncWebServerRequest *req){
            req->send(200, "application/json", "{\"ok\":true}");
            gRebootPending = true;
        });

        // ── Files: write one file to the SD card ──────────────────────────────
        // POST /api/files?path=/sequences/show.fseq  (multipart, one file)
        // POST /api/files?path=...&offset=N&total=T  (multipart, one piece)
        // Lets tools (SB Show Builder) and the SD Card page update a show over
        // the network. Allowed:
        //   /sequences/<name>.fseq|.wav|.mp3   /playlists/<name>.json
        //   /schedule.json   /outputs.json (imported at the next boot)
        // Written to <path>.part; when complete, loop() swaps it in (stopping
        // playback first if the file is playing) and reloads the schedule if
        // it was schedule.json or a playlist. outputs.json still needs a reboot.
        // With offset/total the request is the piece starting at byte [offset]
        // of a [total]-byte file: offset 0 starts the .part afresh, later
        // pieces must start where it ends (409 otherwise), and the piece that
        // reaches [total] installs the file. Pieces answer {"ok":true,"received":N}.
        // No TCP backpressure: send large files in pieces (the SD Card page
        // sends 32 KB at a time) or pace them.
        _server.on("/api/files", HTTP_POST,
            [this](AsyncWebServerRequest *req){
                if (_upFailed || _upPath.isEmpty()) {
                    int code = _upError && strcmp(_upError, "offset mismatch") == 0 ? 409 : 400;
                    req->send(code, "application/json",
                              String("{\"error\":\"") + (_upPath.isEmpty() ? "bad path"
                                                         : _upError ? _upError : "write failed") + "\"}");
                    return;
                }
                uint32_t received = _upOffset + _upBytes;
                if (req->hasParam("total") && received < _param(req, "total", 0)) {
                    req->send(200, "application/json", String("{\"ok\":true,\"received\":") + received + "}");
                    return;                             // more pieces to come
                }
                // Whole file here: loop() swaps it in. Wait for it (capped;
                // it may have to stop playback first).
                strlcpy(gSdInstallPath, _upPath.c_str(), sizeof(gSdInstallPath));
                gSdInstallOk      = false;
                gSdInstallPending = true;
                for (int i = 0; i < 500 && gSdInstallPending; i++) delay(10);
                if (gSdInstallPending) { req->send(503, "application/json", "{\"error\":\"busy, try again\"}"); return; }
                if (!gSdInstallOk)     { req->send(500, "application/json", "{\"error\":\"could not replace file\"}"); return; }
                Serial.printf("[WebUI] wrote %s (%lu bytes)\n", _upPath.c_str(), (unsigned long)received);
                _upPath = "";
                req->send(200, "application/json", String("{\"ok\":true,\"received\":") + received + "}");
            },
            [this](AsyncWebServerRequest *req, const String &filename,
                   size_t index, uint8_t *data, size_t len, bool final){
                if (index == 0) {
                    if (_upFile) _upFile.close();
                    _upFailed = false;
                    _upError  = nullptr;
                    _upBytes  = 0;
                    _upOffset = _param(req, "offset", 0);
                    _upPath = req->hasParam("path") ? req->getParam("path")->value() : "";
                    if (!_allowedUploadPath(_upPath) || _upPath.length() >= sizeof(gSdInstallPath) - 5) {
                        _upPath = ""; _upFailed = true; return;
                    }
                    if (gSdState != SD_OK || gSdFormatState == SDFMT_RUNNING) {
                        _upFailed = true; _upError = "no SD card"; return;
                    }
                    int slash = _upPath.lastIndexOf('/');
                    if (slash > 0) {
                        String dir = _upPath.substring(0, slash);
                        if (!SDCard.exists(dir)) SDCard.mkdir(dir);
                    }
                    String part = _upPath + ".part";
                    if (_upOffset && !SDCard.exists(part)) {    // appending would create it empty
                        _upFailed = true; _upError = "offset mismatch"; return;
                    }
                    _upFile = SDCard.open(part, _upOffset ? FILE_APPEND : FILE_WRITE);
                    if (!_upFile) { _upFailed = true; return; }
                    if (_upFile.size() != _upOffset) {          // a piece went missing or repeated
                        _upFile.close();
                        _upFailed = true; _upError = "offset mismatch"; return;
                    }
                }
                if (_upFailed || !_upFile) return;
                if (len && _upFile.write(data, len) != len) {
                    _upFailed = true;
                    _upError  = "write failed (card full?)";
                    _upFile.close();
                    SDCard.remove(_upPath + ".part");
                    return;
                }
                _upBytes += len;
                if (final) _upFile.close();
            });

        // ── FPP Connect compatibility (xLights) ────────────────────────────────
        // Add this board in xLights as an "FPP" controller by IP, and FPP
        // Connect's upload dialog can push .fseq files to it directly - the
        // same minimal subset of FPP's API WLED's FSEQ usermod implements for
        // the same reason. Upload is a raw body (not multipart), unlike
        // /api/files above: that's what xLights actually sends.
        _server.on("/api/system/status", HTTP_GET, [](AsyncWebServerRequest *req){
            JsonDocument doc;
            doc["fppd"]              = "running";
            doc["status"]            = gStatus.playing ? 1 : 0;
            doc["status_name"]       = gStatus.playing ? "playing" : "idle";
            doc["sequence_filename"] = gStatus.seqFile;
            doc["current_sequence"]  = gStatus.seqFile;
            JsonObject mqtt = doc["MQTT"].to<JsonObject>();
            mqtt["configured"] = false;
            _sendJson(req, doc);
        });

        _server.on("/api/system/info", HTTP_GET, [](AsyncWebServerRequest *req){
            JsonDocument doc;
            doc["HostName"]     = gDeviceName;
            doc["Platform"]     = "ESPixelStick";
            doc["Variant"]      = "ESPixelStick-ESP32";
            doc["Mode"]         = "remote";
            doc["majorVersion"] = 4;
            doc["minorVersion"] = 0;
            doc["typeId"]       = 195;
            doc["UUID"]         = gMacStr;
            JsonArray ips = doc["IPS"].to<JsonArray>();
            if (ethConnected) ips.add(ETH.localIP().toString());
            _sendJson(req, doc);
        });

        _server.on("/fpp", HTTP_POST,
            [this](AsyncWebServerRequest *req){
                if (_fppFailed || _fppPath.isEmpty()) {
                    req->send(400, "text/plain", "Upload failed");
                    return;
                }
                strlcpy(gSdInstallPath, _fppPath.c_str(), sizeof(gSdInstallPath));
                gSdInstallOk      = false;
                gSdInstallPending = true;
                for (int i = 0; i < 500 && gSdInstallPending; i++) delay(10);
                if (gSdInstallPending || !gSdInstallOk) {
                    req->send(500, "text/plain", "Upload failed");
                    _fppPath = "";
                    return;
                }
                Serial.printf("[FPP] wrote %s\n", _fppPath.c_str());
                _fppPath = "";
                req->send(200, "text/plain", "Upload complete");
            },
            nullptr,
            [this](AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t index, size_t total){
                if (index == 0) {
                    if (_fppFile) _fppFile.close();
                    _fppFailed = false;
                    String name = req->hasParam("filename") ? req->getParam("filename")->value() : "";
                    int slash = name.lastIndexOf('/');
                    if (slash >= 0) name = name.substring(slash + 1);   // xLights may send a full path
                    if (!_safeUploadName(name) || !name.endsWith(".fseq")) { _fppFailed = true; return; }
                    if (gSdState != SD_OK || gSdFormatState == SDFMT_RUNNING) { _fppFailed = true; return; }
                    if (!SDCard.exists("/sequences")) SDCard.mkdir("/sequences");
                    _fppPath = "/sequences/" + name;
                    _fppFile = SDCard.open(_fppPath + ".part", FILE_WRITE);
                    if (!_fppFile) { _fppFailed = true; _fppPath = ""; return; }
                }
                if (_fppFailed || !_fppFile) return;
                if (len && _fppFile.write(data, len) != len) {
                    _fppFailed = true;
                    _fppFile.close();
                    SDCard.remove(_fppPath + ".part");
                    return;
                }
                if (index + len >= total) _fppFile.close();
            });

        // ── Files: download one file from the SD card ─────────────────────────
        // GET /api/sd/download?path=/sequences/show.fseq — any file in the root
        // or one folder down (what /api/sd/files lists), as an attachment.
        // Streamed by the web task while the show keeps playing.
        _server.on("/api/sd/download", HTTP_GET, [](AsyncWebServerRequest *req){
            String path = req->hasParam("path") ? req->getParam("path")->value() : String();
            if (gSdState != SD_OK)               { req->send(503, "application/json", "{\"error\":\"no SD card\"}"); return; }
            if (gSdFormatState == SDFMT_RUNNING) { req->send(409, "application/json", "{\"error\":\"format running\"}"); return; }
            if (!_deletablePath(path))           { req->send(400, "application/json", "{\"error\":\"bad path\"}"); return; }
            File f = SDCard.open(path);
            if (!f) { req->send(404, "application/json", "{\"error\":\"no such file\"}"); return; }
            bool dir = f.isDirectory();
            f.close();
            if (dir) { req->send(400, "application/json", "{\"error\":\"is a folder\"}"); return; }
            req->send(req->beginResponse(SDCard, path, "application/octet-stream", true));
        });

        // ── SD card: list ─────────────────────────────────────────────────────
        // GET /api/sd/files — card state and space, then the files in the root
        // and in each folder one level down (sequences, playlists, ...), with
        // FSEQ details: frames, frame time, channels, audio, and why a
        // sequence won't play.
        _server.on("/api/sd/files", HTTP_GET, [](AsyncWebServerRequest *req){
            JsonDocument doc;
            doc["state"]  = sdStateName();
            doc["format"] = _fmtName();
            if (gSdState != SD_OK || gSdFormatState == SDFMT_RUNNING) { _sendJson(req, doc); return; }
            doc["total_mb"] = (uint32_t)(SDCard.totalBytes() / 1048576ULL);
            doc["used_mb"]  = (uint32_t)(SDCard.usedBytes()  / 1048576ULL);
            doc["playing"]  = gStatus.playing ? gStatus.seqFile : "";
            JsonArray dirs = doc["dirs"].to<JsonArray>();
            int budget = 300;                         // cap on files listed
            _listDir(dirs, "/", budget);
            File root = SDCard.open("/");
            for (File f = root ? root.openNextFile() : File(); f; f = root.openNextFile()) {
                if (f.isDirectory()) {
                    String p = String("/") + f.name();
                    f.close();
                    if (p != "/System Volume Information") _listDir(dirs, p, budget);
                } else {
                    f.close();
                }
            }
            if (root) root.close();
            _sendJson(req, doc);
        });

        // ── SD card: format ───────────────────────────────────────────────────
        // POST /api/sd/format?confirm=yes — erase the card and make it FAT32.
        // Runs in loop() (it blocks for up to a minute); returns 202. Poll
        // /api/status: sd_format goes "running" → "ok" / "failed".
        _server.on("/api/sd/format", HTTP_POST, [this](AsyncWebServerRequest *req){
            if (!req->hasParam("confirm") || req->getParam("confirm")->value() != "yes") {
                req->send(400, "application/json", "{\"error\":\"add ?confirm=yes - this erases the SD card\"}");
                return;
            }
            if (gSdFormatState == SDFMT_RUNNING) { req->send(409, "application/json", "{\"error\":\"format already running\"}"); return; }
            if (_upFile) { req->send(409, "application/json", "{\"error\":\"file upload in progress\"}"); return; }
            gSdFormatState = SDFMT_RUNNING;
            req->send(202, "application/json", "{\"ok\":true}");
        });

        // ── SD card: delete one file ──────────────────────────────────────────
        // POST /api/sd/delete?path=/sequences/show.fseq — any file in the root
        // or one folder down. Runs in loop(): if the file is the playing
        // sequence (or its audio), playback stops first. Returns 202.
        _server.on("/api/sd/delete", HTTP_POST, [this](AsyncWebServerRequest *req){
            String path = req->hasParam("path") ? req->getParam("path")->value() : String();
            if (gSdState != SD_OK)                { req->send(503, "application/json", "{\"error\":\"no SD card\"}"); return; }
            if (gSdFormatState == SDFMT_RUNNING)  { req->send(409, "application/json", "{\"error\":\"format running\"}"); return; }
            if (gSdDeletePending)                 { req->send(409, "application/json", "{\"error\":\"a delete is still running\"}"); return; }
            if (!_deletablePath(path) || path.length() >= sizeof(gSdDeletePath)) {
                req->send(400, "application/json", "{\"error\":\"bad path\"}"); return;
            }
            File f = SDCard.open(path);
            if (!f)              { req->send(404, "application/json", "{\"error\":\"no such file\"}"); return; }
            if (f.isDirectory()) { f.close(); req->send(400, "application/json", "{\"error\":\"is a folder\"}"); return; }
            f.close();
            if (_upFile)         { req->send(409, "application/json", "{\"error\":\"file upload in progress\"}"); return; }
            strlcpy(gSdDeletePath, path.c_str(), sizeof(gSdDeletePath));
            gSdDeletePending = true;
            req->send(202, "application/json", "{\"ok\":true}");
        });

        // ── OTA: firmware upload ───────────────────────────────────────────────
        _server.on("/update", HTTP_POST,
            [](AsyncWebServerRequest *req){
                bool ok = !Update.hasError();
                AsyncWebServerResponse *r = req->beginResponse(
                    200, "text/plain", ok ? "OK" : Update.errorString());
                r->addHeader("Connection", "close");
                req->send(r);
                if (ok) gRebootPending = true;
            },
            [](AsyncWebServerRequest *req, const String &filename,
               size_t index, uint8_t *data, size_t len, bool final){
                if (!index) {
                    Serial.printf("[OTA] Firmware: %s\n", filename.c_str());
                    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH))
                        Update.printError(Serial);
                }
                if (Update.isRunning() && Update.write(data, len) != len)
                    Update.printError(Serial);
                if (final) {
                    if (!Update.end(true)) Update.printError(Serial);
                    else Serial.printf("[OTA] Firmware done: %u bytes\n", index + len);
                }
            });

        // ── OTA: filesystem upload ────────────────────────────────────────────
        _server.on("/update/fs", HTTP_POST,
            [](AsyncWebServerRequest *req){
                bool ok = !Update.hasError();
                AsyncWebServerResponse *r = req->beginResponse(
                    200, "text/plain", ok ? "OK" : Update.errorString());
                r->addHeader("Connection", "close");
                req->send(r);
                if (ok) gRebootPending = true;
            },
            [](AsyncWebServerRequest *req, const String &filename,
               size_t index, uint8_t *data, size_t len, bool final){
                if (!index) {
                    Serial.printf("[OTA] Filesystem: %s\n", filename.c_str());
                    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_SPIFFS))
                        Update.printError(Serial);
                }
                if (Update.isRunning() && Update.write(data, len) != len)
                    Update.printError(Serial);
                if (final) {
                    if (!Update.end(true)) Update.printError(Serial);
                    else Serial.printf("[OTA] Filesystem done: %u bytes\n", index + len);
                }
            });

        // Serve all HTML from LittleFS via onNotFound — avoids any handler-order conflicts.
        // API routes registered above always take priority over this catch-all.
        _server.onNotFound([](AsyncWebServerRequest *req){
            if (req->method() != HTTP_GET) {
                req->send(404, "text/plain", "Not found");
                return;
            }
            String path = req->url();
            if (path == "/") path = "/index.html";

            Serial.printf("[WebUI] static %s\n", path.c_str());

            if (!LittleFS.exists(path)) {
                req->send(404, "text/plain", "Not found");
                return;
            }
            AsyncWebServerResponse *resp = req->beginResponse(LittleFS, path, "text/html");
            resp->addHeader("Cache-Control", "no-store");
            req->send(resp);
        });

        _server.begin();
        Serial.println("[WebUI] Started on port 80");
    }

    // Push live status to all WebSocket clients (~2 Hz from main loop)
    void pushStatus() {
        if (!_ws || _ws->count() == 0) return;
        JsonDocument doc;
        doc["playing"]       = gStatus.playing;
        doc["frame"]         = gStatus.frame;
        doc["frame_count"]   = gStatus.frameCount;
        doc["fps"]           = gStatus.fps;
        doc["sequence"]      = gStatus.seqFile;
        doc["audio_playing"] = gStatus.audioPlaying;
        doc["eth_ip"]        = ethConnected ? ETH.localIP().toString().c_str() : "";
        doc["time_epoch"]    = (long)time(nullptr);
        String out;
        serializeJson(doc, out);
        _ws->textAll(out);
    }

    void cleanupWs() { if (_ws) _ws->cleanupClients(); }

private:
    File   _upFile;
    String _upPath;
    bool   _upFailed = false;
    const char *_upError = nullptr;   // why _upFailed, for the reply
    uint32_t _upOffset = 0;           // where this request's data starts
    uint32_t _upBytes  = 0;           // bytes this request wrote

    File   _fppFile;                  // POST /fpp (FPP Connect compatibility)
    String _fppPath;
    bool   _fppFailed = false;

    static uint32_t _param(AsyncWebServerRequest *req, const char *name, uint32_t dflt) {
        return req->hasParam(name) ? (uint32_t)strtoul(req->getParam(name)->value().c_str(), nullptr, 10)
                                   : dflt;
    }

    static bool _safeUploadName(const String &s) {
        if (s.isEmpty() || s.length() > 100) return false;
        for (size_t i = 0; i < s.length(); i++) {
            char c = s[i];
            if (!(isalnum((unsigned char)c) || c == '_' || c == '-' || c == ' ' || c == '.'))
                return false;
        }
        return s.indexOf("..") < 0;
    }

    static const char *_fmtName() {
        switch (gSdFormatState) {
            case SDFMT_RUNNING: return "running";
            case SDFMT_OK:      return "ok";
            case SDFMT_FAILED:  return "failed";
            default:            return "idle";
        }
    }

    // A file directly in the root, or in one folder below it: "/x" or "/dir/x".
    static bool _deletablePath(const String &p) {
        if (!p.startsWith("/")) return false;
        String rest = p.substring(1);
        int slash = rest.indexOf('/');
        if (slash < 0) return _safeUploadName(rest);
        String dir = rest.substring(0, slash), name = rest.substring(slash + 1);
        return _safeUploadName(dir) && name.indexOf('/') < 0 && _safeUploadName(name);
    }

    // Append {"path":dir,"files":[...]} for the files directly in [dir].
    static void _listDir(JsonArray dirs, const String &dirPath, int &budget) {
        File dir = SDCard.open(dirPath);
        if (!dir || !dir.isDirectory()) { if (dir) dir.close(); return; }
        JsonObject d = dirs.add<JsonObject>();
        d["path"] = dirPath;
        JsonArray files = d["files"].to<JsonArray>();
        for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
            if (f.isDirectory()) { f.close(); continue; }
            if (budget-- <= 0) { d["truncated"] = true; f.close(); break; }
            JsonObject o = files.add<JsonObject>();
            String path = (dirPath == "/" ? String("/") : dirPath + "/") + f.name();
            o["path"] = path;
            o["size"] = (uint32_t)f.size();
            String lower = String(f.name()); lower.toLowerCase();
            if (lower.endsWith(".fseq")) {
                FseqDetails det;
                bool ok = fseqDescribe(f, det);
                o["fseq"]     = true;
                o["playable"] = ok;
                if (det.frames) {
                    o["frames"]      = det.frames;
                    o["step_ms"]     = det.stepMs;
                    o["duration_ms"] = (uint32_t)((uint64_t)det.frames * det.stepMs);
                    o["channels"]    = det.channels;
                }
                if (!ok) o["problem"] = det.problem;
                f.close();
                String audio = fseqAudioFor(det.media);   // SDCard.exists: after close
                if (det.media[0]) o["media"] = det.media;
                o["audio"] = audio;
                continue;
            }
            f.close();
        }
        dir.close();
    }

    static bool _allowedUploadPath(const String &p) {
        if (p == "/schedule.json" || p == "/outputs.json") return true;
        if (p.startsWith("/sequences/") &&
            (p.endsWith(".fseq") || p.endsWith(".wav") || p.endsWith(".mp3")))
            return _safeUploadName(p.substring(11));
        if (p.startsWith("/playlists/") && p.endsWith(".json"))
            return _safeUploadName(p.substring(11));
        return false;
    }

    AsyncWebServer  _server{80};
    AsyncWebSocket *_ws      = nullptr;
    Config         *_cfg     = nullptr;
    OutputsCfg     *_outputs = nullptr;
    Scheduler      *_sched   = nullptr;
    RtcClock       *_rtc     = nullptr;
};
