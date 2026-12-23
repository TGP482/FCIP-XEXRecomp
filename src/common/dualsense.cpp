#include "common/dualsense.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <audioclient.h>
#include <cfgmgr32.h>
#include <mmdeviceapi.h>
#include <initguid.h>
#include <devpkey.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>
#include <xaudio2.h>

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_hidapi.h>
#include <SDL3/SDL_init.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"

#pragma comment(lib, "cfgmgr32.lib")

namespace fcip::dualsense {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr uint32_t kRate = 48000;
constexpr uint32_t kActuatorChannels = 4;
constexpr uint32_t kAudioBlocks = 4;
constexpr auto kSilenceOnInactive = 250ms;

constexpr EffectReport HapticMode() {
    constexpr uint8_t kLowPassAndMotorPower = 0x20 | 0x40;
    EffectReport report{};
    report[1] = kLowPassAndMotorPower;
    report[39] = 1;
    return report;
}

struct State {
    int port = -1;
    uint32_t device = 0;
    Weapon weapon = Weapon::Off;
    bool haptics = false;
    uint32_t haptic_strength = 100;
    uint32_t trigger_pulse_strength = 100;
    Clock::time_point received{};
};

std::mutex g_settings_lock;
State g_settings;
ShotPulses g_shot_pulses;
std::atomic<int> g_haptic_port{-1};
std::atomic<uint32_t> g_haptic_generation{0};
std::atomic<uint32_t> g_haptic_strength{100};
std::atomic<uint32_t> g_rumble{0};
std::atomic<uint16_t> g_strike{0};
std::atomic<Clock::duration::rep> g_damage_until{0};

struct AudioQueue {
    std::array<Frame, kAudioBlocks> frames{};
    std::atomic<uint32_t> write{0};
    std::atomic<uint32_t> read{0};

    void Push(const Frame& frame) {
        const auto index = write.load(std::memory_order_relaxed);
        if (index - read.load(std::memory_order_acquire) >= kAudioBlocks) {
            return;
        }
        frames[index % kAudioBlocks] = frame;
        write.store(index + 1, std::memory_order_release);
    }

    bool Pop(Frame& frame) {
        const auto index = read.load(std::memory_order_relaxed);
        if (index == write.load(std::memory_order_acquire)) {
            return false;
        }
        frame = frames[index % kAudioBlocks];
        read.store(index + 1, std::memory_order_release);
        return true;
    }

    void Discard() {
        read.store(write.load(std::memory_order_acquire), std::memory_order_release);
    }
};

AudioQueue g_audio;

bool ReadContainer(const std::string& path, GUID& container) {
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, nullptr, 0);
    if (count <= 1) {
        return false;
    }
    std::wstring wide(size_t(count), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, wide.data(), count)) {
        return false;
    }
    wchar_t instance[MAX_DEVICE_ID_LEN]{};
    ULONG bytes = sizeof(instance);
    DEVPROPTYPE type = 0;
    const auto name = CM_Get_Device_Interface_PropertyW(wide.c_str(), &DEVPKEY_Device_InstanceId, &type,
                                                        reinterpret_cast<BYTE*>(instance), &bytes, 0);
    if (name != CR_SUCCESS || type != DEVPROP_TYPE_STRING) {
        return false;
    }

    DEVINST node = 0;
    if (CM_Locate_DevNodeW(&node, instance, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
        return false;
    }
    bytes = sizeof(container);
    return CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_ContainerId, &type,
                                    reinterpret_cast<BYTE*>(&container), &bytes, 0) == CR_SUCCESS &&
           type == DEVPROP_TYPE_GUID && bytes == sizeof(container) && !IsEqualGUID(container, GUID_NULL);
}

bool SameContainer(IMMDevice& device, const GUID& container) {
    ComPtr<IPropertyStore> store;
    if (FAILED(device.OpenPropertyStore(STGM_READ, &store))) {
        return false;
    }
    PROPVARIANT property{};
    const HRESULT result = store->GetValue(PKEY_Device_ContainerId, &property);
    const bool match = SUCCEEDED(result) && property.vt == VT_CLSID && property.puuid &&
                       IsEqualGUID(*property.puuid, container);
    PropVariantClear(&property);
    return match;
}

