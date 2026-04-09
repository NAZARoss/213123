#include "usb_audio.hpp"
#include <iostream>
#include <cstring>

// ─── Глобальные счётчики ISO-трансферов для статистики ──────────────────────
std::atomic<uint64_t> g_spk_iso_count{0};
std::atomic<uint64_t> g_mic_iso_count{0};

struct XferContext {
    UsbAudioBridge* bridge;
    int              index;
};

static XferContext micCtx[ISO_INFLIGHT];
static XferContext spkCtx[ISO_INFLIGHT];

UsbAudioBridge::UsbAudioBridge(libusb_device_handle* handle,
                                MicRingBuf* micRing,
                                SpkRingBuf* spkRing)
    : handle_(handle), micRing_(micRing), spkRing_(spkRing) {
    for (int i = 0; i < ISO_INFLIGHT; ++i) {
        micBufs_[i].resize(ISO_PKT_COUNT * MIC_PKT_MAX, 0);
        // КРИТИЧНО: размер буфера = SPK_PKT_MAX (224), не SPK_PKT_USED (198)!
        // Эндпоинт 0x02 имеет wMaxPacketSize=224, прошивка ожидает ровно 224 байта.
        // GIP-данные = 198 байт (6 заголовок + 192 PCM), оставшиеся 26 байт = нули (паддинг).
        spkBufs_[i].resize(ISO_PKT_COUNT * SPK_PKT_MAX, 0);
    }
}

UsbAudioBridge::~UsbAudioBridge() { stop(); }

bool UsbAudioBridge::start() {
    running_ = true;
    if (!allocAndSubmitMic()) return false;
    if (!allocAndSubmitSpk()) return false;
    return true;
}

void UsbAudioBridge::stop() {
    running_ = false;
    for (int i = 0; i < ISO_INFLIGHT; ++i) {
        if (micTransfers_[i]) libusb_cancel_transfer(micTransfers_[i]);
        if (spkTransfers_[i]) libusb_cancel_transfer(spkTransfers_[i]);
    }
    timeval tv{0, 50000};
    libusb_handle_events_timeout(nullptr, &tv);
    for (int i = 0; i < ISO_INFLIGHT; ++i) {
        if (micTransfers_[i]) {
            libusb_free_transfer(micTransfers_[i]);
            micTransfers_[i] = nullptr;
        }
        if (spkTransfers_[i]) {
            libusb_free_transfer(spkTransfers_[i]);
            spkTransfers_[i] = nullptr;
        }
    }
}

void UsbAudioBridge::runEventLoop() {
    std::cout << "[USB] Event loop started\n";
    while (running_) {
        timeval tv{0, 5000};
        libusb_handle_events_timeout(nullptr, &tv);
    }
    std::cout << "[USB] Event loop stopped\n";
}

// ─── MIC IN (EP 0x83) ───────────────────────────────────────────────────────

bool UsbAudioBridge::allocAndSubmitMic() {
    for (int i = 0; i < ISO_INFLIGHT; ++i) {
        micCtx[i] = {this, i};
        libusb_transfer* xfer = libusb_alloc_transfer(ISO_PKT_COUNT);
        if (!xfer) {
            std::cerr << "[USB] Failed to alloc mic transfer " << i << "\n";
            return false;
        }
        micTransfers_[i] = xfer;
        libusb_fill_iso_transfer(
            xfer, handle_, EP_MIC_IN,
            micBufs_[i].data(), ISO_PKT_COUNT * MIC_PKT_MAX,
            ISO_PKT_COUNT, UsbAudioBridge::onMicComplete,
            &micCtx[i], 0
        );
        libusb_set_iso_packet_lengths(xfer, MIC_PKT_MAX);
        int r = libusb_submit_transfer(xfer);
        if (r != LIBUSB_SUCCESS) {
            std::cerr << "[USB] Failed to submit mic transfer " << i
                      << ": " << libusb_strerror((libusb_error)r) << "\n";
            return false;
        }
    }
    std::cout << "[USB] Submitted " << ISO_INFLIGHT << " mic IN transfers\n";
    return true;
}

