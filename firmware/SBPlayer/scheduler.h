#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include "sd_card.h"
#include <time.h>

#define SCHEDULE_FILE "/schedule.json"
#define MAX_SCHEDULE_ENTRIES 32
#define MAX_PLAYLIST_ENTRIES 64

struct PlaylistEntry {
    char file[128];
};

struct ScheduleEntry {
    uint8_t days;       // bitmask: bit0=Sun, bit1=Mon, ..., bit6=Sat
    uint8_t startHour;
    uint8_t startMin;
    uint8_t endHour;
    uint8_t endMin;
    char    playlist[64];
};

class Scheduler {
public:
    PlaylistEntry playlist[MAX_PLAYLIST_ENTRIES];
    int  playlistCount  = 0;
    int  playlistIndex  = 0;
    bool playlistRepeat = false;
    bool playlistShuffle = false;

    ScheduleEntry schedule[MAX_SCHEDULE_ENTRIES];
    int scheduleCount = 0;

    // Playlist started at power-on without waiting for a valid clock, and played
    // whenever no schedule window is active. Empty = disabled.
    char bootPlaylist[64] = {0};

    // With a schedule: play the boot playlist only until the clock is set, then
    // follow the schedule alone (dark outside its windows). False = the boot
    // playlist also fills the time between windows.
    bool bootUntilClock = false;

    bool loadSchedule() {
        File f = SDCard.open(SCHEDULE_FILE);
        if (!f) { Serial.println("[Sched] No schedule.json"); return false; }
        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, f);
        f.close();
        if (err) { Serial.println("[Sched] Parse error"); return false; }
        strlcpy(bootPlaylist, doc["boot_playlist"] | "", sizeof(bootPlaylist));
        bootUntilClock = doc["boot_until_clock"] | false;
        scheduleCount = 0;
        for (JsonVariantConst e : doc["entries"].as<JsonArrayConst>()) {
            if (scheduleCount >= MAX_SCHEDULE_ENTRIES) break;
            ScheduleEntry &se = schedule[scheduleCount++];
            se.days     = e["days"] | 0x7F;
            se.startHour = e["start_hour"] | 18;
            se.startMin  = e["start_min"]  | 0;
            se.endHour   = e["end_hour"]   | 23;
            se.endMin    = e["end_min"]    | 0;
            strlcpy(se.playlist, e["playlist"] | "default.json", sizeof(se.playlist));
        }
        Serial.printf("[Sched] Loaded %d entries\n", scheduleCount);
        return true;
    }

    bool saveSchedule() {
        JsonDocument doc;
        doc["boot_playlist"] = bootPlaylist;
        if (bootUntilClock) doc["boot_until_clock"] = true;
        JsonArray arr = doc["entries"].to<JsonArray>();
        for (int i = 0; i < scheduleCount; i++) {
            JsonObject o = arr.add<JsonObject>();
            o["days"]       = schedule[i].days;
            o["start_hour"] = schedule[i].startHour;
            o["start_min"]  = schedule[i].startMin;
            o["end_hour"]   = schedule[i].endHour;
            o["end_min"]    = schedule[i].endMin;
            o["playlist"]   = schedule[i].playlist;
        }
        File f = SDCard.open(SCHEDULE_FILE, FILE_WRITE);
        if (!f) return false;
        serializeJson(doc, f);
        f.close();
        return true;
    }

    bool loadPlaylist(const char *name) {
        char path[128];
        snprintf(path, sizeof(path), "/playlists/%s", name);
        File f = SDCard.open(path);
        if (!f) { Serial.printf("[Sched] Playlist not found: %s\n", path); return false; }
        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, f);
        f.close();
        if (err) return false;
        playlistRepeat  = doc["repeat"]  | false;
        playlistShuffle = doc["shuffle"] | false;
        playlistCount   = 0;
        playlistIndex   = 0;
        for (JsonVariantConst e : doc["entries"].as<JsonArrayConst>()) {
            if (playlistCount >= MAX_PLAYLIST_ENTRIES) break;
            strlcpy(playlist[playlistCount++].file, e | "", 128);
        }
        Serial.printf("[Sched] Playlist %s: %d entries\n", name, playlistCount);
        return playlistCount > 0;
    }

    // Returns path to next sequence file, or nullptr if playlist exhausted
    const char *nextSequence() {
        if (playlistCount == 0) return nullptr;
        if (playlistIndex >= playlistCount) {
            if (!playlistRepeat) return nullptr;
            playlistIndex = 0;
        }
        return playlist[playlistIndex++].file;
    }

    // Check current time against schedule; load playlist if a window is active.
    // Returns true if a schedule window is active.
    bool checkSchedule() {
        time_t now = time(nullptr);
        struct tm *t = localtime(&now);
        if (!t || t->tm_year < 120) return false;  // NTP not synced yet

        uint8_t dowBit  = 1 << t->tm_wday;
        uint8_t prevBit = 1 << ((t->tm_wday + 6) % 7);
        uint16_t nowMin = t->tm_hour * 60 + t->tm_min;

        for (int i = 0; i < scheduleCount; i++) {
            ScheduleEntry &se = schedule[i];
            uint16_t startMin = se.startHour * 60 + se.startMin;
            uint16_t endMin   = se.endHour   * 60 + se.endMin;
            // An end before the start runs past midnight and belongs to the
            // day it starts on (18:00-01:00 Friday covers 00:30 Saturday).
            // Start == end: all day.
            bool active = startMin < endMin
                ? (se.days & dowBit) && nowMin >= startMin && nowMin < endMin
                : startMin > endMin
                ? ((se.days & dowBit) && nowMin >= startMin) || ((se.days & prevBit) && nowMin < endMin)
                : (se.days & dowBit) != 0;
            if (active) {
                if (_activeSchedule != i) {
                    _activeSchedule = i;
                    playlistLoadFailed = !loadPlaylist(se.playlist);
                    playlistIndex = 0;
                }
                return true;
            }
        }
        _activeSchedule = -1;
        return false;
    }

    // The active window's playlist didn't load (missing, or the card failed).
    bool playlistLoadFailed = false;

    // Load the active window's playlist again on the next checkSchedule()
    // (after the card was remounted).
    void forgetActive() { _activeSchedule = -1; playlistLoadFailed = false; }

private:
    int _activeSchedule = -1;
};