constexpr uint32_t kBluetoothRate = 3000;
constexpr uint32_t kBluetoothFrames = 32;
constexpr uint32_t kDownsample = kRate / kBluetoothRate;
constexpr auto kBluetoothPeriod = std::chrono::nanoseconds(1'000'000'000ull * kBluetoothFrames / kBluetoothRate);
constexpr size_t kBluetoothSampleOffset = 13;
constexpr uint8_t kControllerQueueFrames = 16;
using BluetoothSamples = std::array<uint8_t, kBluetoothFrames * 2>;
using BluetoothReport = std::array<uint8_t, 142>;

static_assert(kFrames * 2 == kBluetoothFrames * kDownsample);

constexpr auto kCrcTable = [] {
    std::array<uint32_t, 256> table{};
    for (uint32_t i = 0; i < table.size(); ++i) {
        uint32_t value = i;
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t carry = value & 1u;
            value = (value >> 1) ^ (0xEDB88320u & (0u - carry));
        }
        table[i] = value;
    }
    return table;
}();

constexpr BluetoothReport EncodeBluetooth(const BluetoothSamples& samples, uint8_t counter) {
    BluetoothReport report{0x32, uint8_t(counter << 4), 0x91, 0x07, 0xFE};
    std::fill(report.begin() + 5, report.begin() + 10, kControllerQueueFrames);
    report[10] = counter;
    report[11] = 0x92;
    report[12] = uint8_t(samples.size());
    std::ranges::copy(samples, report.begin() + kBluetoothSampleOffset);
    constexpr size_t crc_offset = BluetoothReport{}.size() - sizeof(uint32_t);
    uint32_t crc = 0x00FFFFFFu ^ kCrcTable[0xFFu ^ 0xA2u];
    for (size_t i = 0; i < crc_offset; ++i) {
        crc = (crc >> 8) ^ kCrcTable[(crc ^ report[i]) & 0xFFu];
    }
    crc = ~crc;
    for (size_t i = 0; i < sizeof(crc); ++i) {
        report[crc_offset + i] = uint8_t(crc >> (8 * i));
    }
    return report;
}

constexpr auto kBluetoothProbe = EncodeBluetooth({0x40, 0xC0}, 7);
static_assert(kBluetoothProbe[0] == 0x32 && kBluetoothProbe[1] == 0x70 && kBluetoothProbe[10] == 7);
static_assert(kBluetoothProbe[12] == 64 && kBluetoothProbe[13] == 0x40 && kBluetoothProbe[14] == 0xC0);
static_assert(kBluetoothProbe[138] == 0x58 && kBluetoothProbe[139] == 0x69 &&
              kBluetoothProbe[140] == 0xB3 && kBluetoothProbe[141] == 0xC7);

class BluetoothHaptics {
public:
    ~BluetoothHaptics() {
        if (hid_ && playing_) {
            Write({});
        }
    }

    bool Open(const std::string& path) {
        hid_.reset(SDL_hid_open_path(path.c_str()));
        const auto* detail = hid_ ? SDL_hid_get_device_info(hid_.get()) : nullptr;
        if (!detail || detail->bus_type != SDL_HID_API_BUS_BLUETOOTH) {
            return false;
        }
        next_report_ = Clock::now();
        return Write({});
    }

    bool Room() const { return Clock::now() >= next_report_; }

    Clock::time_point Wake(Clock::time_point poll) const {
        const auto now = Clock::now();
        if (next_report_ <= now) {
            return poll;
        }
        return std::min(poll, next_report_);
    }

    bool Output(const Frame& frame) {
        for (size_t i = 0; i < kFrames; i += kDownsample) {
            std::array<float, 2> sum{};
            for (size_t j = i; j < i + kDownsample; ++j) {
                sum[0] += frame[j * 2];
                sum[1] += frame[j * 2 + 1];
            }
            for (float value : sum) {
                float sample = value / float(kDownsample);
                if (!std::isfinite(sample)) {
                    sample = 0.0f;
                }
                samples_[filled_++] = uint8_t(std::lround(127.0f * std::clamp(sample, -kHapticLimit, kHapticLimit)));
            }
        }
        if (filled_ < samples_.size()) {
            return true;
        }
        filled_ = 0;
        const auto now = Clock::now();
        if (now - next_report_ >= kBluetoothPeriod) {
            next_report_ = now;
        }
        next_report_ += kBluetoothPeriod;
        const bool signal = std::ranges::any_of(samples_, [](uint8_t sample) { return sample != 0; });
        if ((signal || playing_) && !Write(samples_)) {
            playing_ = false;
            return false;
        }
        playing_ = signal;
        if (signal && !reported_signal_) {
            reported_signal_ = true;
            LOGR("DualSense: Bluetooth actuator samples submitted");
        }
        return true;
    }

private:
    bool Write(const BluetoothSamples& samples) {
        const auto report = EncodeBluetooth(samples, counter_++);
        return SDL_hid_write(hid_.get(), report.data(), report.size()) >= int(report.size());
    }

