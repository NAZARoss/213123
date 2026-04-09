#include "wasapi.hpp"
#include "gip.hpp"   // for SPK/MIC constants
#include <iostream>
#include <cmath>
#include <algorithm>
#include <functiondiscoverykeys_devpkey.h>

// Helper macros
#define CHECK_HR(hr, msg)  do { if (FAILED(hr)) { \
    std::cerr << "[WASAPI] " << msg << " hr=0x" << std::hex << hr << "\n"; \
    return false; } } while(0)

static const CLSID CLSID_MMDeviceEnumerator_  = __uuidof(MMDeviceEnumerator);
static const IID   IID_IMMDeviceEnumerator_   = __uuidof(IMMDeviceEnumerator);
static const IID   IID_IAudioClient_          = __uuidof(IAudioClient);
static const IID   IID_IAudioCaptureClient_   = __uuidof(IAudioCaptureClient);
static const IID   IID_IAudioRenderClient_    = __uuidof(IAudioRenderClient);

// ─── helpers ─────────────────────────────────────────────────────────────────

// Float -> Int16 with clamping
static inline int16_t f32_to_i16(float f) {
    f = std::max(-1.0f, std::min(1.0f, f));
    return static_cast<int16_t>(f * 32767.0f);
}

// Int16 -> Float
static inline float i16_to_f32(int16_t s) {
    return s / 32768.0f;
}

// Build a WAVEFORMATEXTENSIBLE for the format we want to give WASAPI
static WAVEFORMATEXTENSIBLE makeFormat(uint32_t sampleRate, uint16_t channels,
                                       uint16_t bitsPerSample) {
    WAVEFORMATEXTENSIBLE wfx{};
    wfx.Format.wFormatTag      = WAVE_FORMAT_EXTENSIBLE;
    wfx.Format.nChannels       = channels;
    wfx.Format.nSamplesPerSec  = sampleRate;
    wfx.Format.wBitsPerSample  = bitsPerSample;
    wfx.Format.nBlockAlign     = channels * (bitsPerSample / 8);
    wfx.Format.nAvgBytesPerSec = sampleRate * wfx.Format.nBlockAlign;
    wfx.Format.cbSize          = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wfx.Samples.wValidBitsPerSample = bitsPerSample;
    wfx.dwChannelMask          = (channels == 1) ? SPEAKER_FRONT_CENTER
                                                  : SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    wfx.SubFormat              = KSDATAFORMAT_SUBTYPE_PCM;
    return wfx;
}

// ─── WasapiCapture ───────────────────────────────────────────────────────────

WasapiCapture::WasapiCapture() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
}

WasapiCapture::~WasapiCapture() {
    stop();
    if (format_)   { CoTaskMemFree(format_); format_ = nullptr; }
    if (capture_)  { capture_->Release();    capture_ = nullptr; }
    if (client_)   { client_->Release();     client_  = nullptr; }
    if (device_)   { device_->Release();     device_  = nullptr; }
    if (enumerator_) { enumerator_->Release(); enumerator_ = nullptr; }
}

IMMDevice* WasapiCapture::findDevice(const std::wstring& name, EDataFlow flow) {
    IMMDeviceCollection* col = nullptr;
    HRESULT hr = enumerator_->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col);
    if (FAILED(hr)) return nullptr;

    UINT count = 0;
    col->GetCount(&count);

    for (UINT i = 0; i < count; ++i) {
        IMMDevice* dev = nullptr;
        if (FAILED(col->Item(i, &dev))) continue;

        IPropertyStore* props = nullptr;
        if (FAILED(dev->OpenPropertyStore(STGM_READ, &props))) {
            dev->Release(); continue;
        }

        PROPVARIANT pv;
        PropVariantInit(&pv);
        props->GetValue(PKEY_Device_FriendlyName, &pv);
        props->Release();

        if (pv.vt == VT_LPWSTR && std::wstring(pv.pwszVal).find(name) != std::wstring::npos) {
            PropVariantClear(&pv);
            col->Release();
            return dev; // caller must Release()
        }
        PropVariantClear(&pv);
        dev->Release();
    }
    col->Release();
    return nullptr;
}

