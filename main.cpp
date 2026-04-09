#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <libusb-1.0/libusb.h>
#include <iostream>
#include <thread>
#include <atomic>
#include <csignal>
#include <cstring>
#include <string>
#include <chrono>
#include <iomanip>

#include "gip.hpp"
#include "wasapi.hpp"
#include "usb_audio.hpp"
#include "ring_buffer.hpp"

constexpr uint16_t HYPERX_VID = 0x0951;
constexpr uint16_t CLOUDX_PID = 0x16E7;

static std::atomic<bool> g_running{true};
static std::atomic<bool> g_headset_connected{false};

static void signalHandler(int) {
    std::cout << "\n[Main] Stopping...\n";
    g_running = false;
}

// ─── GIP poll thread: держит донгл живым и детектит подключение гарнитуры ────
//
// По спецификации GIP (раздел 3.2.5): хост ОБЯЗАН слать START каждые 500 мс,
// пока не получит от устройства сообщение о громкости (0x08 с subtype volume).
// Без этого донгл выключает радиомодуль через 3 секунды и уходит в сон.
//
// Факт подключения гарнитуры определяем по команде 0x03 (Device Status) —
// это НАСТОЯЩИЙ статус с полем типа питания (байт [4], биты 7:6 = 0b10).
// НЕ путать с эхом команды 0x08 Audio Control (ACK от нашего же запроса).
//
static void gipInterruptThread(libusb_device_handle* handle, std::atomic<bool>& running) {
    uint8_t buf[256];
    int     len      = 0;
    uint8_t seq      = 200; // пул уникальный для poll-потока, далеко от handshake
    auto    lastStart = std::chrono::steady_clock::now();

    std::cout << "[GIP Poll] Thread started\n";

    while (running) {
        // Держим донгл в режиме поиска: шлём START каждые 500 мс
        if (!g_headset_connected) {
            auto now = std::chrono::steady_clock::now();
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               now - lastStart).count();
            if (elapsed >= 500) {
                uint8_t start_pkt[5] = { 0x05, 0x20, ++seq, 0x01, 0x00 };
                int actual = 0;
                libusb_interrupt_transfer(handle, GIP_EP_OUT, start_pkt,
                                          sizeof(start_pkt), &actual, 100);
                lastStart = now;
            }
        }

        // Слушаем EP 0x81 (interrupt IN)
        int r = libusb_interrupt_transfer(handle, GIP_EP_IN,
                                          buf, sizeof(buf), &len, 60);
        if (r != LIBUSB_SUCCESS || len <= 0) continue;

        // ── Парсинг входящих сообщений ──────────────────────────────────────

        // Бит ACME (бит 4 байта флагов) = устройство просит ACK
        if (len >= 4 && (buf[1] & 0x10) != 0) {
            // GIP ACK: тип 0x01, флаги 0x20, seq=нашему seq, payload=описание что acked
            uint8_t ack[13] = {
                0x01, 0x20, ++seq, 0x09,
                0x00, buf[0], buf[1], buf[2],
                0x00, 0x00, 0x00, 0x00, 0x00
            };
            int actual = 0;
            libusb_interrupt_transfer(handle, GIP_EP_OUT, ack,
                                      sizeof(ack), &actual, 100);
        }

        // Команда 0x03 = Device Status (настоящее состояние гарнитуры)
        // Байт [4]: биты 7:6 = тип питания: 00=выкл, 01=заряжается, 10=вкл от батареи, 11=вкл от провода
        if (buf[0] == 0x03 && len >= 5) {
            uint8_t power = (buf[4] >> 6) & 0x03;
            if (power >= 1 && !g_headset_connected) {
                g_headset_connected = true;
                std::cout << "\n============================================\n";
                std::cout << ">>> [HEADSET] CONNECTED! Wireless link UP. <<<\n";
                std::cout << "============================================\n\n";
            } else if (power == 0 && g_headset_connected) {
                g_headset_connected = false;
                std::cout << "\n>>> [HEADSET] DISCONNECTED. <<<\n\n";
            }
        }

        // Команда 0x08 subtype 0x03 (Volume Extended от гарнитуры) = подтверждение связи
        // Это ДРУГОЙ 0x08 от гарнитуры, не эхо нашей Audio Control Config!
        // Признак: len >= 5 И buf[4] == 0x03 (control type = Volume Extended)
        if (buf[0] == 0x08 && len >= 5 && buf[4] == 0x03 && !g_headset_connected) {
            g_headset_connected = true;
            std::cout << "\n============================================\n";
            std::cout << ">>> [HEADSET] AUDIO LINK ACTIVE! <<<\n";
            std::cout << "============================================\n\n";
        }
    }

    std::cout << "[GIP Poll] Thread stopped\n";
}