    std::unique_ptr<SDL_hid_device, decltype(&SDL_hid_close)> hid_{nullptr, SDL_hid_close};
    BluetoothSamples samples_{};
    size_t filled_ = 0;
    uint8_t counter_ = 0;
    bool playing_ = false;
    bool reported_signal_ = false;
    Clock::time_point next_report_{};
};

class Endpoint {
public:
    ~Endpoint() {
        if (voice_) {
            voice_->DestroyVoice();
        }
        if (master_) {
            master_->DestroyVoice();
        }
    }

    bool Open(const Device& device) {
        if (device.transport == Transport::Bluetooth) {
            bluetooth_.emplace();
            return bluetooth_->Open(device.path);
        }
        if (device.transport != Transport::Usb) {
            return false;
        }
        GUID container{};
        if (!ReadContainer(device.path, container)) {
            return false;
        }
        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDeviceCollection> collection;
        UINT count = 0;
        const HRESULT created = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                                 IID_PPV_ARGS(&enumerator));
        if (FAILED(created) || FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) ||
            FAILED(collection->GetCount(&count))) {
            return false;
        }
        for (UINT i = 0; i < count; ++i) {
            ComPtr<IMMDevice> endpoint_device;
            if (FAILED(collection->Item(i, &endpoint_device)) || !SameContainer(*endpoint_device.Get(), container)) {
                continue;
            }
            return OpenDevice(*endpoint_device.Get());
        }
        return false;
    }

    bool Room() const {
        if (bluetooth_) {
            return bluetooth_->Room();
        }
        XAUDIO2_VOICE_STATE state{};
        voice_->GetState(&state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        return state.BuffersQueued < 2;
    }

    bool Output(const Frame& frame) {
        if (bluetooth_) {
            return bluetooth_->Output(frame);
        }
        auto& buffer = data_[next_];
        for (size_t i = 0; i < kFrames; ++i) {
            buffer[i * 4 + 2] = frame[i * 2];
            buffer[i * 4 + 3] = frame[i * 2 + 1];
        }
        XAUDIO2_BUFFER packet{};
        packet.AudioBytes = sizeof(buffer);
        packet.pAudioData = reinterpret_cast<const BYTE*>(buffer.data());
        if (FAILED(voice_->SubmitSourceBuffer(&packet))) {
            return false;
        }
        next_ = (next_ + 1) % data_.size();
        return true;
    }

    Clock::time_point Wake() const {
        const auto poll = Clock::now() + 4ms;
        if (bluetooth_) {
            return bluetooth_->Wake(poll);
        }
        return poll;
    }

private:
    bool OpenDevice(IMMDevice& device) {
        ComPtr<IAudioClient> client;
        const HRESULT active = device.Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr,
                                               reinterpret_cast<void**>(client.GetAddressOf()));
        WAVEFORMATEX* mix = nullptr;
        if (FAILED(active) || FAILED(client->GetMixFormat(&mix))) {
            return false;
        }
        DWORD channels = 0;
        if (mix->nChannels == kActuatorChannels && mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
            mix->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
            channels = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mix)->dwChannelMask;
        }
        CoTaskMemFree(mix);
        constexpr DWORD kFront = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
        constexpr DWORD kBack = SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
        constexpr DWORD kSide = SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;
        if (channels != (kFront | kBack) && channels != (kFront | kSide)) {
            return false;
        }
        LPWSTR id = nullptr;
        if (FAILED(device.GetId(&id))) {
            return false;
        }
        const HRESULT engine = XAudio2Create(&engine_, 0, XAUDIO2_DEFAULT_PROCESSOR);
        HRESULT master = engine;
        if (SUCCEEDED(engine)) {
            master = engine_->CreateMasteringVoice(&master_, kActuatorChannels, kRate, 0, id);
        }
        CoTaskMemFree(id);
        if (FAILED(master)) {
            return false;
        }
        WAVEFORMATEXTENSIBLE format{};
        format.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        format.Format.nChannels = kActuatorChannels;
        format.Format.nSamplesPerSec = kRate;
        format.Format.wBitsPerSample = 32;
        format.Format.nBlockAlign = kActuatorChannels * sizeof(float);
        format.Format.nAvgBytesPerSec = kRate * format.Format.nBlockAlign;
        format.Format.cbSize = sizeof(format) - sizeof(WAVEFORMATEX);
        format.Samples.wValidBitsPerSample = 32;
        format.dwChannelMask = channels;
        format.SubFormat = {0x00000003, 0, 0x0010, {0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71}};
        return SUCCEEDED(engine_->CreateSourceVoice(&voice_, &format.Format)) && SUCCEEDED(voice_->Start());
    }

    ComPtr<IXAudio2> engine_;
    std::optional<BluetoothHaptics> bluetooth_;
    IXAudio2MasteringVoice* master_ = nullptr;
    IXAudio2SourceVoice* voice_ = nullptr;
    std::array<std::array<float, kFrames * kActuatorChannels>, 4> data_{};
    size_t next_ = 0;
};

