#include "gip.hpp"
#include <cstring>
#include <iostream>
#include <iomanip>
#include <thread>
#include <chrono>

static const uint8_t ACK_ANNOUNCE[] = { 0x04, 0x20, 0x01, 0x00 };
static const uint8_t ACK_DESC_1[]   = { 0x01, 0x20, 0x01, 0x09, 0x00, 0x04, 0x20, 0x3a, 0x00, 0x00, 0x00, 0x46, 0x00 };
static const uint8_t ACK_DESC_2[]   = { 0x01, 0x20, 0x01, 0x09, 0x00, 0x04, 0x20, 0x74, 0x00, 0x00, 0x00, 0x0c, 0x00 };
static const uint8_t ACK_DESC_3[]   = { 0x01, 0x20, 0x01, 0x09, 0x00, 0x04, 0x20, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00 };

GipHandshake::GipHandshake(libusb_device_handle* handle) : handle_(handle) {}

uint8_t GipHandshake::nextSeq() {
    ++seq_;
    if (seq_ == 0) seq_ = 1;
    return seq_;
}

void GipHandshake::printHex(const std::string& prefix, const uint8_t* data, int len) {
    std::cout << prefix << " [" << len << " bytes]: ";
    for (int i = 0; i < len; ++i) {
        std::cout << std::hex << std::setw(2) << std::setfill('0') << (int)data[i] << " ";
    }
    std::cout << std::dec << "\n";
}

bool GipHandshake::sendInterrupt(const uint8_t* data, int len, const std::string& desc) {
    int actual = 0;
    printHex("[GIP TX] " + desc, data, len);
    int r = libusb_interrupt_transfer(handle_, GIP_EP_OUT, const_cast<uint8_t*>(data), len, &actual, 1000);
    if (r != LIBUSB_SUCCESS) {
        std::cerr << "[GIP TX ERROR] " << libusb_strerror((libusb_error)r) << "\n";
        return false;
    }
    return true;
}

bool GipHandshake::recvInterrupt(uint8_t* buf, int* out_len, int timeout_ms) {
    int r = libusb_interrupt_transfer(handle_, GIP_EP_IN, buf, 64, out_len, timeout_ms);
    if (r == LIBUSB_ERROR_TIMEOUT) {
        *out_len = 0;
        return false;
    }
    if (r != LIBUSB_SUCCESS) {
        std::cerr << "[GIP RX ERROR] " << libusb_strerror((libusb_error)r) << "\n";
        *out_len = 0;
        return false;
    }
    if (*out_len > 0) {
        printHex("[GIP RX]", buf, *out_len);
    }
    return *out_len > 0;
}

bool GipHandshake::setAudioInterface() {
    int r = libusb_set_interface_alt_setting(handle_, GIP_AUDIO_INTERFACE, GIP_AUDIO_ALT);
    if (r != LIBUSB_SUCCESS) {
        std::cerr << "[GIP] SET INTERFACE failed: " << libusb_strerror((libusb_error)r) << "\n";
        return false;
    }
    std::cout << "[GIP] SET INTERFACE 1 alt 1 -> OK\n";
    return true;
}

bool GipHandshake::sendStop() {
    uint8_t pkt[5] = { 0x05, 0x20, nextSeq(), 0x01, 0x01 };
    return sendInterrupt(pkt, sizeof(pkt), "Set Device State: STOP");
}

bool GipHandshake::sendStart() {
    uint8_t pkt[5] = { 0x05, 0x20, nextSeq(), 0x01, 0x00 };
    return sendInterrupt(pkt, sizeof(pkt), "Set Device State: START");
}

bool GipHandshake::sendLedOn() {
    uint8_t pkt[7] = { 0x0A, 0x20, nextSeq(), 0x03, 0x00, 0x01, 0x2F };
    return sendInterrupt(pkt, sizeof(pkt), "Set LED ON");
}

bool GipHandshake::sendAudioVolume() {
    // Исправлено: отправляем стандартную команду Volume (как просила гарнитура)
    uint8_t pkt[9] = { 0x08, 0x20, nextSeq(), 0x05, 0x00, 0x00, 0x00, 0x00, 0x64 };
    return sendInterrupt(pkt, sizeof(pkt), "Audio Control: Volume 100%");
}

bool GipHandshake::sendAudioControlConfig() {
    uint8_t pkt[7] = { 0x08, 0x20, nextSeq(), 0x03, 0x02, AUDIO_FMT_24KHZ_1CH, AUDIO_FMT_48KHZ_2CH };
    if (!sendInterrupt(pkt, sizeof(pkt), "Audio Control Config")) return false;

    uint8_t buf[64];
    int len = 0;
    for (int retry = 0; retry < 20; ++retry) {
        if (!recvInterrupt(buf, &len, 200) || len < 4) continue;
        if (buf[0] == 0x08) {
            std::cout << "[GIP] Audio Control Config ACK received\n";
            return true;
        }
    }
    std::cerr << "[GIP] Timed out waiting for Audio Control Config ACK\n";
    return false;
}

bool GipHandshake::perform() {
    uint8_t buf[256];
    int     len = 0;

    std::cout << "[GIP] Starting handshake...\n";

    bool got_announce = false;
    for (int retry = 0; retry < 60 && !got_announce; ++retry) {
        if (!recvInterrupt(buf, &len, 500) || len < 4) continue;
        if (buf[0] == 0x02) {
            std::cout << "[GIP] Got Announce!\n";
            if (!sendInterrupt(ACK_ANNOUNCE, sizeof(ACK_ANNOUNCE), "ACK Announce")) return false;
            got_announce = true;
        }
    }
    if (!got_announce) {
        std::cerr << "[GIP] No Announce received\n";
        return false;
    }

    int b0_count = 0;
    for (int i = 0; i < 40; ++i) {
        if (!recvInterrupt(buf, &len, 2000) || len < 4) continue;

        const uint8_t cmd = buf[0];
        const uint8_t seq = buf[1];

        if (cmd != 0x04) continue;

        if (seq == 0xf0) {
            std::cout << "[GIP] Descriptor chunk 1\n";
            if (!sendInterrupt(ACK_DESC_1, sizeof(ACK_DESC_1), "ACK Desc 1")) return false;
        } else if (seq == 0xb0) {
            b0_count++;
            std::cout << "[GIP] Descriptor chunk 2." << b0_count << "\n";
            if (b0_count == 1) {
                if (!sendInterrupt(ACK_DESC_2, sizeof(ACK_DESC_2), "ACK Desc 2.1")) return false;
            } else {
                if (!sendInterrupt(ACK_DESC_3, sizeof(ACK_DESC_3), "ACK Desc 2.2")) return false;
            }
        } else if (seq == 0xa0) {
            std::cout << "[GIP] Ready signal received!\n";
            if (!setAudioInterface())      return false;
            if (!sendLedOn())              return false; 
            if (!sendStop())               return false;
            if (!sendAudioControlConfig()) return false;
            if (!sendStart())              return false;
            
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (!sendAudioVolume())        return false;
            
            std::cout << "[GIP] Handshake complete.\n";
            return true;
        }
    }

    std::cerr << "[GIP] Handshake timed out\n";
    return false;
}