bool WasapiCapture::init(const std::wstring& deviceName, bool loopback) {
    loopback_ = loopback;

    HRESULT hr = CoCreateInstance(
        CLSID_MMDeviceEnumerator_, nullptr, CLSCTX_ALL,
        IID_IMMDeviceEnumerator_, (void**)&enumerator_
    );
    CHECK_HR(hr, "CoCreateInstance IMMDeviceEnumerator");

    if (deviceName.empty()) {
        // Default render device (we'll loopback-capture everything playing on it)
        hr = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
        CHECK_HR(hr, "GetDefaultAudioEndpoint (render)");
        std::cout << "[WASAPI] Capture: default render device (loopback)\n";
    } else {
        // Try render devices first (for loopback), then capture devices
        device_ = findDevice(deviceName, eRender);
        if (!device_) device_ = findDevice(deviceName, eCapture);
        if (!device_) {
            std::cerr << "[WASAPI] Device not found: '" << std::string(deviceName.begin(), deviceName.end()) << "'\n";
            return false;
        }
        std::cout << "[WASAPI] Capture: found device '" << std::string(deviceName.begin(), deviceName.end()) << "'\n";
    }

    hr = device_->Activate(IID_IAudioClient_, CLSCTX_ALL, nullptr, (void**)&client_);
    CHECK_HR(hr, "Activate IAudioClient (capture)");

    // Get the mix format WASAPI prefers for this device
    hr = client_->GetMixFormat(&format_);
    CHECK_HR(hr, "GetMixFormat");

    std::cout << "[WASAPI] Capture format: " << format_->nSamplesPerSec << " Hz, "
              << format_->nChannels << " ch, " << format_->wBitsPerSample << "-bit\n";

    DWORD flags = loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;

    hr = client_->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        flags,
        10 * 10000,  // 10 ms buffer in 100-ns units
        0,
        format_,
        nullptr
    );
    CHECK_HR(hr, "Initialize IAudioClient (capture)");

    hr = client_->GetService(IID_IAudioCaptureClient_, (void**)&capture_);
    CHECK_HR(hr, "GetService IAudioCaptureClient");

    return true;
}

bool WasapiCapture::start() {
    if (!client_) return false;
    HRESULT hr = client_->Start();
    CHECK_HR(hr, "IAudioClient::Start (capture)");
    running_ = true;
    return true;
}

void WasapiCapture::stop() {
    if (running_ && client_) {
        client_->Stop();
        running_ = false;
    }
}

