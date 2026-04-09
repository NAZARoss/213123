#pragma once
#include <cstdint>
#include <libusb-1.0/libusb.h>
#include <string>

constexpr uint8_t GIP_EP_IN  = 0x81;
constexpr uint8_t GIP_EP_OUT = 0x01;
constexpr uint8_t EP_MIC_IN  = 0x83;
constexpr uint8_t EP_SPK_OUT = 0x02;

constexpr uint8_t GIP_AUDIO_INTERFACE = 1;
constexpr uint8_t GIP_AUDIO_ALT       = 1;

constexpr uint32_t SPK_SAMPLE_RATE  = 48000;
constexpr uint32_t SPK_CHANNELS     = 2;
constexpr uint32_t SPK_BIT_DEPTH    = 16;
constexpr uint32_t SPK_FRAME_BYTES  = SPK_CHANNELS * (SPK_BIT_DEPTH / 8);
constexpr uint32_t SPK_MS_BYTES     = SPK_SAMPLE_RATE / 1000 * SPK_FRAME_BYTES; // 192 байта
constexpr uint32_t SPK_HDR_BYTES    = 6;
constexpr uint32_t SPK_PKT_USED     = SPK_HDR_BYTES + SPK_MS_BYTES;             // СТРОГО 198 байт!
constexpr uint32_t SPK_PKT_MAX      = 224;

constexpr uint32_t MIC_SAMPLE_RATE  = 24000;
constexpr uint32_t MIC_CHANNELS     = 1;
constexpr uint32_t MIC_BIT_DEPTH    = 16;
constexpr uint32_t MIC_FRAME_BYTES  = MIC_CHANNELS * (MIC_BIT_DEPTH / 8);
constexpr uint32_t MIC_MS_BYTES     = MIC_SAMPLE_RATE / 1000 * MIC_FRAME_BYTES;
constexpr uint32_t MIC_HDR_BYTES    = 6;
constexpr uint32_t MIC_PKT_MAX      = 64;

constexpr uint8_t AUDIO_FMT_24KHZ_1CH = 0x09;
constexpr uint8_t AUDIO_FMT_48KHZ_2CH = 0x10;

constexpr int ISO_PKT_COUNT = 8;
constexpr int ISO_INFLIGHT  = 4;

class GipHandshake {
public:
    explicit GipHandshake(libusb_device_handle* handle);
    ~GipHandshake() = default;

    bool perform();

private:
    libusb_device_handle* handle_;
    uint8_t seq_ = 0;

    uint8_t nextSeq();
    void printHex(const std::string& prefix, const uint8_t* data, int len);
    bool sendInterrupt(const uint8_t* data, int len, const std::string& desc);
    bool recvInterrupt(uint8_t* buf, int* out_len, int timeout_ms);
    
    bool setAudioInterface();
    bool sendStop();
    bool sendAudioControlConfig();
    bool sendStart();
    bool sendAudioVolume();
    bool sendLedOn();
};