void ClearHaptics() {
    g_haptic_port.store(-1, std::memory_order_release);
    g_rumble.store(0, std::memory_order_relaxed);
    g_strike.store(0, std::memory_order_relaxed);
    g_damage_until.store(0, std::memory_order_relaxed);
    g_haptic_generation.fetch_add(1, std::memory_order_relaxed);
}

struct JoystickLock {
    JoystickLock() { SDL_LockJoysticks(); }
    ~JoystickLock() { SDL_UnlockJoysticks(); }
};

bool IsDualSense(SDL_Gamepad* pad) {
    return pad && SDL_GamepadConnected(pad) && SDL_GetGamepadVendor(pad) == 0x054C &&
           SDL_GetGamepadType(pad) == SDL_GAMEPAD_TYPE_PS5;
}

Device FindDevice(uint32_t id) {
    if (!id || !SDL_WasInit(SDL_INIT_GAMEPAD)) {
        return {};
    }
    JoystickLock lock;
    SDL_Gamepad* pad = SDL_GetGamepadFromID(id);
    if (!IsDualSense(pad)) {
        return {};
    }
    Device device;
    device.id = id;
    const auto state = SDL_GetGamepadConnectionState(pad);
    if (state == SDL_JOYSTICK_CONNECTION_WIRED) {
        device.transport = Transport::Usb;
    }
    if (state == SDL_JOYSTICK_CONNECTION_WIRELESS) {
        device.transport = Transport::Bluetooth;
    }
    if (const char* path = SDL_GetGamepadPath(pad)) {
        device.path = path;
    }
    return device;
}

bool SendEffect(uint32_t id, const EffectReport& report, EffectTiming timing) {
    if (!SDL_WasInit(SDL_INIT_GAMEPAD)) {
        return false;
    }
    JoystickLock lock;
    SDL_Gamepad* pad = SDL_GetGamepadFromID(id);
    if (!IsDualSense(pad)) {
        return false;
    }
    if (timing == EffectTiming::WhenReleased) {
        const auto left = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) >> 7;
        const auto right = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) >> 7;
        const bool left_held = (report[0] & kLeftTriggerEffect) && left > kTriggerRest;
        const bool right_held = (report[0] & kRightTriggerEffect) && right > kTriggerRest;
        if (left_held || right_held) {
            return false;
        }
    }
    if (timing == EffectTiming::HapticMode && !SDL_RumbleGamepad(pad, 0, 0, 0)) {
        return false;
    }
    return SDL_SendGamepadEffect(pad, report.data(), int(report.size()));
}

