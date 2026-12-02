#pragma once
#include <Arduino.h>
#include <SD.h>
#include <SPI.h>
#include "sd_diskio.h"
#include "ff.h"
#include "diskio.h"

// SD card helpers for the web UI's SD Card page: mount with a reason when it
// fails, FAT32 format, and FSEQ header details.
//
// The card is on SPI (Arduino SD library, default pins). exFAT is compiled out
// of ESP-IDF's FatFs (FF_FS_EXFAT 0), so a card must be FAT32/FAT16 — most
// cards over 32 GB ship as exFAT and then fail to mount ("unformatted" here).

#define SD_SPI_HZ      4000000        // same as SD.begin()'s default
#define SD_ALLOC_UNIT  (32 * 1024)    // cluster size used when formatting

enum SdState : uint8_t { SD_OK = 0, SD_NO_CARD, SD_UNFORMATTED };
enum SdFormatState : uint8_t { SDFMT_IDLE = 0, SDFMT_RUNNING, SDFMT_OK, SDFMT_FAILED };

extern volatile uint8_t gSdState;        // SdState
extern volatile uint8_t gSdFormatState;  // SdFormatState (POST /api/sd/format)
extern char             gSdDeletePath[160];
extern volatile bool    gSdDeletePending; // POST /api/sd/delete, done in loop()

inline const char *sdStateName() {
    switch (gSdState) {
        case SD_OK:          return "ok";
        case SD_UNFORMATTED: return "unformatted";
        default:             return "no card";
    }
}

// Does a card answer on SPI at all? (Used when SD.begin() fails, to tell
// "no card" from "card without a FAT filesystem".)
inline bool sdCardAnswers() {
    uint8_t pdrv = sdcard_init(SS, &SPI, SD_SPI_HZ);
    if (pdrv == 0xFF) return false;
    bool ok = !(disk_initialize(pdrv) & STA_NOINIT);
    sdcard_uninit(pdrv);
    return ok;
}

// Mount the card; sets gSdState either way.
inline bool sdMount() {
    if (SD.begin(SS, SPI, SD_SPI_HZ)) { gSdState = SD_OK; return true; }
    gSdState = sdCardAnswers() ? SD_UNFORMATTED : SD_NO_CARD;
    return false;
}

// Erase the card and create a fresh FAT32 filesystem (MBR, 32 KB clusters),
// then mount it. Nothing on the card may be open. Blocks: about a minute for
// a 64 GB card at 4 MHz SPI (mostly clearing the FAT).
inline bool sdFormat() {
    SD.end();
    uint8_t pdrv = sdcard_init(SS, &SPI, SD_SPI_HZ);
    if (pdrv == 0xFF) { sdMount(); return false; }
    if (disk_initialize(pdrv) & STA_NOINIT) {
        sdcard_uninit(pdrv);
        gSdState = SD_NO_CARD;
        return false;
    }
    const UINT workLen = 32 * 1024;     // bigger buffer = fewer, larger writes
    BYTE *work = (BYTE *)malloc(workLen);
    FRESULT res = FR_NOT_ENOUGH_CORE;
    if (work) {
        char drv[3] = { (char)('0' + pdrv), ':', 0 };
        // FM_ANY without exFAT: FAT32 (FAT16 on cards under ~2 GB). Two FATs.
        // No FM_SFD, so FatFs writes an MBR with one partition.
        MKFS_PARM opt = { (BYTE)FM_ANY, 2, 0, 0, SD_ALLOC_UNIT };
        res = f_mkfs(drv, &opt, work, workLen);
        free(work);
    }
    sdcard_uninit(pdrv);
    Serial.printf("[SD] format: %s (FRESULT %d)\n", res == FR_OK ? "done" : "FAILED", (int)res);
    bool mounted = sdMount();
    return res == FR_OK && mounted;
}

// ── FSEQ details ─────────────────────────────────────────────────────────────

struct FseqDetails {
    uint32_t    channels   = 0;
    uint32_t    frames     = 0;
    uint16_t    stepMs     = 50;
    uint8_t     compression = 0;   // 0 none, 1 zstd, 2 zlib
    uint8_t     sparse     = 0;    // sparse range count
    char        media[64]  = {0};  // 'mf' variable header (audio file name)
    const char *problem    = nullptr;  // why it won't play; nullptr = playable
};

// Same checks as FseqPlayer::open(): v2, uncompressed, not sparse.
inline bool fseqDescribe(File &f, FseqDetails &d) {
    d = FseqDetails();
    uint8_t h[32];
    f.seek(0);
    if (f.read(h, 32) != 32 || (h[0] != 'P' && h[0] != 'F') || h[1] != 'S' || h[2] != 'E' || h[3] != 'Q') {
        d.problem = "not an FSEQ file"; return false;
    }
    if (h[7] != 2) { d.problem = "FSEQ v1 (export as v2)"; return false; }
    uint32_t dataOffset = h[4] | ((uint32_t)h[5] << 8);
    uint32_t varOffset  = h[8] | ((uint32_t)h[9] << 8);
    d.channels    = h[10] | ((uint32_t)h[11] << 8) | ((uint32_t)h[12] << 16) | ((uint32_t)h[13] << 24);
    d.frames      = h[14] | ((uint32_t)h[15] << 8) | ((uint32_t)h[16] << 16) | ((uint32_t)h[17] << 24);
    d.stepMs      = h[18] ? h[18] : 50;
    d.compression = h[20] & 0x0F;
    d.sparse      = h[22];

    // 'mf' variable header = media file
    uint32_t pos = varOffset;
    while (pos >= 32 && pos + 4 <= dataOffset) {
        uint8_t blk[4];
        if (!f.seek(pos) || f.read(blk, 4) != 4) break;
        uint16_t len = blk[0] | ((uint16_t)blk[1] << 8);
        if (len < 4) break;
        if (blk[2] == 'm' && blk[3] == 'f') {
            size_t n = min((size_t)(len - 4), sizeof(d.media) - 1);
            n = f.read((uint8_t *)d.media, n);
            d.media[n] = 0;
        }
        pos += len;
    }

    if (d.compression) { d.problem = "compressed (export uncompressed)"; return false; }
    if (d.sparse)      { d.problem = "sparse (export full frames)"; return false; }
    if (!d.frames || !d.channels) { d.problem = "empty"; return false; }
    if ((uint64_t)dataOffset + (uint64_t)d.frames * d.channels > f.size()) {
        d.problem = "file shorter than its frames"; return false;
    }
    return true;
}

// The audio file AudioPlayer::openForSequence() would pick for a sequence with
// media header [media]: /sequences/<media name>.wav, then .mp3, then the media
// path as given. Empty if none (or the sequence names no media).
inline String fseqAudioFor(const char *media) {
    if (!media || !*media) return String();
    const char *slash = strrchr(media, '/');
    String base = slash ? slash + 1 : media;
    int dot = base.lastIndexOf('.');
    if (dot > 0) base = base.substring(0, dot);
    String wav = "/sequences/" + base + ".wav";
    if (SD.exists(wav)) return wav;
    String mp3 = "/sequences/" + base + ".mp3";
    if (SD.exists(mp3)) return mp3;
    if (SD.exists(media)) return String(media);
    return String();
}