// ─── Speaker thread: WASAPI loopback → ring buffer ───────────────────────────

static void speakerThread(WasapiCapture* cap, SpkRingBuf* spkRing,
                           std::atomic<bool>& running) {
    // 10 мс аудио за один вызов: 48000 / 100 = 480 фреймов
    static int16_t frames[SPK_SAMPLE_RATE / 100 * SPK_CHANNELS];
    const size_t maxFrames = SPK_SAMPLE_RATE / 100;

    std::cout << "[Spk] Thread started\n";
    while (running) {
        size_t got = cap->readPCM16(frames, maxFrames);
        if (got > 0) {
            spkRing->write(reinterpret_cast<uint8_t*>(frames),
                           got * SPK_FRAME_BYTES);

            // Визуализатор: показывает, идёт ли реально звук в буфер
            int64_t sum = 0;
            for (size_t i = 0; i < got * SPK_CHANNELS; ++i)
                sum += std::abs((int)frames[i]);
            if (sum > 2000 * (int64_t)got) {
                std::cout << "\r[Audio] MUSIC DETECTED -> ring buf filled  " << std::flush;
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    std::cout << "\n[Spk] Thread stopped\n";
}

// ─── Mic thread: ring buffer → WASAPI render (CABLE Input) ──────────────────

static void micThread(WasapiRender* rend, MicRingBuf* micRing,
                       std::atomic<bool>& running) {
    static uint8_t  rawBuf[MIC_MS_BYTES * 20];
    static int16_t  pcmBuf[MIC_SAMPLE_RATE / 50];

    std::cout << "[Mic] Thread started\n";
    while (running) {
        size_t available = micRing->available();
        if (available < MIC_MS_BYTES * 2) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        size_t toRead = std::min(available, sizeof(rawBuf));
        toRead = (toRead / MIC_FRAME_BYTES) * MIC_FRAME_BYTES;
        size_t got = micRing->read(rawBuf, toRead);
        size_t frames = got / MIC_FRAME_BYTES;
        std::memcpy(pcmBuf, rawBuf, got);
        rend->writePCM16(pcmBuf, frames);
    }
    std::cout << "[Mic] Thread stopped\n";
}

// ─── Вспомогательные функции ─────────────────────────────────────────────────

static void printUsage(const char* prog) {
    std::cout <<
        "Usage: " << prog << " [options]\n\n"
        "Options:\n"
        "  --mic-device  <name>  WASAPI device for mic output (substring)\n"
        "                        Default: 'CABLE Input' (VB-Cable)\n"
        "  --spk-device  <name>  Capture system audio from this device\n"
        "                        Default: empty = Windows default render loopback\n"
        "  --list-devices        List available WASAPI devices and exit\n";
}

static void listDevices() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* enumerator = nullptr;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                     __uuidof(IMMDeviceEnumerator), (void**)&enumerator);
    if (!enumerator) { std::cerr << "Failed\n"; return; }

    auto listFlow = [&](EDataFlow flow, const char* label) {
        IMMDeviceCollection* col = nullptr;
        enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col);
        UINT count = 0; col->GetCount(&count);
        std::cout << "\n" << label << ":\n";
        for (UINT i = 0; i < count; ++i) {
            IMMDevice* dev = nullptr; col->Item(i, &dev);
            IPropertyStore* props = nullptr; dev->OpenPropertyStore(STGM_READ, &props);
            PROPVARIANT pv; PropVariantInit(&pv);
            props->GetValue(PKEY_Device_FriendlyName, &pv);
            if (pv.vt == VT_LPWSTR)
                std::wcout << L"  [" << i << L"] " << pv.pwszVal << L"\n";
            PropVariantClear(&pv);
            props->Release(); dev->Release();
        }
        col->Release();
    };
    listFlow(eRender,  "Render (playback)");
    listFlow(eCapture, "Capture (recording)");
    enumerator->Release();
}

// ─── main ─────────────────────────────────────────────────────────────────────

