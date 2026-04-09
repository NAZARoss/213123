#pragma once
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <string>
#include <cstdint>

// ─── WasapiCapture ──────────────────────────────────────────────────────────
// Captures audio from a WASAPI device.
//
// Speaker pipeline:
//   [Windows default render device] --(WASAPI loopback)--> WasapiCapture
//   --> ring_buffer_spk --> USB EP 0x02 OUT --> headset speakers
//
// Usage:
//   WasapiCapture cap;
//   cap.init(L"", true);   // empty name = default render device, loopback=true
//   cap.start();
//   int16_t buf[192*2];
//   size_t n = cap.readPCM16(buf, 192); // returns samples per channel
//
class WasapiCapture {
public:
    WasapiCapture();
    ~WasapiCapture();

    // deviceName: empty = default render device.
    //             Otherwise: substring match on friendly device name.
    // loopback: true  = capture everything playing on that render device.
    //           false = capture from a real/virtual capture device.
    bool init(const std::wstring& deviceName, bool loopback);
    bool start();
    void stop();

    // Read available audio, converted to 48 kHz stereo signed 16-bit PCM.
    // Returns number of FRAMES (samples per channel) written.
    // dst must hold at least `maxFrames * 2` int16_t values.
    size_t readPCM16(int16_t* dst, size_t maxFrames);

private:
    IMMDeviceEnumerator* enumerator_ = nullptr;
    IMMDevice*           device_     = nullptr;
    IAudioClient*        client_     = nullptr;
    IAudioCaptureClient* capture_    = nullptr;
    WAVEFORMATEX*        format_     = nullptr;
    bool                 running_    = false;
    bool                 loopback_   = false;

    IMMDevice* findDevice(const std::wstring& name, EDataFlow flow);
    void convertToStereo16(const uint8_t* src, WAVEFORMATEX* fmt,
                           uint32_t frames, int16_t* dst);
};

// ─── WasapiRender ───────────────────────────────────────────────────────────
// Renders audio to a WASAPI device.
//
// Microphone pipeline:
//   headset mic --> USB EP 0x83 IN --> ring_buffer_mic
//   --> WasapiRender --> [VB-Cable Input] --> apps see [CABLE Output] as mic
//
// Usage:
//   WasapiRender rend;
//   rend.init(L"CABLE Input");  // or "VoiceMeeter Input"
//   rend.start();
//   rend.writePCM16(buf, 48);   // 48 frames = 2ms at 24 kHz mono
//
class WasapiRender {
public:
    WasapiRender();
    ~WasapiRender();

    bool init(const std::wstring& deviceName);
    bool start();
    void stop();

    // Write 24 kHz mono signed 16-bit PCM data.
    // src[i] = sample i (mono). Returns true if all frames were queued.
    bool writePCM16(const int16_t* src, size_t frames);

    // How many frames we can accept without blocking
    size_t availableFrames() const;

private:
    IMMDeviceEnumerator* enumerator_  = nullptr;
    IMMDevice*           device_      = nullptr;
    IAudioClient*        client_      = nullptr;
    IAudioRenderClient*  render_      = nullptr;
    WAVEFORMATEX*        format_      = nullptr;
    uint32_t             bufFrames_   = 0;
    bool                 running_     = false;

    IMMDevice* findDevice(const std::wstring& name);
};