// Convert whatever WASAPI gives us (float/int, any channel count, any rate)
// to 48 kHz stereo int16.  Simple but functional – no fancy resampling yet.
void WasapiCapture::convertToStereo16(const uint8_t* src, WAVEFORMATEX* fmt,
                                       uint32_t frames, int16_t* dst) {
    const bool isFloat  = (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
                       || (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                           reinterpret_cast<WAVEFORMATEXTENSIBLE*>(fmt)->SubFormat
                           == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    const uint32_t ch   = fmt->nChannels;
    const uint32_t bps  = fmt->wBitsPerSample / 8;
    const uint32_t stride = ch * bps;

    for (uint32_t f = 0; f < frames; ++f) {
        const uint8_t* frame = src + f * stride;

        // Sample left channel
        int16_t left  = 0;
        int16_t right = 0;

        auto getSample = [&](uint32_t chanIdx) -> int16_t {
            const uint8_t* s = frame + chanIdx * bps;
            if (isFloat && bps == 4) {
                float v; std::memcpy(&v, s, 4);
                return f32_to_i16(v);
            } else if (!isFloat && bps == 2) {
                int16_t v; std::memcpy(&v, s, 2);
                return v;
            } else if (!isFloat && bps == 4) {
                int32_t v; std::memcpy(&v, s, 4);
                return (int16_t)(v >> 16);
            }
            return 0;
        };

        left  = getSample(0);
        right = (ch >= 2) ? getSample(1) : left;

        dst[f * 2 + 0] = left;
        dst[f * 2 + 1] = right;
    }
}

size_t WasapiCapture::readPCM16(int16_t* dst, size_t maxFrames) {
    if (!capture_ || !running_) return 0;

    size_t totalFrames = 0;

    UINT32  packetSize = 0;
    while (SUCCEEDED(capture_->GetNextPacketSize(&packetSize)) && packetSize > 0) {
        BYTE*  data   = nullptr;
        UINT32 frames = 0;
        DWORD  flags  = 0;

        HRESULT hr = capture_->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
        if (FAILED(hr)) break;

        const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
        const size_t toWrite = std::min((size_t)frames, maxFrames - totalFrames);

        if (!silent && data) {
            convertToStereo16(data, format_, (uint32_t)toWrite, dst + totalFrames * 2);
        } else {
            std::memset(dst + totalFrames * 2, 0, toWrite * 2 * sizeof(int16_t));
        }

        capture_->ReleaseBuffer(frames);
        totalFrames += toWrite;
        if (totalFrames >= maxFrames) break;
    }

    return totalFrames;
}

// ─── WasapiRender ────────────────────────────────────────────────────────────

WasapiRender::WasapiRender() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
}

WasapiRender::~WasapiRender() {
    stop();
    if (format_)   { CoTaskMemFree(format_); format_ = nullptr; }
    if (render_)   { render_->Release();     render_  = nullptr; }
    if (client_)   { client_->Release();     client_  = nullptr; }
    if (device_)   { device_->Release();     device_  = nullptr; }
    if (enumerator_) { enumerator_->Release(); enumerator_ = nullptr; }
}

IMMDevice* WasapiRender::findDevice(const std::wstring& name) {
    IMMDeviceCollection* col = nullptr;
    HRESULT hr = enumerator_->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col);
    if (FAILED(hr)) return nullptr;

    UINT count = 0;
    col->GetCount(&count);

    for (UINT i = 0; i < count; ++i) {
        IMMDevice* dev = nullptr;
        if (FAILED(col->Item(i, &dev))) continue;

        IPropertyStore* props = nullptr;
        if (FAILED(dev->OpenPropertyStore(STGM_READ, &props))) {
            dev->Release(); continue;
        }

        PROPVARIANT pv;
        PropVariantInit(&pv);
        props->GetValue(PKEY_Device_FriendlyName, &pv);
        props->Release();

        if (pv.vt == VT_LPWSTR && std::wstring(pv.pwszVal).find(name) != std::wstring::npos) {
            PropVariantClear(&pv);
            col->Release();
            return dev;
        }
        PropVariantClear(&pv);
        dev->Release();
    }
    col->Release();
    return nullptr;
}

bool WasapiRender::init(const std::wstring& deviceName) {
    HRESULT hr = CoCreateInstance(
        CLSID_MMDeviceEnumerator_, nullptr, CLSCTX_ALL,
        IID_IMMDeviceEnumerator_, (void**)&enumerator_
    );
    CHECK_HR(hr, "CoCreateInstance IMMDeviceEnumerator (render)");

    if (deviceName.empty()) {
        hr = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
        CHECK_HR(hr, "GetDefaultAudioEndpoint (render)");
        std::cout << "[WASAPI] Render: default render device\n";
    } else {
        device_ = findDevice(deviceName);
        if (!device_) {
            std::cerr << "[WASAPI] Render device not found: '"
                      << std::string(deviceName.begin(), deviceName.end()) << "'\n";
            return false;
        }
        std::cout << "[WASAPI] Render: found device '"
                  << std::string(deviceName.begin(), deviceName.end()) << "'\n";
    }

    hr = device_->Activate(IID_IAudioClient_, CLSCTX_ALL, nullptr, (void**)&client_);
    CHECK_HR(hr, "Activate IAudioClient (render)");

    hr = client_->GetMixFormat(&format_);
    CHECK_HR(hr, "GetMixFormat (render)");

    std::cout << "[WASAPI] Render format: " << format_->nSamplesPerSec << " Hz, "
              << format_->nChannels << " ch, " << format_->wBitsPerSample << "-bit\n";

    hr = client_->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        0,
        10 * 10000, // 10 ms
        0,
        format_,
        nullptr
    );
    CHECK_HR(hr, "Initialize IAudioClient (render)");

    hr = client_->GetBufferSize(&bufFrames_);
    CHECK_HR(hr, "GetBufferSize");

    hr = client_->GetService(IID_IAudioRenderClient_, (void**)&render_);
    CHECK_HR(hr, "GetService IAudioRenderClient");

    return true;
}