void LIBUSB_CALL UsbAudioBridge::onMicComplete(libusb_transfer* xfer) {
    auto* ctx = reinterpret_cast<XferContext*>(xfer->user_data);
    UsbAudioBridge* self = ctx->bridge;

    if (xfer->status == LIBUSB_TRANSFER_CANCELLED) return;

    // Лог нестандартных статусов, чтобы понять если что-то идёт не так
    if (xfer->status != LIBUSB_TRANSFER_COMPLETED &&
        xfer->status != LIBUSB_TRANSFER_ERROR) {
        static int mic_err_count = 0;
        if (++mic_err_count <= 5) {
            std::cerr << "[USB] Mic xfer status: "
                      << libusb_error_name((int)xfer->status)
                      << " (" << mic_err_count << ")\n";
        }
    }

    if (xfer->status == LIBUSB_TRANSFER_COMPLETED ||
        xfer->status == LIBUSB_TRANSFER_ERROR) {
        g_mic_iso_count++;
        for (int p = 0; p < xfer->num_iso_packets; ++p) {
            const auto& desc = xfer->iso_packet_desc[p];
            if (desc.status != LIBUSB_TRANSFER_COMPLETED ||
                desc.actual_length <= static_cast<int>(MIC_HDR_BYTES))
                continue;
            uint8_t* pkt    = libusb_get_iso_packet_buffer_simple(xfer, p);
            uint8_t* pcm    = pkt + MIC_HDR_BYTES;
            size_t   pcmLen = desc.actual_length - MIC_HDR_BYTES;
            self->micRing_->write(pcm, pcmLen);
        }
    }

    if (self->running_) {
        libusb_set_iso_packet_lengths(xfer, MIC_PKT_MAX);
        libusb_submit_transfer(xfer);
    }
}

// ─── SPK OUT (EP 0x02) ──────────────────────────────────────────────────────

bool UsbAudioBridge::allocAndSubmitSpk() {
    for (int i = 0; i < ISO_INFLIGHT; ++i) {
        spkCtx[i] = {this, i};
        libusb_transfer* xfer = libusb_alloc_transfer(ISO_PKT_COUNT);
        if (!xfer) {
            std::cerr << "[USB] Failed to alloc spk transfer " << i << "\n";
            return false;
        }
        spkTransfers_[i] = xfer;
        std::memset(spkBufs_[i].data(), 0, spkBufs_[i].size());

        // КРИТИЧНО: total_length = SPK_PKT_MAX (224), не SPK_PKT_USED (198)!
        libusb_fill_iso_transfer(
            xfer, handle_, EP_SPK_OUT,
            spkBufs_[i].data(), ISO_PKT_COUNT * SPK_PKT_MAX,
            ISO_PKT_COUNT, UsbAudioBridge::onSpkComplete,
            &spkCtx[i], 0
        );
        // КРИТИЧНО: каждый сабпакет = SPK_PKT_MAX = 224 байта!
        libusb_set_iso_packet_lengths(xfer, SPK_PKT_MAX);
        int r = libusb_submit_transfer(xfer);
        if (r != LIBUSB_SUCCESS) {
            std::cerr << "[USB] Failed to submit spk transfer " << i
                      << ": " << libusb_strerror((libusb_error)r) << "\n";
            return false;
        }
    }
    std::cout << "[USB] Submitted " << ISO_INFLIGHT << " speaker OUT transfers\n";
    return true;
}

void LIBUSB_CALL UsbAudioBridge::onSpkComplete(libusb_transfer* xfer) {
    auto* ctx = reinterpret_cast<XferContext*>(xfer->user_data);
    UsbAudioBridge* self = ctx->bridge;

    if (xfer->status == LIBUSB_TRANSFER_CANCELLED) return;
    if (!self->running_) return;

    g_spk_iso_count++;

    uint8_t* buf = xfer->buffer;
    // КРИТИЧНО: обнуляем все 224 байта каждого сабпакета (паддинг = нули)
    std::memset(buf, 0, ISO_PKT_COUNT * SPK_PKT_MAX);

    for (int p = 0; p < ISO_PKT_COUNT; ++p) {
        // Шаг = SPK_PKT_MAX (224), не SPK_PKT_USED (198)!
        uint8_t* pkt = buf + p * SPK_PKT_MAX;

        // GIP Audio Render Data Message header (spec раздел 3.2.5.1.3):
        // Byte 0: 0x60 = Audio Data Class, Command 0
        // Byte 1: 0x20 = Flags (System Packet, Expansion Index 0)
        // Byte 2: sequence counter (уникальный пул для Audio)
        // Bytes 3-5: LEB128 длина payload = 192 байта
        //   0xC0 = 64 | 0x80 (continuation), 0x81 = 1 | 0x80 (continuation), 0x00 = 0
        //   Значение: 64 + (1 << 7) = 192. Три байта нужны для чётного выравнивания данных.
        pkt[0] = 0x60;
        pkt[1] = 0x20;
        pkt[2] = self->nextSpkSeq();
        pkt[3] = 0xC0; // LEB128 byte 1
        pkt[4] = 0x81; // LEB128 byte 2
        pkt[5] = 0x00; // LEB128 byte 3 (выравнивание до чётного байта)

        // PCM данные начинаются с байта 6 (чётная граница) и занимают 192 байта.
        // Байты 198-223 = нули (паддинг до wMaxPacketSize=224).
        uint8_t* pcm = pkt + SPK_HDR_BYTES; // +6
        self->spkRing_->read(pcm, SPK_MS_BYTES); // 192 байта

        // КРИТИЧНО: длина сабпакета = wMaxPacketSize = 224!
        xfer->iso_packet_desc[p].length = SPK_PKT_MAX;
    }

    libusb_submit_transfer(xfer);
}
