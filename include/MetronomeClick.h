#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace stemwise::audio {

enum class ClickKind : std::uint8_t { Subdivision, BaseBeat, Accent };

struct ClickVoice final {
    void start(ClickKind kind, std::uint32_t sampleRate,
        std::uint32_t maximumFrames) noexcept {
        constexpr float pi = 3.14159265358979323846f;
        const bool accented = kind == ClickKind::Accent;
        const bool base = kind == ClickKind::BaseBeat;
        const float frequency = accented ? 1'760.0f : base ? 1'320.0f : 990.0f;
        amplitude = accented ? 1.0f : base ? 0.86f : 0.62f;
        remainingFrames = std::max(1U, std::min(sampleRate / 40U, maximumFrames));
        phase = pi * 0.5f;
        phaseIncrement = 2.0f * pi * frequency / static_cast<float>(sampleRate);
        decay = std::exp(std::log(0.001f) / static_cast<float>(remainingFrames));
    }

    void releaseBefore(std::uint64_t availableFrames) noexcept {
        if (availableFrames >= remainingFrames) return;
        if (availableFrames != 0U) {
            // Reach the old envelope endpoint sooner from the current amplitude and phase.
            decay = std::pow(decay, static_cast<float>(remainingFrames) / static_cast<float>(availableFrames));
        }
        remainingFrames = static_cast<std::uint32_t>(availableFrames);
    }

    float next(float gain) noexcept {
        // A volume edit applies at the next owned PCM frame. Mute retires the
        // held voice so an immediate unmute cannot revive a prior attack.
        if (gain == 0.0f) remainingFrames = 0U;
        if (remainingFrames == 0U) return 0.0f;
        constexpr float twoPi = 6.28318530717958647692f;
        const float sample = (std::sin(phase) * amplitude) * gain;
        phase += phaseIncrement;
        if (phase >= twoPi) phase -= twoPi;
        amplitude *= decay;
        --remainingFrames;
        return sample;
    }

    float phase{0.0f}, phaseIncrement{0.0f}, amplitude{0.0f}, decay{0.0f};
    std::uint32_t remainingFrames{0U};
};

/** Captured with the same immutable render block as its music buses. Zero BPM disables free clicks. */
struct FreeMetronomeControl final {
    float bpm{0.0f};
    float gain{0.0f};
    std::uint8_t subdivision{1U}, beatsPerBar{4U}, denominator{4U};

    [[nodiscard]] bool valid() const noexcept {
        return (bpm == 0.0f || (bpm >= 20.0f && bpm <= 400.0f)) &&
            gain >= 0.0f && gain <= 1.0f &&
            subdivision >= 1U && subdivision <= 4U && beatsPerBar >= 1U && beatsPerBar <= 32U &&
            denominator >= 1U && denominator <= 32U && (denominator & (denominator - 1U)) == 0U;
    }
    [[nodiscard]] bool operator==(const FreeMetronomeControl &) const noexcept = default;
};

/** Sole PCM consumer owns this clock across physical-role swaps and pauses. */
class FreeMetronomeClock final {
public:
    explicit FreeMetronomeClock(std::uint32_t sampleRate) noexcept : mSampleRate(sampleRate) {}

    void reset() noexcept {
        mGeneration = 0U;
        mSelectionToken = 0U;
        mControlRevision = 0U;
        mFrame = 0U;
        mAnchorFrame = 0.0L;
        mPlaybackEnd = std::numeric_limits<std::uint64_t>::max();
        mControl = {};
        mVoice = {};
    }