void Run(std::stop_token stop) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Device device;
    Weapon sent = Weapon::Off;
    uint8_t sent_pulses = 0;
    std::unique_ptr<Endpoint> endpoint;
    auto scan = Clock::time_point{};
    auto audio_scan = Clock::time_point{};
    auto last_output = Clock::time_point{};
    int previous_port = -1;
    uint32_t previous_device = 0;
    while (!stop.stop_requested()) {
        const auto now = Clock::now();
        State state;
        uint8_t pulsing = 0;
        {
            std::lock_guard lock(g_settings_lock);
            state = g_settings;
            pulsing = g_shot_pulses.Active(now);
        }
        const bool active = state.port >= 0 && now - state.received <= kSilenceOnInactive;
        const bool stopped = !active && device.id;
        if (stopped || state.port != previous_port || state.device != previous_device || now >= scan) {
            Device found;
            if (active) {
                found = FindDevice(state.device);
            }
            if (found.id != device.id || state.port != previous_port) {
                if (device.id) {
                    SendEffect(device.id, Triggers(Weapon::Off), EffectTiming::Immediate);
                }
                sent = Weapon::Off;
                sent_pulses = 0;
                pulsing = 0;
                ClearHaptics();
                endpoint.reset();
                g_audio.Discard();
                audio_scan = now;
                device = std::move(found);
            }
            previous_port = state.port;
            previous_device = state.device;
            scan = now + 500ms;
        }
        if ((!active || !state.haptics) && endpoint) {
            ClearHaptics();
            endpoint.reset();
            g_audio.Discard();
        }
        const bool available = device.transport == Transport::Bluetooth ||
                               (device.transport == Transport::Usb && SUCCEEDED(com));
        const bool open_audio = active && device.id && available && state.haptics && !endpoint && now >= audio_scan;
        if (open_audio) {
            audio_scan = now + 2s;
            auto next = std::make_unique<Endpoint>();
            if (next->Open(device) && SendEffect(device.id, HapticMode(), EffectTiming::HapticMode)) {
                endpoint = std::move(next);
                last_output = now;
                LOGR("DualSense: %s haptic output opened",
                     device.transport == Transport::Bluetooth ? "Bluetooth" : "USB");
            }
        }
        if (endpoint) {
            g_haptic_strength.store(state.haptic_strength, std::memory_order_relaxed);
            g_haptic_port.store(state.port, std::memory_order_release);
        }
        Weapon requested = active ? state.weapon : Weapon::Off;
        const bool switching = sent != requested;
        const bool interrupt = requested == Weapon::Off;
        if (device.id && switching && (!sent_pulses || interrupt)) {
            auto timing = interrupt ? EffectTiming::Immediate : EffectTiming::WhenReleased;
            if (SendEffect(device.id, TriggerUpdate(sent, requested), timing)) {
                sent = requested;
                sent_pulses = 0;
            }
        }
        if (sent != requested || requested == Weapon::Off) {
            pulsing = 0;
        }
        const uint8_t changed = sent_pulses ^ pulsing;
        if (device.id && changed &&
            SendEffect(device.id, TriggerPulses(sent, pulsing, changed, state.trigger_pulse_strength),
                       EffectTiming::Immediate)) {
            sent_pulses = pulsing;
        }
        Frame frame{};
        while (endpoint && endpoint->Room() && g_audio.Pop(frame)) {
            if (!endpoint->Output(frame)) {
                ClearHaptics();
                endpoint.reset();
                break;
            }
            last_output = now;
        }
        if (endpoint && now - last_output >= 250ms && !endpoint->Room()) {
            ClearHaptics();
            endpoint.reset();
        }
        if (!endpoint) {
            g_audio.Discard();
            if (requested != Weapon::Off || sent != Weapon::Off) {
                std::this_thread::sleep_for(4ms);
                continue;
            }
            std::this_thread::sleep_for(20ms);
            continue;
        }
        std::this_thread::sleep_until(endpoint->Wake());
    }
    if (device.id) {
        SendEffect(device.id, Triggers(Weapon::Off), EffectTiming::Immediate);
    }
    ClearHaptics();
    endpoint.reset();
    if (SUCCEEDED(com)) {
        CoUninitialize();
    }
}

using PacketFormat = std::array<uint32_t, 4>;

struct TrackSignature {
    PacketFormat format;
    uint64_t hash;
    Track track;
};