int main(int argc, char** argv) {
    std::wstring micDevice = L"CABLE Input";
    std::wstring spkDevice = L"";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            printUsage(argv[0]); return 0;
        } else if (arg == "--list-devices") {
            listDevices(); return 0;
        } else if (arg == "--mic-device" && i + 1 < argc) {
            std::string s = argv[++i];
            micDevice = std::wstring(s.begin(), s.end());
        } else if (arg == "--spk-device" && i + 1 < argc) {
            std::string s = argv[++i];
            spkDevice = std::wstring(s.begin(), s.end());
        }
    }

    std::signal(SIGINT,  signalHandler);
    std::signal(SIGTERM, signalHandler);

    std::cout << "HyperX CloudX Flight PC Bridge\n"
              << "================================\n";

    if (libusb_init(nullptr) != LIBUSB_SUCCESS) {
        std::cerr << "Failed to init libusb\n"; return 1;
    }
    libusb_set_option(nullptr, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_WARNING);

    libusb_device_handle* handle =
        libusb_open_device_with_vid_pid(nullptr, HYPERX_VID, CLOUDX_PID);
    if (!handle) {
        std::cerr << "\n[ERROR] Device not found. Zadig -> libusbK installed?\n";
        libusb_exit(nullptr); return 1;
    }
    std::cout << "[USB] Device opened\n";

    for (int iface = 0; iface <= 1; ++iface) {
        if (libusb_kernel_driver_active(handle, iface) == 1)
            libusb_detach_kernel_driver(handle, iface);
        int r = libusb_claim_interface(handle, iface);
        if (r != LIBUSB_SUCCESS) {
            std::cerr << "[USB] Failed to claim interface " << iface
                      << ": " << libusb_strerror((libusb_error)r) << "\n";
            libusb_close(handle); libusb_exit(nullptr); return 1;
        }
        std::cout << "[USB] Interface " << iface << " claimed\n";
    }

    // GIP handshake (блокирующий)
    {
        GipHandshake gip(handle);
        if (!gip.perform()) {
            std::cerr << "[ERROR] GIP handshake failed\n";
            libusb_close(handle); libusb_exit(nullptr); return 1;
        }
    }

    // Запускаем фоновый poll: держит донгл в режиме поиска, детектит гарнитуру
    std::thread gipPollThr([&]() { gipInterruptThread(handle, g_running); });

    // WASAPI loopback (звук системы → гарнитура)
    WasapiCapture speakerCapture;
    if (!speakerCapture.init(spkDevice, /*loopback=*/true)) {
        std::cerr << "[ERROR] Failed to init speaker capture\n"; return 1;
    }
    if (!speakerCapture.start()) {
        std::cerr << "[ERROR] Failed to start speaker capture\n"; return 1;
    }

    // WASAPI render (микрофон гарнитуры → CABLE Input)
    WasapiRender micRender;
    if (!micRender.init(micDevice)) {
        std::cerr << "[ERROR] Failed to init mic render\n"
                  << "  --> VB-Cable установлен?\n"; return 1;
    }
    if (!micRender.start()) {
        std::cerr << "[ERROR] Failed to start mic render\n"; return 1;
    }

    MicRingBuf micRing;
    SpkRingBuf spkRing;

    UsbAudioBridge bridge(handle, &micRing, &spkRing);
    if (!bridge.start()) {
        std::cerr << "[ERROR] Failed to start USB audio bridge\n"; return 1;
    }

    std::thread usbThread([&]() { bridge.runEventLoop(); });
    std::thread spkThr([&]() { speakerThread(&speakerCapture, &spkRing, g_running); });
    std::thread micThr([&]() { micThread(&micRender, &micRing, g_running); });

    std::cout << "\n[Main] Bridge running. Press Ctrl+C to stop.\n"
              << "       Speaker: system audio --> headset\n"
              << "       Mic:     headset --> "
              << std::string(micDevice.begin(), micDevice.end()) << "\n\n";

    uint64_t last_spk = 0, last_mic = 0;
    while (g_running) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        uint64_t cur_spk = g_spk_iso_count.load();
        uint64_t cur_mic = g_mic_iso_count.load();
        std::cout << "\n[STATS] ISO/sec -> SPK OUT: " << (cur_spk - last_spk)
                  << " | MIC IN: " << (cur_mic - last_mic)
                  << (g_headset_connected ? " | [HEADSET: CONNECTED]" : " | [HEADSET: SEARCHING...]")
                  << "\n";
        last_spk = cur_spk;
        last_mic = cur_mic;
    }

    std::cout << "[Main] Shutting down...\n";
    bridge.stop();
    speakerCapture.stop();
    micRender.stop();

    spkThr.join();
    micThr.join();
    usbThread.join();
    gipPollThr.join();

    libusb_release_interface(handle, 0);
    libusb_release_interface(handle, 1);
    libusb_close(handle);
    libusb_exit(nullptr);
    std::cout << "[Main] Done.\n";
    return 0;
}
