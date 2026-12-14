#pragma once

// microSD on SDMMC slot 0 (IOMUX pins 39–44), mounted at /sdcard through
// ESP-IDF directly instead of the core's SD_MMC wrapper, because SD_MMC:
//   - leaks the on-chip LDO power handle when a mount fails, so every later
//     mount attempt fails with "can't acquire the channel" (no retry, no
//     remount after a format);
//   - formats with 512-byte clusters (allocation_unit_size = 0) and keeps the
//     card handle private, so it can't format a card that already mounted.
// We own the LDO handle for the life of the program and format with 32 KB
// clusters. exFAT is compiled out of ESP-IDF's FatFs (FF_FS_EXFAT 0), so a
// card must be FAT32/FAT16 — format() turns any card into FAT32 (MBR).
//
// SDCard is an fs::FS, so File/open/exists/etc. work exactly like SD_MMC.

#include <FS.h>
#include <vfs_api.h>
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"

#define SD_MOUNT_POINT   "/sdcard"
#define SD_ALLOC_UNIT    (32 * 1024)   // cluster size used when formatting

enum SdCardState : uint8_t {
    SDC_NOT_MOUNTED = 0,
    SDC_MOUNTED,
    SDC_NO_CARD,        // card didn't answer (absent / not seated)
    SDC_UNFORMATTED,    // card answered but has no FAT filesystem (e.g. exFAT)
    SDC_ERROR,          // any other driver error (see lastError())
};

class SdCardFS : public fs::FS {
public:
    SdCardFS() : FS(FSImplPtr(new VFSImpl())) {}

    // Mount the card. Tries 4-bit, then 1-bit if the card didn't initialize.
    // With formatIfUnreadable, a card without a FAT filesystem is formatted.
    bool mount(bool formatIfUnreadable = false) {
        if (_card) return true;
        if (!powerOn()) return false;

        esp_err_t err = tryMount(false, formatIfUnreadable);
        if (err != ESP_OK && err != ESP_FAIL) {     // init problem: try 1-bit
            delay(10);
            err = tryMount(true, formatIfUnreadable);
        }
        _lastErr = err;
        if (err == ESP_OK) {
            _impl->mountpoint(SD_MOUNT_POINT);
            _state = SDC_MOUNTED;
            return true;
        }
        _state = (err == ESP_FAIL)        ? SDC_UNFORMATTED
               : (err == ESP_ERR_TIMEOUT) ? SDC_NO_CARD
                                          : SDC_ERROR;
        return false;
    }

    void unmount() {
        if (!_card) return;
        esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, _card);
        _card = nullptr;
        _impl->mountpoint(nullptr);
        _state = SDC_NOT_MOUNTED;
    }

    // Erase the card and create a fresh FAT32 filesystem (MBR, 32 KB
    // clusters). All files on the card must be closed. Blocks for a few
    // seconds (longer on big or slow cards). Leaves the card mounted on success.
    bool format() {
        if (_card) {
            esp_vfs_fat_mount_config_t mc = mountConfig(true);
            _lastErr = esp_vfs_fat_sdcard_format_cfg(SD_MOUNT_POINT, _card, &mc);
            if (_lastErr == ESP_OK) return true;
            unmount();                       // fall through to a clean remount
        }
        // Not mounted (unreadable filesystem): mounting with format enabled
        // runs f_fdisk + f_mkfs and then mounts the new filesystem.
        if (mount(true)) return true;
        return false;
    }

    bool      mounted()   const { return _card != nullptr; }
    uint64_t  totalBytes() const { uint64_t t = 0, f = 0; if (_card) esp_vfs_fat_info(SD_MOUNT_POINT, &t, &f); return t; }
    uint64_t  usedBytes()  const { uint64_t t = 0, f = 0; if (_card) esp_vfs_fat_info(SD_MOUNT_POINT, &t, &f); return t - f; }
    // Ask the card for its status (CMD13). False if it stopped answering —
    // e.g. a brown-out or ESD glitch reset it and it needs a fresh init.
    bool      alive()     const { return _card && sdmmc_get_status(_card) == ESP_OK; }
    SdCardState   state()     const { return _state; }
    esp_err_t lastError() const { return _lastErr; }
    bool      oneBit()    const { return _oneBit; }
    uint64_t  cardSize()  const {
        return _card ? (uint64_t)_card->csd.capacity * _card->csd.sector_size : 0;
    }

private:
    sdmmc_card_t        *_card    = nullptr;
    sd_pwr_ctrl_handle_t _pwr     = nullptr;
    SdCardState              _state   = SDC_NOT_MOUNTED;
    esp_err_t            _lastErr = ESP_OK;
    bool                 _oneBit  = false;

    static esp_vfs_fat_mount_config_t mountConfig(bool format) {
        esp_vfs_fat_mount_config_t mc = {};
        mc.format_if_mount_failed   = format;
        mc.max_files                = 8;
        mc.allocation_unit_size     = SD_ALLOC_UNIT;
        mc.disk_status_check_enable = false;
        mc.use_one_fat              = false;
        return mc;
    }

    // Acquire the SD I/O LDO once (kept forever), then power-cycle the card
    // through its high-side FET so a card stuck from hot insertion resets.
    bool powerOn() {
#ifdef BOARD_SDMMC_POWER_CHANNEL
        if (!_pwr) {
            sd_pwr_ctrl_ldo_config_t ldo = {};
            ldo.ldo_chan_id = BOARD_SDMMC_POWER_CHANNEL;
            esp_err_t e = sd_pwr_ctrl_new_on_chip_ldo(&ldo, &_pwr);
            if (e != ESP_OK) { _pwr = nullptr; _lastErr = e; _state = SDC_ERROR; return false; }
        }
#endif
#ifdef BOARD_SDMMC_POWER_PIN
        pinMode(BOARD_SDMMC_POWER_PIN, OUTPUT);
        digitalWrite(BOARD_SDMMC_POWER_PIN, !BOARD_SDMMC_POWER_ON_LEVEL);
        delay(200);
        digitalWrite(BOARD_SDMMC_POWER_PIN, BOARD_SDMMC_POWER_ON_LEVEL);
        delay(10);
#endif
        return true;
    }

    esp_err_t tryMount(bool oneBit, bool format) {
        sdmmc_host_t host  = SDMMC_HOST_DEFAULT();
        host.slot          = SDMMC_HOST_SLOT_0;
        host.flags         = oneBit ? SDMMC_HOST_FLAG_1BIT : SDMMC_HOST_FLAG_4BIT;
        host.max_freq_khz  = SDMMC_FREQ_DEFAULT;          // 20 MHz
        host.pwr_ctrl_handle = _pwr;

        // Slot 0 uses fixed IOMUX pins: leave every pin "unset". ESP-IDF checks
        // pins with !pin, so 0 (not GPIO_NUM_NC) means unset — same as SD_MMC.
        sdmmc_slot_config_t slot = {};
        slot.cd    = SDMMC_SLOT_NO_CD;
        slot.wp    = SDMMC_SLOT_NO_WP;
        slot.width = oneBit ? 1 : 4;

        esp_vfs_fat_mount_config_t mc = mountConfig(format);
        esp_err_t err = esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &host, &slot, &mc, &_card);
        if (err != ESP_OK) _card = nullptr;
        else               _oneBit = oneBit;
        return err;
    }
};

extern SdCardFS SDCard;
