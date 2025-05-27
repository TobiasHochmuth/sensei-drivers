#pragma once
#include <array>
#include "esp_wifi.h"

struct CsiLoggerConfig {
    enum OperatingMode {
        Passive    = 0x00,
        ActiveFREE = 0x01,
        ActiveSTA  = 0x02,
        ActiveAP   = 0x03
    };
    enum WifiCsiSelection {
        WIFI_CSI_L_LTF  = 0x00,   // Extract CSI just from Legacy LTF
        WIFI_CSI_HT_LTF = 0x01    // Extract CSI from High-Throughput LTF
    };

    uint8_t          wifi_channel   = 6;                // WiFi channel number to operate on
    wifi_bandwidth_t wifi_bandwidth = WIFI_BW_HT20;     // Bandwidth of channel
    OperatingMode    mode           = Passive;          // Operating mode, see enum above
    WifiCsiSelection csi_selection  = WIFI_CSI_HT_LTF;   // CSI selection mode

    // Only relevant for HT40
    //   possible side effects if not set to WIFI_SECOND_CHAN_NONE
    //   when operating in WIFI_BW_HT20 ?! (see api guides wifi)
    wifi_second_chan_t wifi_channel_secondary = WIFI_SECOND_CHAN_NONE;

    //for non-HE chipsets (esp32, esp32s3, ...)
    uint8_t          experimental_csi_scaling = 0x00; //experimental parameter, not explained in idf docs
};


struct __attribute__((packed, aligned(1))) CsiDataHeader {
    // data format //////////////////////////////////////
    //

    // 000 (000) || 0xaa | 0xaa | 0xaa | 0xaa || 031 (003)
    // 032 (004) || 0xaa | 0xaa | 0xaa | 0xaa || 063 (007)
    // 064 (008) ||  l   |  l   |  T   |  T   || 095 (011)
    // 096 (012) ||  T   |  T   |  T   |  T   || 127 (015)
    // 128 (016) ||  T   |  T   |  S   |  S   || 159 (019)
    // 160 (020) ||  S   |  S   |  S   |  S   || 191 (023)
    // 192 (024) ||  D   |  D   |  D   |  D   || 223 (027)
    // 224 (028) ||  D   |  D   |  I   |  I   || 255 (031)
    // 256 (032) ||  r   |  A   |  F   |  L   || 287 (035)
    // 288 (036) ||  L   |  c   |  c   |  c   || 319 (039)
    // ... (rest of csi data)
    //
    // T timestamp           (uint64) [microseconds since epoch]
    // S source mac          (6 * uint8)
    // D destination mac     (6 * uint8)
    // I sequence number     (uint16)
    // l total packet length (int16) [also encodes packet type -> csi packet] (pos sign)
    // r rssi                (int8)
    // A automatic gain ctrl (uint8)
    // F fft gain            (uint8)
    // L csi data length     (uint16)
    // c csi data            (length * int8)
    /////////////////////////////////////////////////////

    CsiDataHeader() = default;

    CsiDataHeader(const int8_t* buf) {
        //construct from buffer
        std::memcpy(this, buf, sizeof(CsiDataHeader));
    }

    uint32_t preamble1 = 0xaaaaaaaa;
    uint32_t preamble2 = 0xaaaaaaaa;
    int16_t packet_len;
    uint64_t timestamp;
    uint8_t  smac[6];
    uint8_t  dmac[6];
    uint16_t rx_seq;
    int8_t   rssi;
    uint8_t  agc_gain;
    uint8_t  fft_gain;
    uint16_t len;
};

constexpr int CSI_HEADER_SIZE = sizeof(CsiDataHeader);

// for continuous transmission
const uint8_t dummy_packet[] = {
    0x08, 0x00,                          // Frame Control: Data frame (to DS)
    0x00, 0x00,                          // Duration
    0xcb, 0xa9, 0x87, 0x65, 0x43, 0x21,  // Destination: cb:a9:87:65:43:21,
    0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc,  // Source: 12:34:56:78:9a:bc
    0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc,  // BSS Id: Same as source
    0x00, 0x00,                          // Sequence Number
    //'P', 'a', 'y', 'l', 'o', 'a', 'd', // Payload (empty)
};

// for n-transmission task
struct n_transmit_task_config {
    int n_reps;
    int pause_ms;
    std::array<uint8_t,6> mac_dst;
    std::array<uint8_t,6> mac_src;
};