constexpr auto kTrackSignatures = [] {
    std::array signatures{
        TrackSignature{{32000, 18432, 1, 0}, 0x99aa38d154f6ea19, Track::Reload},
        TrackSignature{{22000, 4096, 1, 0}, 0x0abb66431f58333c, Track::Landing},
        TrackSignature{{32000, 14336, 1, 0}, 0x84b0cff00e0f407d, Track::Splash},
        TrackSignature{{16000, 10240, 1, 0}, 0xbf98f5174019d7a7, Track::SwimStroke},
        TrackSignature{{16000, 10240, 1, 0}, 0x5fb442c88f8c09ef, Track::SwimStroke},
        TrackSignature{{32000, 30720, 1, 0}, 0x3f71e43962f2b3bf, Track::Reload},
        TrackSignature{{32000, 24576, 1, 0}, 0x50d47a2d1de5be34, Track::Reload},
        TrackSignature{{32000, 28672, 1, 0}, 0x52583574d98f3d7b, Track::Reload},
        TrackSignature{{32000, 26624, 1, 0}, 0x8373e4541b1103e2, Track::Reload},
        TrackSignature{{32000, 40960, 1, 0}, 0xec8fd3f63db52be8, Track::Reload},
        TrackSignature{{32000, 32768, 1, 0}, 0x0ca7d8a07875f233, Track::Reload},
        TrackSignature{{32000, 34816, 1, 0}, 0xebc5c301de88c008, Track::Reload},
        TrackSignature{{32000, 6144, 1, 0}, 0x38c94a61358c4ec1, Track::Reload},
        TrackSignature{{32000, 6144, 1, 0}, 0xb2d1f2fd4eb70a97, Track::Reload},
        TrackSignature{{32000, 43008, 1, 0}, 0xa3d66bda51371887, Track::Reload},
        TrackSignature{{32000, 47104, 1, 0}, 0xe8c325a9e3efb7e4, Track::Explosion},
        TrackSignature{{32000, 49152, 1, 0}, 0xfe3750d6d9d77fa3, Track::Explosion},
        TrackSignature{{26000, 67584, 1, 0}, 0xbf3001db9dac15bb, Track::Explosion},
        TrackSignature{{29000, 45056, 1, 0}, 0x1e67e8993140f009, Track::GrenadeBlast},
        TrackSignature{{22050, 14336, 1, 0}, 0x6ecca8a7e839219f, Track::GrenadePrepare},
        TrackSignature{{24000, 4096, 1, 0}, 0xe9bcf69c83d99223, Track::Damage},
        TrackSignature{{24000, 4096, 1, 0}, 0x275e8b0a60d92295, Track::Damage},
        TrackSignature{{24000, 8192, 1, 0}, 0xa9be79f6bcbadf59, Track::Damage},
        TrackSignature{{24000, 22528, 1, 0}, 0x33eb3959a7ac0387, Track::Damage},
        TrackSignature{{24000, 30720, 1, 0}, 0x816981376a17e2de, Track::Damage},
        TrackSignature{{24000, 12288, 1, 0}, 0x4338d3389a2807a3, Track::Damage},
        TrackSignature{{24000, 18432, 1, 0}, 0x3f7bca7515acde66, Track::Damage},
        TrackSignature{{24000, 32768, 1, 0}, 0x8d1acd3c75e36359, Track::Damage},
        TrackSignature{{24000, 12288, 1, 0}, 0x6810e36d13b9ca16, Track::Damage},
        TrackSignature{{16000, 4096, 1, 0}, 0x81eaf5402b0e2ccb, Track::Damage},
        TrackSignature{{16000, 8192, 1, 0}, 0xb54ebc683a8b4dc9, Track::Damage},
        TrackSignature{{16000, 4096, 1, 0}, 0xb471c7fa761e59dc, Track::Damage},
        TrackSignature{{16000, 6144, 1, 0}, 0x28596dc2bdfec06c, Track::Damage},
        TrackSignature{{48000, 10240, 1, 0}, 0xa2167a591c8446ba, Track::Suspension},
        TrackSignature{{24000, 12288, 1, 0}, 0xbe33c60ddba4b0a4, Track::Suspension},
        TrackSignature{{24000, 20480, 1, 0}, 0x7f9d2b988c0fa018, Track::Suspension},
        TrackSignature{{24000, 10240, 1, 0}, 0x8cb9359dd1f90f73, Track::Suspension},
        TrackSignature{{24000, 14336, 1, 0}, 0xbc7550c7265a37cb, Track::Suspension},
        TrackSignature{{48000, 14336, 1, 0}, 0x985bcc23bf2bccd5, Track::VehicleCollision},
        TrackSignature{{48000, 14336, 1, 0}, 0x02636abb965c98ec, Track::VehicleCollision},
        TrackSignature{{48000, 20480, 1, 0}, 0x85e133964a90bba8, Track::VehicleCollision},
        TrackSignature{{24000, 16384, 1, 0}, 0xc2e89b55cd58c1ce, Track::VehicleCollision},
        TrackSignature{{24000, 16384, 1, 0}, 0x16697a96f68b9e0b, Track::VehicleCollision},
        TrackSignature{{24000, 16384, 1, 0}, 0x446760feec3b87ba, Track::VehicleCollision},
        TrackSignature{{32000, 18432, 1, 0}, 0x5cebaf2eda6b6d5c, Track::Landing},
        TrackSignature{{24000, 4096, 1, 0}, 0x8665b466d292e9ac, Track::Damage},
    };
    std::ranges::sort(signatures, {}, &TrackSignature::format);
    return signatures;
}();

struct Response {
    float gain;
    uint32_t duration = 0;
    float audible_floor = 0.068f;
    float high_step = 0.03347f;
    float peak = std::numeric_limits<float>::max();
};

