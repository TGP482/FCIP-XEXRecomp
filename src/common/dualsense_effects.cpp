#include "common/dualsense.h"

#include <algorithm>
#include <cmath>

namespace fcip::dualsense {
namespace {

enum class Mode : uint8_t { Off = 0x05, Weapon = 0x25, Vibration = 0x26 };
constexpr uint32_t kPulseStrengthMultiplier = 2;

struct Pull {
    uint8_t start = 0;
    uint8_t end = 0;
    uint8_t strength = 0;
    bool operator==(const Pull&) const = default;
};

struct TriggerProfile {
    Pull left;
    Pull right;
    uint8_t frequency = 32;
    uint8_t pulse_ms = 36;
    Impact impact{};
};

constexpr TriggerProfile Profile(Weapon weapon) {
    constexpr Pull pistol{3, 5, 3};
    switch (weapon) {
        case Weapon::Off: return {};
        case Weapon::Pistol: return {{}, pistol, 32, 36, {38, 65, 72}};
        case Weapon::Akimbo: return {pistol, pistol, 32, 36, {36, 62, 66}};
        case Weapon::Magnum: return {{}, {3, 5, 4}, 28, 50, {68, 78, 99}};
        case Weapon::Suppressed: return {{}, {2, 4, 2}, 45, 28, {21, 41, 52}};
        case Weapon::Rapid: return {{}, {2, 4, 2}, 48, 25, {24, 53, 47}};
        case Weapon::Primary: return {{}, {2, 4, 2}, 32, 36, {42, 59, 66}};
        case Weapon::Precision: return {{}, {3, 5, 3}, 34, 41, {52, 70, 91}};
        case Weapon::Shotgun: return {{}, {3, 6, 4}, 26, 62, {91, 67, 144}};
        case Weapon::Heavy: return {{}, {4, 6, 4}, 24, 68, {96, 59, 164}};
        case Weapon::Support: return {{}, {2, 5, 3}, 35, 44, {59, 67, 85}};
        case Weapon::Mounted: return {{}, {2, 5, 3}, 38, 40, {54, 74, 81}};
        case Weapon::Carried: return {{}, {3, 5, 4}, 32, 48, {76, 80, 98}};
        case Weapon::Mortar: return {{}, {3, 6, 4}, 22, 72, {87, 47, 166}};
        case Weapon::CarriedMortar: return {{}, {4, 6, 4}, 21, 82, {100, 54, 192}};
        case Weapon::Dart: return {{}, {2, 3, 1}, 52, 24, {13, 30, 45}};
        case Weapon::Melee: return {{}, {2, 4, 2}, 30, 38, {48, 38, 88}};
        case Weapon::Detonator: return {{}, {2, 4, 2}, 50, 24, {14, 48, 43}};
        case Weapon::Throw: return {{}, {}, 0, 0, {18, 30, 62}};
        case Weapon::Unhinge: return {{}, {}, 0, 0, {50, 22, 180}};
        case Weapon::Detach: return {{}, {}, 0, 0, {92, 82, 171}};
    }
    return {};
}

void EncodePull(EffectReport& report, size_t offset, Pull pull) {
    report[offset] = uint8_t(Mode::Off);
    if (!pull.strength) {
        return;
    }
    const uint16_t zones = uint16_t((1u << pull.start) | (1u << pull.end));
    report[offset] = uint8_t(Mode::Weapon);
    report[offset + 1] = uint8_t(zones);
    report[offset + 2] = uint8_t(zones >> 8);
    report[offset + 3] = uint8_t(pull.strength - 1);
}

void EncodePulse(EffectReport& report, size_t offset, Pull pull, uint8_t frequency, uint32_t strength) {
    const bool disabled = !pull.strength || !strength;
    if (disabled) {
        return;
    }
    constexpr uint8_t kTriggerZones = 10;
    const uint32_t scaled_strength = pull.strength * kPulseStrengthMultiplier * strength;
    const uint32_t amplitude = std::clamp((scaled_strength + 50u) / 100u, 1u, 8u) - 1u;
    uint16_t zones = 0;
    uint32_t amplitudes = 0;
    for (uint8_t zone = pull.end + 1; zone < kTriggerZones; ++zone) {
        zones |= uint16_t(1u << zone);
        amplitudes |= amplitude << (3u * zone);
    }
    report[offset] = uint8_t(Mode::Vibration);
    report[offset + 1] = uint8_t(zones);
    report[offset + 2] = uint8_t(zones >> 8);
    for (size_t byte = 0; byte < sizeof(amplitudes); ++byte) {
        report[offset + 3 + byte] = uint8_t(amplitudes >> (8u * byte));
    }
    report[offset + 9] = frequency;
}

constexpr uint8_t AfterZone(uint8_t zone) { return uint8_t(((zone + 1u) * 256u + 9u) / 10u); }

}  // namespace

Weapon WeaponFor(WeaponId id, bool mounted, bool akimbo) {
    if (akimbo) {
        return Weapon::Akimbo;
    }
    switch (id) {
        using enum WeaponId;
        case DE: return Weapon::Magnum;
        case BerrettaNoSup: return Weapon::Pistol;
        case Berretta: return Weapon::Suppressed;
        case Glock: case P90: case MP5: return Weapon::Rapid;
        case M16: case M4: return Weapon::Primary;
        case M1S90: return Weapon::Shotgun;
        case BarrettM82A1: case M202: return Weapon::Heavy;
        case HKSL8: return Weapon::Precision;
        case FNM249: return Weapon::Support;
        case Browning:
            return mounted ? Weapon::Mounted : Weapon::Carried;
        case Mortar:
            return mounted ? Weapon::Mortar : Weapon::CarriedMortar;
        case BlowGun: case SeringeGun: case DragonDart: return Weapon::Dart;
        case Machete: case BKnife: case Wrench: case Fist: return Weapon::Melee;
        case Molotov: case PipeBomb: case M67: case Pebble: return Weapon::Throw;
        case PipeBombPlunger: return Weapon::Detonator;
        case VitruvianSample: return Weapon::Throw;
    }
    return Weapon::Off;
}

Impact ImpactFor(Weapon weapon) {
    return Profile(weapon).impact;
}

Weapon ActionFeedback::Observe(uint32_t player, Action action, Weapon weapon) {
    const bool between_actions = action == Action::None && player_ == player && weapon_ == weapon;
    if (between_actions) {
        return Weapon::Off;
    }
    const bool changed = player && player_ == player && action_ != action;
    const bool detached = action_ == Action::Unhinge && action == Action::Idle && weapon == weapon_;
    player_ = player;
    action_ = action;
    weapon_ = weapon;
    if (!changed) {
        return Weapon::Off;
    }
    const bool portable = weapon == Weapon::Carried || weapon == Weapon::CarriedMortar;
    if (portable && detached) {
        return Weapon::Detach;
    }
    if (portable && action == Action::Unhinge) {
        return Weapon::Unhinge;
    }
    if (weapon == Weapon::Dart && action == Action::Melee) {
        return weapon;
    }
    if (action == Action::Melee || action == Action::Kick || action == Action::MeleeDash) {
        return Weapon::Melee;
    }
    if (action == Action::Detonate) {
        return Weapon::Detonator;
    }
    if (weapon == Weapon::Throw && action == Action::Throw) {
        return weapon;
    }
    return Weapon::Off;
}

thread_local LocalShot* LocalShot::current_ = nullptr;

LocalShot::LocalShot(Weapon weapon) : parent_(current_), weapon_(weapon) {
    current_ = this;
}

LocalShot::~LocalShot() {
    current_ = parent_;
}

bool LocalShot::Confirmed(bool timestamp_changed) const {
    return weapon_ != Weapon::Off && (timestamp_changed || heard_);
}

Track LocalShot::Sound(uint32_t event) {
    if (!current_ || current_->weapon_ == Weapon::Off) {
        return Track::None;
    }
    enum class FireSound : uint32_t {
        Barrett = 14, DE = 131086, M1S90 = 262162, FNM249 = 327694, M4 = 393259, P90 = 589841,
        MP5 = 1638446, Berretta = 4587534, Glock = 6553624, M16 = 7143441, M202 = 7208962,
        Mortar = 7471107, Browning = 7536647, HKSL8 = 43253768, BerrettaNoSup = 54984718, BlowGun = 64421898
    };
    switch (static_cast<FireSound>(event)) {
        using enum FireSound;
        case Barrett: case M1S90: case FNM249: case M202: case Mortar: case Browning:
            current_->heard_ = true;
            return Track::HeavyShot;
        case DE: case M4: case P90: case MP5: case Berretta: case Glock: case M16: case HKSL8:
        case BerrettaNoSup: case BlowGun:
            current_->heard_ = true;
            return Track::Shot;
    }
    return Track::None;
}

EffectReport Triggers(Weapon weapon) {
    const auto profile = Profile(weapon);
    EffectReport report{};
    report[0] = kRightTriggerEffect | kLeftTriggerEffect;
    EncodePull(report, 10, profile.right);
    EncodePull(report, 21, profile.left);
    return report;
}

EffectReport TriggerUpdate(Weapon previous, Weapon next) {
    const auto old_profile = Profile(previous);
    const auto new_profile = Profile(next);
    auto report = Triggers(next);
    report[0] = 0;
    if (old_profile.right != new_profile.right) {
        report[0] |= kRightTriggerEffect;
    }
    if (old_profile.left != new_profile.left) {
        report[0] |= kLeftTriggerEffect;
    }
    return report;
}

EffectReport TriggerPulses(Weapon weapon, uint8_t pulsing, uint8_t changed, uint32_t strength) {
    const auto profile = Profile(weapon);
    auto report = Triggers(weapon);
    report[0] = changed;
    if (pulsing & kRightTriggerEffect) {
        EncodePulse(report, 10, profile.right, profile.frequency, strength);
    }
    if (pulsing & kLeftTriggerEffect) {
        EncodePulse(report, 21, profile.left, profile.frequency, strength);
    }
    return report;
}

void ShotPulses::Fired(Weapon weapon, uint8_t hands, Time now) {
    const auto until = now + std::chrono::milliseconds(Profile(weapon).pulse_ms);
    if (hands & kRightTriggerEffect) {
        right_ = until;
    }
    if (hands & kLeftTriggerEffect) {
        left_ = until;
    }
}

void ShotPulses::Retain(uint8_t held) {
    if (!(held & kRightTriggerEffect)) {
        right_ = {};
    }
    if (!(held & kLeftTriggerEffect)) {
        left_ = {};
    }
}

uint8_t ShotPulses::Active(Time now) const {
    uint8_t active = 0;
    if (now < right_) {
        active |= kRightTriggerEffect;
    }
    if (now < left_) {
        active |= kLeftTriggerEffect;
    }
    return active;
}

uint8_t TriggerInput::ApplyAxis(State& state, uint8_t raw, uint8_t start, uint8_t end) {
    if (state == State::NeedsRelease) {
        if (raw <= kTriggerRest) {
            state = State::Ready;
        }
        return 0;
    }
    if (raw >= AfterZone(end)) {
        state = State::Pressed;
    }
    if (raw < AfterZone(start)) {
        state = State::Ready;
    }
    return state == State::Pressed ? UINT8_MAX : 0;
}

void TriggerInput::Apply(Weapon weapon, uint8_t& left, uint8_t& right) {
    const auto profile = Profile(weapon);
    if (weapon != weapon_) {
        const auto previous = Profile(weapon_);
        if (previous.left != profile.left) {
            left_ = State::NeedsRelease;
        }
        if (previous.right != profile.right) {
            right_ = State::NeedsRelease;
        }
        weapon_ = weapon;
    }
    if (profile.left.strength) {
        left = ApplyAxis(left_, left, profile.left.start, profile.left.end);
    }
    if (profile.right.strength) {
        right = ApplyAxis(right_, right, profile.right.start, profile.right.end);
    }
}

void HapticOutput::Strike(Weapon weapon, uint8_t hands) {
    const auto impact = ImpactFor(weapon);
    if (!impact.milliseconds) {
        return;
    }
    strike_low_ = impact.low * 0.0032f;
    strike_high_ = impact.high * 0.0026f;
    if (weapon == Weapon::Akimbo && hands == kLeftTriggerEffect) {
        strike_high_ *= 0.25f;
    }
    if (weapon == Weapon::Akimbo && hands == kRightTriggerEffect) {
        strike_low_ *= 0.25f;
    }
    decay_ = 1.0f / (48.0f * impact.milliseconds);
    envelope_ = 1.0f;
}

void HapticOutput::Process(Frame& frame, uint16_t low_motor, uint16_t high_motor, uint32_t strength) {
    constexpr float rate = 48000.0f;
    constexpr float low_step = 50.0f / rate;
    constexpr float high_step = 120.0f / rate;
    constexpr float cue_floor = 0.02f;
    constexpr uint32_t hold_frames = uint32_t(rate * 0.025f);
    constexpr float recovery = 1.0f / (rate * 0.030f);
    constexpr float fast_peak_decay = 0.98347145f;
    constexpr float recent_peak_decay = 0.99973962f;
    constexpr float gain_release = 0.97067662f;
    constexpr float quiet_reference = 0.004f;
    const float audio_gain = float(strength) / 100.0f;
    const float low = float(std::min<uint32_t>(low_motor * strength / 100, 0xFFFF)) * (0.30f / 65535.0f);
    const float high = float(std::min<uint32_t>(high_motor * strength / 100, 0xFFFF)) * (0.24f / 65535.0f);
    for (size_t i = 0; i < frame.size(); i += 2) {
        float left = frame[i];
        float right = frame[i + 1];
        if (!std::isfinite(left)) {
            left = 0.0f;
        }
        if (!std::isfinite(right)) {
            right = 0.0f;
        }
        const float level = std::max(std::abs(left), std::abs(right));
        fast_peak_ = std::max({level, quiet_reference * 0.36f, fast_peak_ * fast_peak_decay});
        recent_peak_ = std::max({level, quiet_reference / 0.45f, recent_peak_ * recent_peak_decay});
        const float knee = recent_peak_ * 0.45f;
        const float position = std::clamp((fast_peak_ / knee - 0.36f) / 0.64f, 0.0f, 1.0f);
        const float target = position * position * (3.0f - 2.0f * position);
        shaping_gain_ = std::max(target, target + (shaping_gain_ - target) * gain_release);
        if (shaping_gain_ < 0.0001f) {
            shaping_gain_ = 0.0f;
        }
        const float shaped_audio_gain = audio_gain * shaping_gain_;
        if (level >= cue_floor) {
            fallback_hold_ = hold_frames;
            fallback_gain_ = 0.0f;
        }
        if (fallback_hold_) {
            --fallback_hold_;
        }
        if (!fallback_hold_) {
            fallback_gain_ = std::min(1.0f, fallback_gain_ + recovery);
        }
        const float low_sample = low * (1.0f - 4.0f * std::abs(low_phase_ - 0.5f));
        const float high_sample = high * (1.0f - 4.0f * std::abs(high_phase_ - 0.5f));
        left = left * shaped_audio_gain + (low_sample + high_sample * 0.34f) * fallback_gain_;
        right = right * shaped_audio_gain + (high_sample + low_sample * 0.34f) * fallback_gain_;
        if (envelope_ > 0) {
            const float gain = envelope_ * envelope_ * audio_gain;
            const float bass = strike_low_ * (1.0f - 4.0f * std::abs(low_phase_ - 0.5f));
            const float treble = strike_high_ * (1.0f - 4.0f * std::abs(high_phase_ - 0.5f));
            left += (bass + treble * 0.3f) * gain;
            right += (treble + bass * 0.3f) * gain;
            envelope_ -= decay_;
        }
        const float peak = std::max(std::abs(left), std::abs(right));
        if (peak > kHapticLimit) {
            const float limiter = kHapticLimit / peak;
            left *= limiter;
            right *= limiter;
        }
        frame[i] = left;
        frame[i + 1] = right;
        low_phase_ += low_step;
        high_phase_ += high_step;
        if (low_phase_ >= 1.0f) {
            low_phase_ -= 1.0f;
        }
        if (high_phase_ >= 1.0f) {
            high_phase_ -= 1.0f;
        }
    }
}

}  // namespace fcip::dualsense
