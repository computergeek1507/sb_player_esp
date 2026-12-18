#pragma once
#include <Arduino.h>
#include <NetworkUdp.h>
#include <ESPmDNS.h>

// Network discovery for SB Show Builder.
// The same file is in sb_pixel_16 (firmware/SBPixel16) and sb_player_esp
// (firmware/SBPlayer): keep the two copies identical.
//
// UDP: the app broadcasts the 10 bytes "SBDISCOVER" to port 48950. Every SB
//   device answers the sender (its address and port) with one JSON datagram:
//     {"sb":1,"type":"sbpixel16","name":"SBPixel16-A1B2",
//      "mac":"AA:BB:CC:DD:A1:B2","version":"1.0.0","build":22,"port":80}
//   The device's IP is the reply's source address.
// mDNS: <name>.local, with services _http._tcp and _sbshow._tcp on port 80
//   (TXT records: type, mac, version, build).

#define SB_DISCOVERY_PORT  48950
#define SB_DISCOVERY_MAGIC "SBDISCOVER"

// "<prefix>-A1B2" from the last two bytes of [mac].
inline void sbUniqueName(char *out, size_t len, const char *prefix, const uint8_t mac[6]) {
    snprintf(out, len, "%s-%02X%02X", prefix, mac[4], mac[5]);
}

inline void sbMacString(char *out, size_t len, const uint8_t mac[6]) {
    snprintf(out, len, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

class SbDiscovery {
public:
    // Call once a network interface is up (calling again is harmless).
    // [type]: "sbpixel16" or "sbplayer". [name]: hostname, also the mDNS name.
    void begin(const char *type, const char *name, const char *mac,
               const char *version, int build) {
        _type = type;
        strlcpy(_name, name, sizeof(_name));
        strlcpy(_mac, mac, sizeof(_mac));
        strlcpy(_version, version, sizeof(_version));
        _build = build;
        if (!_udpUp) _udpUp = _udp.begin(SB_DISCOVERY_PORT);
        if (!_mdnsUp && MDNS.begin(_name)) {
            _mdnsUp = true;
            char b[12];
            snprintf(b, sizeof(b), "%d", build);
            MDNS.addService("http", "tcp", 80);
            MDNS.addService("sbshow", "tcp", 80);
            MDNS.addServiceTxt("sbshow", "tcp", "type", _type);
            MDNS.addServiceTxt("sbshow", "tcp", "mac", (const char *)_mac);
            MDNS.addServiceTxt("sbshow", "tcp", "version", (const char *)_version);
            MDNS.addServiceTxt("sbshow", "tcp", "build", (const char *)b);
        }
        Serial.printf("[Discovery] %s: UDP %u %s, mDNS %s.local %s\n", _name,
                      SB_DISCOVERY_PORT, _udpUp ? "ok" : "FAILED", _name,
                      _mdnsUp ? "ok" : "FAILED");
    }

    // Answer discovery requests. Call from loop(); cheap when nothing arrived.
    void poll() {
        if (!_udpUp) return;
        for (int i = 0; i < 4; i++) {
            int n = _udp.parsePacket();
            if (n <= 0) return;
            char buf[16];
            int len = _udp.read((uint8_t *)buf, sizeof(buf));
            _udp.clear();   // drop any tail, or parsePacket() never moves on
            if (len < 10 || memcmp(buf, SB_DISCOVERY_MAGIC, 10) != 0) continue;
            char reply[220];
            int r = snprintf(reply, sizeof(reply),
                "{\"sb\":1,\"type\":\"%s\",\"name\":\"%s\",\"mac\":\"%s\","
                "\"version\":\"%s\",\"build\":%d,\"port\":80}",
                _type, _name, _mac, _version, _build);
            if (r <= 0 || r >= (int)sizeof(reply)) continue;
            _udp.beginPacket(_udp.remoteIP(), _udp.remotePort());
            _udp.write((const uint8_t *)reply, r);
            _udp.endPacket();
        }
    }

    const char *name() const { return _name; }

private:
    NetworkUDP  _udp;
    bool        _udpUp  = false;
    bool        _mdnsUp = false;
    const char *_type   = "";
    char        _name[33]    = {0};
    char        _mac[18]     = {0};
    char        _version[16] = {0};
    int         _build       = 0;
};