bool WasapiRender::start() {
    if (!client_) return false;
    // Pre-fill with silence
    BYTE* data = nullptr;
    render_->GetBuffer(bufFrames_, &data);
    if (data) std::memset(data, 0, bufFrames_ * format_->nBlockAlign);
    render_->ReleaseBuffer(bufFrames_, AUDCLNT_BUFFERFLAGS_SILENT);

    HRESULT hr = client_->Start();
    CHECK_HR(hr, "IAudioClient::Start (render)");
    running_ = true;
    return true;
}

void WasapiRender::stop() {
    if (running_ && client_) {
        client_->Stop();
        running_ = false;
    }
}

size_t WasapiRender::availableFrames() const {
    if (!client_) return 0;
    UINT32 padding = 0;
    client_->GetCurrentPadding(&padding);
    return (bufFrames_ > padding) ? bufFrames_ - padding : 0;
}

bool WasapiRender::writePCM16(const int16_t* src, size_t frames) {
    if (!render_ || !running_) return false;

    UINT32 padding = 0;
    HRESULT hr = client_->GetCurrentPadding(&padding);
    if (FAILED(hr)) return false;

    const UINT32 available = bufFrames_ - padding;
    if (available == 0) return true; // Buffer full, skip (prefer dropping to blocking)

    const uint32_t destRate = format_->nSamplesPerSec;
    const uint32_t srcRate  = MIC_SAMPLE_RATE; // 24000
    const uint32_t srcCh    = MIC_CHANNELS;    // 1
    const uint32_t dstCh    = format_->nChannels;
    const bool     dstFloat = (format_->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
                           || (format_->wFormatTag == WAVE_FORMAT_EXTENSIBLE);

    // Simple nearest-neighbour rate conversion (good enough for voice)
    const uint32_t outFrames = std::min((uint32_t)(frames * destRate / srcRate), available);

    BYTE* buf = nullptr;
    hr = render_->GetBuffer(outFrames, &buf);
    if (FAILED(hr) || !buf) return false;

    for (uint32_t of = 0; of < outFrames; ++of) {
        // Map output frame back to source frame
        uint32_t sf = (uint32_t)((uint64_t)of * srcRate / destRate);
        sf = std::min(sf, (uint32_t)(frames - 1));
        int16_t mono = src[sf];

        for (uint32_t c = 0; c < dstCh; ++c) {
            if (dstFloat && format_->wBitsPerSample == 32) {
                float fv = i16_to_f32(mono);
                std::memcpy(buf + (of * dstCh + c) * 4, &fv, 4);
            } else if (format_->wBitsPerSample == 16) {
                std::memcpy(buf + (of * dstCh + c) * 2, &mono, 2);
            } else if (format_->wBitsPerSample == 32) {
                int32_t iv = (int32_t)mono << 16;
                std::memcpy(buf + (of * dstCh + c) * 4, &iv, 4);
            }
        }
    }

    render_->ReleaseBuffer(outFrames, 0);
    return true;
}
