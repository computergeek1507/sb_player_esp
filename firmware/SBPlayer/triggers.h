#pragma once
#include <Arduino.h>
#include <NetworkClient.h>
#include <ESPAsyncWebServer.h>
#include "config.h"

// GPIO trigger inputs: play a sequence, start a playlist, or tell an FPP to
// run a Command Preset slot. Mirrors SBPixel16's gpio_triggers.h.
//
// Playing a sequence or starting a playlist is implemented in the .ino
// (startTriggeredPlay/startTriggeredPlaylist), where the playback globals and
// the scheduler live.
extern bool startTriggeredPlay(const char *file);
extern bool startTriggeredPlaylist(const char *playlistName);

char g_trigStatus[96] = "";
static volatile uint8_t s_trigTest = 0;   // bit i set: fire input i+1 now (web UI Test button)

static void trigSay(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_trigStatus, sizeof(g_trigStatus), fmt, ap);
    va_end(ap);
    Serial.printf("[Trigger] %s\n", g_trigStatus);
}

// ── FPP Command Preset slot, sent from a FreeRTOS task (not the GPIO ISR/poll) ──

struct PresetRequest {
    char    host[64];
    uint8_t slot;
};

static QueueHandle_t s_presetQ = nullptr;

// Raw socket POST, not HTTPClient: HTTPClient pulls in TLS and overflows the
// app partition on this board.
static bool postFppCommand(const char *host, const String &jsonBody) {
    NetworkClient client;
    if (!client.connect(host, 80, 2000)) return false;
    String req = String("POST /api/command HTTP/1.1\r\n") +
                 "Host: " + host + "\r\n" +
                 "Content-Type: application/json\r\n" +
                 "Content-Length: " + jsonBody.length() + "\r\n" +
                 "Connection: close\r\n\r\n" + jsonBody;
    client.print(req);
    uint32_t start = millis();
    while (client.connected() && !client.available() && millis() - start < 2000) delay(5);
    String status = client.readStringUntil('\n');
    client.stop();
    return status.indexOf(" 200 ") > 0 || status.indexOf(" 201 ") > 0;
}

static void presetTask(void *) {
    PresetRequest r;
    for (;;) {
        if (xQueueReceive(s_presetQ, &r, portMAX_DELAY) != pdTRUE) continue;
        String body = String("{\"command\":\"Trigger Command Preset Slot\",\"args\":[\"") + r.slot + "\"]}";
        bool ok = r.host[0] && postFppCommand(r.host, body);
        trigSay("FPP preset %u on %s: %s", r.slot, r.host, ok ? "sent" : "failed");
    }
}

// ── Dispatch ────────────────────────────────────────────────────────────────

static bool fireTrigger(int i) {
    const TriggerCfg &t = cfg.trigger[i];
    switch (t.action) {
        case TRIG_PLAY:
            if (!t.file[0]) { trigSay("Input %d: no sequence set", i + 1); return false; }
            trigSay("Input %d: playing %s", i + 1, t.file);
            return startTriggeredPlay(t.file);
        case TRIG_PLAYLIST:
            if (!t.playlist[0]) { trigSay("Input %d: no playlist set", i + 1); return false; }
            trigSay("Input %d: starting playlist %s", i + 1, t.playlist);
            return startTriggeredPlaylist(t.playlist);
        case TRIG_PRESET: {
            if (!cfg.fppHost[0]) { trigSay("Input %d: no FPP address set", i + 1); return false; }
            trigSay("Input %d: FPP preset %u on %s", i + 1, t.slot, cfg.fppHost);
            PresetRequest r;
            strlcpy(r.host, cfg.fppHost, sizeof(r.host));
            r.slot = t.slot;
            return s_presetQ && xQueueSend(s_presetQ, &r, 0) == pdTRUE;
        }
        default:
            trigSay("Input %d: no action set", i + 1);
            return false;
    }
}

void setupTriggers() {
    for (int i = 0; i < TRIG_COUNT; i++)
        if (cfg.trigPin[i] >= 0) pinMode(cfg.trigPin[i], INPUT_PULLUP);
    s_presetQ = xQueueCreate(4, sizeof(PresetRequest));
    xTaskCreate(presetTask, "trig_preset", 4096, nullptr, 3, nullptr);
}

void checkTriggers() {
    static bool     lastState[TRIG_COUNT] = { true, true };   // HIGH = idle
    static uint32_t lastChangeMs[TRIG_COUNT] = { 0 };
    uint32_t now = millis();

    for (int i = 0; i < TRIG_COUNT; i++) {
        if (cfg.trigPin[i] < 0) continue;
        bool state = digitalRead(cfg.trigPin[i]);
        if (state != lastState[i]) {
            if (now - lastChangeMs[i] > 30) {           // 30ms debounce
                lastChangeMs[i] = now;
                bool wasIdle = lastState[i];
                lastState[i] = state;
                if (wasIdle && !state) fireTrigger(i);  // HIGH -> LOW: contact closed
            }
        }
    }

    for (int i = 0; i < TRIG_COUNT; i++) {
        if (s_trigTest & (1 << i)) {
            s_trigTest &= ~(1 << i);
            fireTrigger(i);
        }
    }
}

// POST /api/trigger?input=1|2 - fires an input as if its GPIO contact closed.
void api_trigger(AsyncWebServerRequest *req) {
    if (!req->hasParam("input")) {
        req->send(400, "application/json", "{\"error\":\"missing input\"}");
        return;
    }
    int input = req->getParam("input")->value().toInt();
    if (input < 1 || input > TRIG_COUNT) {
        req->send(400, "application/json", "{\"error\":\"bad input\"}");
        return;
    }
    s_trigTest |= (1 << (input - 1));
    req->send(200, "application/json", "{\"ok\":true}");
}