constexpr Response ResponseFor(Track track) {
    constexpr uint32_t kMillisecond = kRate / 1000;
    switch (track) {
        case Track::Explosion: return {0.78f, 290 * kMillisecond};
        case Track::GrenadeBlast: return {0.78f, 290 * kMillisecond, 0.014f};
        case Track::GrenadePrepare: return {0.30f, 285 * kMillisecond, 0.02f};
        case Track::Damage: return {0.45f, 140 * kMillisecond, 0.02f};
        case Track::Suspension: return {0.48f, 170 * kMillisecond, 0.035f};
        case Track::VehicleCollision: return {0.65f, 190 * kMillisecond, 0.035f};
        case Track::Landing: return {0.8f};
        case Track::Splash: return {.gain = 1.08f, .duration = 220 * kMillisecond, .peak = 0.075f};
        case Track::SwimStroke: return {.gain = 1.15f, .duration = 210 * kMillisecond, .peak = 0.045f};
        case Track::Shot: return {0.58f, 64 * kMillisecond, 0.02f, 0.036f, 0.20f};
        case Track::HeavyShot: return {0.78f, 118 * kMillisecond, 0.02f, 0.024f, 0.27f};
        case Track::Reload: return {.gain = 0.73f, .high_step = 0.09f};
        case Track::None: return {};
    }
    return {};
}

}  // namespace

PadInfo PadForPort(int port) {
    const int slot = (port >= 0 && port < app::kPorts) ? app::Get().players[port].pad : -1;
    if (slot < 0 || !SDL_WasInit(SDL_INIT_GAMEPAD) || !input::PadConnected(slot)) {
        return {};
    }
    static std::mutex cache_lock;
    static int cached_slot = -1;
    static PadInfo cached{};
    static Clock::time_point last_scan{};
    const auto now = Clock::now();
    {
        std::lock_guard lock(cache_lock);
        if (slot == cached_slot && cached.id && now - last_scan < 250ms) {
            return cached;
        }
    }
    uint32_t found_id = 0;
    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count; ++i) {
            if (input::ControllerSlot(ids[i]) == slot) {
                found_id = ids[i];
                break;
            }
        }
        SDL_free(ids);
    }
    PadInfo info;
    if (found_id) {
        info.id = found_id;
        JoystickLock lock;
        info.dualsense = IsDualSense(SDL_GetGamepadFromID(found_id));
    }
    {
        std::lock_guard lock(cache_lock);
        cached_slot = slot;
        cached = info;
        last_scan = now;
    }
    return info;
}

void Update(int port, uint32_t device, Weapon weapon, uint8_t held, bool haptics, uint32_t haptic_strength,
            uint32_t trigger_pulse_strength) {
    if (weapon == Weapon::Off && !haptics) {
        port = -1;
    }
    {
        std::lock_guard lock(g_settings_lock);
        const bool changed = g_settings.port != port || g_settings.device != device || g_settings.weapon != weapon;
        if (changed) {
            g_shot_pulses = {};
        }
        if (!trigger_pulse_strength) {
            held = 0;
        }
        g_shot_pulses.Retain(held);
        g_settings = {port, device, weapon, haptics, haptic_strength, trigger_pulse_strength, Clock::now()};
    }
    if (port >= 0) {
        static std::jthread worker(Run);
    }
}

bool AudioActive() { return g_haptic_port.load(std::memory_order_acquire) >= 0; }

void TookDamage() {
    if (!AudioActive()) {
        return;
    }
    constexpr auto kPainCueWindow = 220ms;
    const auto until = Clock::now() + kPainCueWindow;
    g_damage_until.store(until.time_since_epoch().count(), std::memory_order_relaxed);
}

void FiredWeapon(Weapon weapon, uint8_t hands, uint8_t held, uint32_t pad, uint32_t vibration_strength) {
    {
        std::lock_guard lock(g_settings_lock);
        const bool armed = g_settings.device == pad && g_settings.weapon == weapon && g_settings.port >= 0;
        if (armed && g_settings.trigger_pulse_strength) {
            g_shot_pulses.Fired(weapon, hands & held, Clock::now());
        }
        const bool tactile = g_settings.device == pad && g_settings.haptics && AudioActive();
        if (tactile) {
            const uint16_t strike = uint16_t(weapon) | (uint16_t(hands) << 8);
            g_strike.store(strike, std::memory_order_relaxed);
            return;
        }
    }
    if (!vibration_strength || !pad || !SDL_WasInit(SDL_INIT_GAMEPAD)) {
        return;
    }
    const auto impact = ImpactFor(weapon);
    const auto motor = [vibration_strength](uint32_t level) {
        return uint16_t(std::min(level * vibration_strength, 10000u) * UINT16_MAX / 10000u);
    };
    JoystickLock lock;
    auto* controller = SDL_GetGamepadFromID(pad);
    if (controller && impact.milliseconds) {
        SDL_RumbleGamepad(controller, motor(impact.low), motor(impact.high), impact.milliseconds);
    }
}

