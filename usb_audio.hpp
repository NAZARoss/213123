#pragma once
#include <libusb-1.0/libusb.h>
#include <cstdint>
#include <atomic>
#include <vector>
#include "gip.hpp"
#include "ring_buffer.hpp"

constexpr size_t ISO_RING_SIZE = 65536;

using MicRingBuf = RingBuffer<ISO_RING_SIZE>;
using SpkRingBuf = RingBuffer<ISO_RING_SIZE>;

// Счётчики ISO-трансферов (определены в usb_audio.cpp)
extern std::atomic<uint64_t> g_spk_iso_count;
extern std::atomic<uint64_t> g_mic_iso_count;

class UsbAudioBridge {
public:
    UsbAudioBridge(libusb_device_handle* handle,
                   MicRingBuf* micRing,
                   SpkRingBuf* spkRing);
    ~UsbAudioBridge();

    bool start();
    void stop();
    void runEventLoop();
    bool isRunning() const { return running_; }

private:
    libusb_device_handle* handle_;
    MicRingBuf*           micRing_;
    SpkRingBuf*           spkRing_;
    std::atomic<bool>     running_{false};

    uint8_t spkSeq_ = 0;
    uint8_t nextSpkSeq() {
        ++spkSeq_;
        if (spkSeq_ == 0) spkSeq_ = 1;
        return spkSeq_;
    }

    libusb_transfer* micTransfers_[ISO_INFLIGHT]{};
    libusb_transfer* spkTransfers_[ISO_INFLIGHT]{};

    // Буферы в куче (heap). Размер SPK-буфера = SPK_PKT_MAX (224 байта на сабпакет).
    std::vector<uint8_t> micBufs_[ISO_INFLIGHT];
    std::vector<uint8_t> spkBufs_[ISO_INFLIGHT];

    bool allocAndSubmitMic();
    bool allocAndSubmitSpk();

    static void LIBUSB_CALL onMicComplete(libusb_transfer* xfer);
    static void LIBUSB_CALL onSpkComplete(libusb_transfer* xfer);
};
