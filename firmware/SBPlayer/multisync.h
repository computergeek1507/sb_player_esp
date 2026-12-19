#pragma once
#include <Arduino.h>
#include <WiFiUdp.h>

// FPP MultiSync master — sends sequence sync packets over Ethernet, by
// broadcast or by unicast to a list of remotes (setRemotes()), so
// FPP players in Remote mode (and SB Pixel 16 boards set to FPP Remote) play
// their own copy of the sequence in step with this one.
//
// Packet (little endian; ControlPkt + SyncPkt in FPP's src/MultiSync.h):
//   0  "FPPD"   4 type (1 = sync)   5 u16 length of what follows
//   7  action   8 file type (0 = sequence)   9 u32 frame
//   13 float seconds into the sequence   17 file name, NUL terminated
// FPP drops a packet whose length isn't exactly 7 + the length field.
#define MAX_SYNC_REMOTES 16

class MultiSync {
public:
    enum Action : uint8_t {
        ACTION_START = 0,
        ACTION_STOP  = 1,
        ACTION_SYNC  = 2,
        ACTION_OPEN  = 3
    };

    bool begin(uint16_t port, IPAddress bindIp = INADDR_NONE) {
        _port = port;
        if (bindIp != INADDR_NONE)
            return _udp.begin(bindIp, port);
        return _udp.begin(port);
    }

    // Read a list of IPv4 addresses separated by commas and/or spaces into
    // [out] (MAX_SYNC_REMOTES long). Returns how many, or -1 if one is invalid
    // or there are too many.
    static int parseRemotes(const char *list, IPAddress *out) {
        int n = 0;
        while (*(list += strspn(list, ", "))) {
            size_t len = strcspn(list, ", ");
            char ip[16];
            if (n >= MAX_SYNC_REMOTES || len >= sizeof(ip)) return -1;
            memcpy(ip, list, len);
            ip[len] = 0;
            // digits and dots only: fromString() would also take IPv6
            if (strspn(ip, "0123456789.") != len || !out[n].fromString(ip) || out[n][0] == 0) return -1;
            n++;
            list += len;
        }
        return n;
    }

    // Send to these addresses instead of broadcasting; an empty list broadcasts.
    // Returns the number of remotes, or -1 (and broadcasts) if the list is bad.
    int setRemotes(const char *list) {
        int n = parseRemotes(list, _remotes);
        _remoteCount = n > 0 ? n : 0;
        return n;
    }

    // [filename] is relative to the sequences folder, as remotes expect.
    void sendOpen(const char *filename) {
        _send(ACTION_OPEN, 0, 0, filename);
        _send(ACTION_START, 0, 0, filename);
        _lastSent = -1;
    }

    // Call for every frame; sends as often as FPP does: every 4th frame up to
    // frame 32, then every 10th.
    void sendSync(uint32_t frameNum, uint32_t stepMs, const char *filename) {
        if (_lastSent >= 0 && (int32_t)frameNum - _lastSent < (frameNum > 32 ? 10 : 4)) return;
        _lastSent = (int32_t)frameNum;
        _send(ACTION_SYNC, frameNum, frameNum * stepMs / 1000.0f, filename);
    }

    void sendStop(const char *filename) {
        _send(ACTION_STOP, 0, 0, filename);
    }

private:
    WiFiUDP  _udp;
    uint16_t _port     = 32320;
    int32_t  _lastSent = -1;        // frame of the last sync packet, -1 = none yet
    IPAddress _remotes[MAX_SYNC_REMOTES];
    int      _remoteCount = 0;      // 0 = broadcast

    void _send(Action action, uint32_t frame, float seconds, const char *filename) {
        size_t nameLen = filename ? strlen(filename) : 0;
        uint8_t pkt[17 + 256] = {0};
        // A cut name would match nothing on the remotes.
        if (nameLen == 0 || nameLen > 255) return;

        uint16_t dataLen = 10 + nameLen + 1;
        memcpy(pkt, "FPPD", 4);
        pkt[4] = 1;                             // control packet type: sync
        pkt[5] = dataLen & 0xFF;
        pkt[6] = dataLen >> 8;
        pkt[7] = (uint8_t)action;
        pkt[8] = 0;                             // file type: sequence
        memcpy(pkt + 9,  &frame,   4);          // the ESP32 is little endian too
        memcpy(pkt + 13, &seconds, 4);
        memcpy(pkt + 17, filename, nameLen);

        if (_remoteCount == 0) _sendTo(IPAddress(255, 255, 255, 255), pkt, 7 + dataLen);
        for (int i = 0; i < _remoteCount; i++) _sendTo(_remotes[i], pkt, 7 + dataLen);
    }

    void _sendTo(IPAddress to, const uint8_t *pkt, size_t len) {
        if (!_udp.beginPacket(to, _port)) return;
        _udp.write(pkt, len);
        _udp.endPacket();
    }
};