bool Rumble(int port, uint16_t left, uint16_t right) {
    if (port < 0 || g_haptic_port.load(std::memory_order_acquire) != port) {
        return false;
    }
    g_rumble.store(uint32_t(left) | (uint32_t(right) << 16), std::memory_order_relaxed);
    return true;
}

Track Classify(const uint8_t* bytes, uint32_t length, uint32_t rate, uint32_t channels, bool looping) {
    if (!bytes || length < 64) {
        return Track::None;
    }
    const PacketFormat format{rate, length, channels, uint32_t(looping)};
    auto match = std::ranges::lower_bound(kTrackSignatures, format, {}, &TrackSignature::format);
    if (match == kTrackSignatures.end() || match->format != format) {
        return Track::None;
    }
    uint64_t hash = length;
    for (size_t i = 0; i < 64; ++i) {
        hash = (hash ^ bytes[i]) * 1099511628211ull;
    }
    for (; match != kTrackSignatures.end() && match->format == format; ++match) {
        if (match->hash == hash) {
            return match->track;
        }
    }
    return Track::None;
}

float TrackGain(Track track, float route, float volume) {
    const float floor = ResponseFor(track).audible_floor;
    if (route * volume < floor) {
        return 0.0f;
    }
    if (track == Track::Damage) {
        const auto now = Clock::now().time_since_epoch().count();
        if (now >= g_damage_until.load(std::memory_order_relaxed)) {
            return 0.0f;
        }
    }
    return std::min(route, 1.0f);
}

void Mix(Frame& frame, const float* samples, uint32_t channels, Track track, Filter& filter, float audibility,
         uint32_t first, uint32_t count) {
    const Response response = ResponseFor(track);
    if (response.gain == 0 || channels == 0 || channels > 2) {
        return;
    }
    const bool limited = response.duration != 0;
    if (limited && filter.frames >= response.duration) {
        return;
    }
    if (limited) {
        count = std::min(count, response.duration - filter.frames);
    }
    if (audibility == 0.0f) {
        if (limited) {
            filter.frames += count;
        }
        filter.low = {};
        filter.high = {};
        return;
    }
    constexpr float kFadeFrames = float(8 * kRate / 1000);
    const float gain = response.gain * audibility;
    for (uint32_t index = 0; index < count; ++index) {
        float envelope = 1.0f;
        if (limited) {
            envelope = std::min(1.0f, float(response.duration - filter.frames - index) / kFadeFrames);
        }
        const uint32_t i = first + index;
        for (uint32_t channel = 0; channel < channels; ++channel) {
            const float sample = samples[i * channels + channel];
            if (!std::isfinite(sample)) {
                continue;
            }
            filter.low[channel] += 0.00457f * (sample - filter.low[channel]);
            filter.high[channel] += response.high_step * (sample - filter.high[channel]);
            const float sample_band = (filter.high[channel] - filter.low[channel]) * gain;
            const float band = std::clamp(sample_band, -response.peak, response.peak) * envelope;
            if (channels == 1) {
                frame[2 * i] += band * 0.85f;
                frame[2 * i + 1] += band;
                continue;
            }
            frame[2 * i + channel] += band;
        }
    }
    if (limited) {
        filter.frames += count;
    }
}

void Submit(Frame& frame) {
    if (!AudioActive()) {
        return;
    }
    static HapticOutput output;
    static uint32_t previous_generation = 0;
    const uint32_t generation = g_haptic_generation.load(std::memory_order_relaxed);
    if (generation != previous_generation) {
        output = {};
        previous_generation = generation;
    }
    const auto strike = g_strike.exchange(0, std::memory_order_relaxed);
    if (strike) {
        output.Strike(static_cast<Weapon>(strike & 0xFF), uint8_t(strike >> 8));
    }
    const uint32_t rumble = g_rumble.load(std::memory_order_relaxed);
    output.Process(frame, uint16_t(rumble), uint16_t(rumble >> 16), g_haptic_strength.load(std::memory_order_relaxed));
    g_audio.Push(frame);
}

}  // namespace fcip::dualsense
