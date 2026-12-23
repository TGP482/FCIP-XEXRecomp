// DualSense adaptive triggers, shot recoil pulses and USB/Bluetooth audio haptics
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <string>

namespace fcip::dualsense {

struct Settings {
    bool haptics = true;              // DualSense audio haptics over USB or Bluetooth
    bool triggers = true;             // adaptive trigger resistance and recoil pulses for equipped weapons
    uint32_t haptic_strength = 100;   // percent of DualSense haptic feedback, 0 to 200
    uint32_t trigger_strength = 100;  // percent of DualSense trigger recoil pulses, 0 to 200
};

enum class WeaponId : uint32_t {
    Fist = 9, DE, BerrettaNoSup, MP5, Machete, M16, M1S90, BKnife, M202, VitruvianSample, P90, M4, Pebble,
    FNM249, BlowGun, Wrench = 29, Glock = 31, Berretta, BarrettM82A1, Browning = 38, Mortar, SeringeGun,
    DragonDart = 42, HKSL8, Molotov, PipeBomb, PipeBombPlunger, M67 = 60
};

enum class Weapon : uint8_t {
    Off, Pistol, Primary, Heavy, Akimbo, Magnum, Suppressed, Rapid, Shotgun, Precision, Support,
    Mounted, Carried, Mortar, CarriedMortar, Dart, Melee, Throw, Detonator, Unhinge, Detach
};

struct Impact {
    uint8_t low = 0;
    uint8_t high = 0;
    uint8_t milliseconds = 0;
};

Weapon WeaponFor(WeaponId id, bool mounted, bool akimbo);
Impact ImpactFor(Weapon weapon);

enum class Transport : uint8_t { Unknown, Usb, Bluetooth };
enum class EffectTiming : uint8_t { Immediate, WhenReleased, HapticMode };
enum class Track : uint8_t {
    None, Reload, Landing, Explosion, Splash, SwimStroke, GrenadeBlast, Damage,
    Suspension, VehicleCollision, GrenadePrepare, Shot, HeavyShot
};

enum class Action : uint32_t {
    None, Idle = 2, Melee = 10, Throw = 14, Kick = 17, MeleeDash, Unhinge, Detonate
};

class ActionFeedback {
public:
    Weapon Observe(uint32_t player, Action action, Weapon weapon);

private:
    uint32_t player_ = 0;
    Action action_{};
    Weapon weapon_{};
};

class LocalShot {
public:
    explicit LocalShot(Weapon weapon);
    ~LocalShot();
    LocalShot(const LocalShot&) = delete;
    LocalShot& operator=(const LocalShot&) = delete;
    static Track Sound(uint32_t event);
    bool Confirmed(bool timestamp_changed) const;

private:
    static thread_local LocalShot* current_;
    LocalShot* parent_;
    Weapon weapon_;
    bool heard_ = false;
};

struct Device {
    uint32_t id = 0;
    Transport transport = Transport::Unknown;
    std::string path;
};

struct PadInfo {
    uint32_t id = 0;
    bool dualsense = false;
};

using EffectReport = std::array<uint8_t, 47>;
constexpr uint8_t kTriggerRest = 24;
constexpr uint8_t kRightTriggerEffect = 0x04;
constexpr uint8_t kLeftTriggerEffect = 0x08;

EffectReport Triggers(Weapon weapon);
EffectReport TriggerUpdate(Weapon previous, Weapon next);
EffectReport TriggerPulses(Weapon weapon, uint8_t pulsing, uint8_t changed, uint32_t strength);

class ShotPulses {
public:
    using Time = std::chrono::steady_clock::time_point;

    void Fired(Weapon weapon, uint8_t hands, Time now);
    void Retain(uint8_t held);
    uint8_t Active(Time now) const;

private:
    Time right_{};
    Time left_{};
};

class TriggerInput {
public:
    void Apply(Weapon weapon, uint8_t& left, uint8_t& right);

private:
    enum class State : uint8_t { NeedsRelease, Ready, Pressed };
    static uint8_t ApplyAxis(State& state, uint8_t raw, uint8_t start, uint8_t end);
    Weapon weapon_ = Weapon::Off;
    State left_ = State::NeedsRelease;
    State right_ = State::NeedsRelease;
};

constexpr uint32_t kFrames = 256;
using Frame = std::array<float, kFrames * 2>;
constexpr float kHapticLimit = 0.65f;

class HapticOutput {
public:
    void Strike(Weapon weapon, uint8_t hands);
    void Process(Frame& frame, uint16_t low_motor, uint16_t high_motor, uint32_t strength);

private:
    float strike_low_ = 0;
    float strike_high_ = 0;
    float decay_ = 0;
    float envelope_ = 0;
    float low_phase_ = 0.0f;
    float high_phase_ = 0.0f;
    float fast_peak_ = 0.0f;
    float recent_peak_ = 0.0f;
    float shaping_gain_ = 0.0f;
    uint32_t fallback_hold_ = 0;
    float fallback_gain_ = 1.0f;
};

struct Filter {
    std::array<float, 2> low{};
    std::array<float, 2> high{};
    uint32_t frames = 0;
};

PadInfo PadForPort(int port);
void Update(int port, uint32_t device, Weapon weapon, uint8_t held, bool haptics, uint32_t haptic_strength,
            uint32_t trigger_pulse_strength);
bool Rumble(int port, uint16_t left, uint16_t right);
bool AudioActive();
void TookDamage();
void FiredWeapon(Weapon weapon, uint8_t hands, uint8_t held, uint32_t pad, uint32_t vibration_strength);
Track Classify(const uint8_t* bytes, uint32_t length, uint32_t rate, uint32_t channels, bool looping);
float TrackGain(Track track, float route, float volume);
void Mix(Frame& frame, const float* samples, uint32_t channels, Track track, Filter& filter, float audibility,
         uint32_t first, uint32_t count);
void Submit(Frame& frame);

}  // namespace fcip::dualsense