    void select(std::uint64_t generation, std::uint64_t selectionToken, FreeMetronomeControl control,
        std::uint64_t controlRevision = 0U) noexcept {
        if (generation != mGeneration || selectionToken != mSelectionToken) {
            reset();
            mGeneration = generation;
            mSelectionToken = selectionToken;
        }
        // A prepared loop can present older music buses after the new Free profile took effect.
        // Keep their click mode, but never roll back an already consumed same-owner Free edit.
        if (controlRevision != 0U && controlRevision < mControlRevision && running() && control.bpm > 0.0f) return;
        mControlRevision = controlRevision;
        const auto previous = mControl;
        mControl = control;
        if (control.bpm == previous.bpm && control.denominator == previous.denominator &&
            control.subdivision == previous.subdivision) return;
        if (control.bpm == 0.0f) {
            mVoice = {};
            return;
        }
        const auto interval = static_cast<long double>(mSampleRate) * (60.0L * 4.0L) /
            (static_cast<long double>(mControl.bpm) * mControl.subdivision * mControl.denominator);
        const auto frame = static_cast<long double>(mFrame);
        bool retainPendingAttack = false;
        if (previous.bpm > 0.0f) {
            // Retain elapsed beat phase and bar position when the interval changes. Reusing
            // the original epoch with the new interval can replay a beat that just sounded.
            const auto remaining = (exactEventFrame(mOrdinal) - frame) / mInterval;
            const auto beat = (static_cast<long double>(mOrdinal) - remaining) / previous.subdivision;
            const auto newPhase = beat * control.subdivision;
            const auto pendingOrdinal = mOrdinal * control.subdivision;
            // A rounded-up attack can still be owed after its exact phase has passed.
            // Play it on this frame only if the new subdivision still contains it.
            retainPendingAttack = mNext == mFrame && remaining <= 0.0L &&
                pendingOrdinal % previous.subdivision == 0U;
            mOrdinal = retainPendingAttack ? pendingOrdinal / previous.subdivision :
                static_cast<std::uint64_t>(std::ceil(newPhase));
            mAnchorFrame = frame - newPhase * interval;
        } else {
            mAnchorFrame = frame;
            mOrdinal = 0U;
        }
        mInterval = interval;
        mNext = retainPendingAttack ? mFrame : eventFrame(mOrdinal);
        if (mNext < mFrame) mNext = eventFrame(++mOrdinal);
        mVoice.releaseBefore(mNext - mFrame);
    }

    struct Sample final {
        float value{0.0f};
        bool onset{false};
        bool baseBeatOnset{false};
        std::uint8_t beatInBar{0U};
    };
    [[nodiscard]] bool hasAudibleControl() const noexcept {
        return mControl.bpm > 0.0f && mControl.gain > 0.0f;
    }
    [[nodiscard]] bool running() const noexcept { return mControl.bpm > 0.0f; }

    void resumeAfterPrefix(std::uint64_t generation, std::size_t frames) noexcept {
        // Rebuild the exact beat and held voice with the same oscillator used to render.
        for (std::size_t frame = 0U; frame < frames; ++frame) static_cast<void>(next());
        if (mGeneration != generation) mControlRevision = 0U;
        mGeneration = generation;
    }

    void setPlaybackEndAfter(std::uint64_t frames) noexcept {
        constexpr auto unlimited = std::numeric_limits<std::uint64_t>::max();
        mPlaybackEnd = frames == 0U ? unlimited : mFrame + std::min(frames, unlimited - mFrame);
        mVoice.releaseBefore(mPlaybackEnd - mFrame);
    }

    [[nodiscard]] Sample next() noexcept {
        const auto frame = mFrame++;
        if (mControl.bpm == 0.0f) return {};
        bool audibleOnset = false;
        bool baseBeatOnset = false;
        std::uint8_t beatInBar = 0U;
        if (frame == mNext) {
            const auto subdivision = mOrdinal % mControl.subdivision;
            const auto beat = mOrdinal / mControl.subdivision;
            const auto kind = subdivision != 0U ? ClickKind::Subdivision :
                beat % mControl.beatsPerBar == 0U ? ClickKind::Accent : ClickKind::BaseBeat;
            mNext = eventFrame(++mOrdinal);
            audibleOnset = mControl.gain > 0.0f;
            baseBeatOnset = audibleOnset && subdivision == 0U;
            if (baseBeatOnset) beatInBar = static_cast<std::uint8_t>(1U + beat % mControl.beatsPerBar);
            if (audibleOnset) mVoice.start(kind, mSampleRate,
                static_cast<std::uint32_t>(std::min(mNext - frame, mPlaybackEnd - frame)));
        }
        return {mVoice.next(mControl.gain), audibleOnset, baseBeatOnset, beatInBar};
    }

private:
    [[nodiscard]] long double exactEventFrame(std::uint64_t ordinal) const noexcept {
        return mAnchorFrame + static_cast<long double>(ordinal) * mInterval;
    }

    [[nodiscard]] std::uint64_t eventFrame(std::uint64_t ordinal) const noexcept {
        return static_cast<std::uint64_t>(std::round(exactEventFrame(ordinal)));
    }

    std::uint32_t mSampleRate;
    std::uint64_t mGeneration{0U}, mSelectionToken{0U};
    std::uint64_t mControlRevision{0U};
    std::uint64_t mFrame{0U}, mOrdinal{0U}, mNext{0U};
    std::uint64_t mPlaybackEnd{std::numeric_limits<std::uint64_t>::max()};
    long double mAnchorFrame{0.0L}, mInterval{0.0L};
    FreeMetronomeControl mControl{};
    ClickVoice mVoice{};
};

}  // namespace stemwise::audio
