// What a sound device of a low rate can't play, taken out before SDL's stream converts to its rate: a Bluetooth
// headset in its call mode takes 16 or 24 kHz, old or plain devices 22 or 32 kHz. SDL's converter has no
// filter of its own going down, so everything above half the device's rate came back mirrored into what is
// heard, as a harsh ringing over the music. A device of 40 kHz and more, or one that takes the game's own rate,
// gets the samples it always did, untouched. (Captain Toad QilinRecomp's.) No SDL here: audio_band_limit_test.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace qilin::host {

// An eighth-order Butterworth low-pass at 0.42 of the device's rate, on interleaved 16-bit samples.
class AudioBandLimit {
public:
    static constexpr unsigned kMostChannels = 8;

    // The sound's rate and the device's (0: not known). Its state is kept where neither changed.
    void set(unsigned rate, unsigned device_rate) {
        if (rate == rate_ && device_rate == device_rate_) return;
        rate_ = rate, device_rate_ = device_rate;
        const bool was = active_;
        active_ = rate && device_rate && device_rate < 40000 && uint64_t{device_rate} * 100 < uint64_t{rate} * 95;
        fresh_ = fresh_ || !was;
        if (!active_) return;
        constexpr double pi = 3.14159265358979323846;
        const double w = 2.0 * pi * 0.42 * double(device_rate) / double(rate);
        for (size_t s = 0; s < kSections; ++s) {
            const double q = 1.0 / (2.0 * std::cos(pi * double(2 * s + 1) / double(4 * kSections)));
            const double alpha = std::sin(w) / (2.0 * q), a0 = 1.0 + alpha;
            sections_[s] = {(1.0 - std::cos(w)) / 2.0 / a0, -2.0 * std::cos(w) / a0, (1.0 - alpha) / a0};
        }
    }
    bool active() const { return active_; }

    // `frames` of `channels` each as the device can play them: `in` itself where there is nothing to take out,
    // else in a buffer of this object's, good until the next call.
    const int16_t* process(const int16_t* in, size_t frames, unsigned channels) {
        if (!active_ || !frames || !channels || channels > kMostChannels) return in;
        if (channels != channels_) channels_ = channels, fresh_ = true;
        if (fresh_) settle(in);
        fresh_ = false;
        const size_t samples = frames * channels;
        if (out_.size() < samples) out_.resize(samples);
        for (unsigned c = 0; c < channels; ++c) {
            auto& state = state_[c];
            for (size_t i = c; i < samples; i += channels) {
                double v = in[i];
                for (size_t s = 0; s < kSections; ++s) {
                    const Section& k = sections_[s];
                    const double y = k.b * v + state[s][0];
                    state[s][0] = 2.0 * k.b * v - k.a1 * y + state[s][1];
                    state[s][1] = k.b * v - k.a2 * y;
                    v = y;
                }
                out_[i] = static_cast<int16_t>(std::lrint(std::clamp(v, -32768.0, 32767.0)));
            }
            // (Silence decays to numbers so small that processors slow down on them.)
            for (auto& section : state)
                for (double& z : section)
                    if (std::fabs(z) < 1e-15) z = 0;
        }
        return out_.data();
    }

private:
    static constexpr size_t kSections = 4;
    struct Section {
        double b = 1, a1 = 0, a2 = 0;  // (b, 2b, b over 1, a1, a2)
    };
    // As if the first frame had been playing all along: starting in the middle of the sound doesn't click.
    void settle(const int16_t* first) {
        for (unsigned c = 0; c < channels_; ++c)
            for (size_t s = 0; s < kSections; ++s) {
                const double v = first[c];
                state_[c][s] = {v - sections_[s].b * v, sections_[s].b * v - sections_[s].a2 * v};
            }
    }

    unsigned rate_ = 0, device_rate_ = 0, channels_ = 0;
    bool active_ = false, fresh_ = true;
    std::array<Section, kSections> sections_{};
    std::array<std::array<std::array<double, 2>, kSections>, kMostChannels> state_{};
    std::vector<int16_t> out_;
};

}  // namespace qilin::host
