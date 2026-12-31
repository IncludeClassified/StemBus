#include "StemwiseMixer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace stemwise::audio {

AuthoredBeatGrid::Handle AuthoredBeatGrid::create(const std::int64_t *frames, const std::uint8_t *flags,
    std::size_t count, std::size_t limit) {
    if (count < 2 || count > limit || !frames || !flags) return {};
    for (std::size_t i = 0; i < count; ++i) {
        if (frames[i] < 0 || (i != 0 && frames[i] <= frames[i - 1]) ||
            !validAuthoredBeatFlags(flags[i]) ||
            (i + 1U == count && flags[i] > kAuthoredBeatAccent)) return {};
    }
    return Handle(new AuthoredBeatGrid(frames, flags, count));
}

bool AuthoredBeatGrid::same(const Handle &first, const Handle &second) noexcept {
    return first == second || (first && second && first->frames == second->frames && first->flags == second->flags);
}

namespace {

constexpr float kAudibleEpsilon = 1.0e-6f;

[[nodiscard]] constexpr bool validBeatUnitDenominator(std::uint8_t value) noexcept {
    return value == 1U || value == 2U || value == 4U || value == 8U || value == 16U ||
        value == 32U;
}

MixerConfiguration validateConfiguration(const MixerConfiguration &configuration) {
    if (configuration.sampleRateHz < 8'000 || configuration.sampleRateHz > 384'000) {
        throw std::invalid_argument("Mixer sample rate must be in 8000..384000 Hz");
    }
    if (configuration.maximumBlockFrames == 0 ||
        configuration.maximumBlockFrames > (1U << 20U)) {
        throw std::invalid_argument("Mixer maximum block size is invalid");
    }
    if (configuration.maximumBeatGridPoints < 2 ||
        configuration.maximumBeatGridPoints > (1U << 20U)) {
        throw std::invalid_argument("Mixer beat-grid capacity is invalid");
    }
    return configuration;
}



class LinearRamp final {
public:
    void setImmediate(float value) noexcept {
        mCurrent = value;
        mTarget = value;
        mStep = 0.0f;
        mRemaining = 0;
    }

    bool setTarget(float target, std::uint64_t frames, bool retime = false) noexcept {
        if (target == mTarget) {
            const bool unchanged = retime ? (mRemaining == frames || mRemaining == 0U) : frames > 1U;
            if (unchanged) return false;
        }
        mTarget = target;
        if (frames <= 1 || std::abs(mTarget - mCurrent) <= kAudibleEpsilon) {
            setImmediate(target);
            return true;
        }
        mRemaining = frames;
        mStep = (mTarget - mCurrent) / static_cast<float>(frames - 1U);
        return true;
    }

    float next() noexcept {
        if (mRemaining == 0) return mCurrent;
        const float result = mCurrent;
        if (mRemaining == 1) {
            setImmediate(mTarget);
        } else {
            mCurrent += mStep;
            --mRemaining;
        }
        return result;
    }

    [[nodiscard]] float value() const noexcept { return mCurrent; }
    [[nodiscard]] float target() const noexcept { return mTarget; }
    [[nodiscard]] bool active() const noexcept { return mRemaining != 0; }

private:
    float mCurrent = 0.0f;
    float mTarget = 0.0f;
    float mStep = 0.0f;
    std::uint64_t mRemaining = 0;
};

int clickPriority(ClickKind kind) noexcept {
    switch (kind) {
        case ClickKind::Accent: return 2;
        case ClickKind::BaseBeat: return 1;
        case ClickKind::Subdivision: return 0;
    }
    return 0;
}

struct GridSamplePosition final {
    long double sourceStart{};
    long double scaledOffset{};
    std::uint32_t blockFrames{};

    [[nodiscard]] bool reaches(std::int64_t sourceFrame) const noexcept {
        return (sourceFrame - sourceStart) * blockFrames <= scaledOffset;
    }
};

struct ClickEvent {
    std::int64_t frame = 0;
    ClickKind kind = ClickKind::BaseBeat;
};

std::uint32_t sanitizeRampFrames(
    std::uint32_t value,
    std::uint32_t sampleRate,
    std::uint64_t &sanitizedCounter) noexcept {
    const std::uint32_t maximum = sampleRate * 2U;
    if (value == 0) {
        ++sanitizedCounter;
        return 1;
    }
    if (value > maximum) {
        ++sanitizedCounter;
        return maximum;
    }
    return value;
}

float sanitizeControlFloat(
    float value,
    float fallback,
    float minimum,
    float maximum,
    std::uint64_t &sanitizedCounter) noexcept {
    if (!std::isfinite(value)) {
        ++sanitizedCounter;
        return fallback;
    }
    const float clamped = std::clamp(value, minimum, maximum);
    if (clamped != value) ++sanitizedCounter;
    return clamped;
}

}  // namespace

class StemwiseMixer::Impl final {
public:
    explicit Impl(const MixerConfiguration &configuration)
        : mConfiguration(validateConfiguration(configuration)) {
        mControls.revision = 0;
        mDeclickRamp.setImmediate(1.0f);
    }

    bool applyControls(const MixerControlSnapshot &snapshot) noexcept {
        if (snapshot.revision == 0 || snapshot.revision <= mAppliedControlRevision || snapshot.stemLaneCount > kStemLaneCount) {
            ++mDiagnostics.staleControlSnapshotsRejected;
            return false;
        }

        MixerControlSnapshot next = snapshot;
        std::uint64_t &sanitized = mDiagnostics.sanitizedControlValues;
        if (next.sourceMode != MixerSourceMode::Original &&
            next.sourceMode != MixerSourceMode::Stems) {
            next.sourceMode = MixerSourceMode::Original;
            ++sanitized;
        }
        next.musicGain = sanitizeControlFloat(next.musicGain, 1.0f, 0.0f, 2.0f, sanitized);
        next.stemInputGain = sanitizeControlFloat(next.stemInputGain, 1.0f, 0.5f, 2.0f, sanitized);
        next.mixHeadroom =
            sanitizeControlFloat(next.mixHeadroom, 0.9f, 0.0f, 1.0f, sanitized);
        next.sourceTransitionFrames = sanitizeRampFrames(
            next.sourceTransitionFrames,
            mConfiguration.sampleRateHz,
            sanitized);
        next.laneRampFrames =
            sanitizeRampFrames(next.laneRampFrames, mConfiguration.sampleRateHz, sanitized);
        next.masterRampFrames =
            sanitizeRampFrames(next.masterRampFrames, mConfiguration.sampleRateHz, sanitized);
        next.defaultDeclickFrames = sanitizeRampFrames(
            next.defaultDeclickFrames,
            mConfiguration.sampleRateHz,
            sanitized);

        next.metronome.bpm =
            sanitizeControlFloat(next.metronome.bpm, 120.0f, 20.0f, 400.0f, sanitized);
        next.metronome.gain =
            sanitizeControlFloat(next.metronome.gain, 0.35f, 0.0f, 1.0f, sanitized);
        if (next.metronome.subdivision < 1 || next.metronome.subdivision > 4) {
            next.metronome.subdivision = 1;
            ++sanitized;
        }
        if (next.metronome.beatsPerBar < 1 || next.metronome.beatsPerBar > 32) {
            next.metronome.beatsPerBar = 4;
            ++sanitized;
        }
        if (!validBeatUnitDenominator(next.metronome.beatUnitDenominator)) {
            next.metronome.beatUnitDenominator = 4;
            ++sanitized;
        }
        if (next.metronome.mode != MetronomeMode::Off &&
            next.metronome.mode != MetronomeMode::FreeBpm &&
            next.metronome.mode != MetronomeMode::BeatGrid) {
            next.metronome.mode = MetronomeMode::Off;
            ++sanitized;
        }

        const MetronomeControl previousMetronome = mControls.metronome;
        mControls = next;
        mAppliedControlRevision = next.revision;
        if (previousMetronome.mode != next.metronome.mode) {
            resetMetronomeScheduler();
        } else if (previousMetronome.subdivision != next.metronome.subdivision) {
            mGridTimelineValid = false;
            mGridScheduleChanged = true;
        }
        ++mDiagnostics.controlSnapshotsApplied;
        return true;
    }



    bool setBeatGrid(
        const std::int64_t *beatFrames,
        const std::uint8_t *accentFlags,
        std::size_t beatCount) noexcept {
        try {
            return setBeatGrid(AuthoredBeatGrid::create(beatFrames, accentFlags, beatCount,
                mConfiguration.maximumBeatGridPoints));
        } catch (const std::bad_alloc &) { return false; }
    }

    bool setBeatGrid(const AuthoredBeatGrid::Handle &grid) noexcept {
        if (!grid || grid->frames.size() > mConfiguration.maximumBeatGridPoints) {
            ++mDiagnostics.invalidBeatGridsRejected;
            return false;
        }
        if (AuthoredBeatGrid::same(mGrid, grid)) return true;
        mGrid = grid;
        // Rebuild future events while preserving the current voice's amplitude and phase.
        mGridTimelineValid = false;
        mGridScheduleChanged = true;
        return true;
    }

    void clearBeatGrid() noexcept {
        clearBeatGridInternal(true);
    }

    void setPostDspLoopFadeOut(std::uint64_t fadeFrames) noexcept {
        if (mDeclickRamp.setTarget(0.0f, fadeFrames, true)) ++mDiagnostics.loopFadeOutRequests;
    }

    void continuePostDspAfterLoopPolicyChange(std::uint32_t fadeFrames) noexcept {
        mDeclickRamp.setTarget(1.0f, effectiveDeclickFrames(fadeFrames));
    }

    void completePostDspLoopWrap(
        std::uint64_t selectionToken,
        std::uint64_t generation,
        std::uint32_t fadeFrames) noexcept {
        const std::uint32_t frames = effectiveDeclickFrames(fadeFrames);
        mDeclickRamp.setImmediate(0.0f);
        mDeclickRamp.setTarget(1.0f, frames);
        resetPostOwnedState(selectionToken, generation);
        ++mDiagnostics.loopWraps;
    }

    void resetPostDspForDiscontinuity(
        std::uint64_t selectionToken,
        std::uint64_t generation,
        std::uint32_t crossfadeFrames) noexcept {
        const std::uint32_t frames = effectiveDeclickFrames(crossfadeFrames);
        mDeclickRamp.setImmediate(0.0f);
        mDeclickRamp.setTarget(1.0f, frames);
        resetPostOwnedState(selectionToken, generation);
        ++mDiagnostics.discontinuityResets;
    }

    bool rebindPostDspOwner(std::uint64_t selectionToken, std::uint64_t previousGeneration,
        std::uint64_t nextGeneration) noexcept {
        if (selectionToken == 0U || selectionToken != mSelectionToken ||
            previousGeneration != mGeneration || nextGeneration <= previousGeneration) return false;
        mGeneration = nextGeneration;
        return true;
    }


    bool renderPreDspMultibus(
        const PreDspRenderBlock &input,
        float *output,
        std::uint32_t outputCapacityFrames) noexcept {
        if (output == nullptr || input.frameCount == 0 ||
            input.frameCount > mConfiguration.maximumBlockFrames ||
            outputCapacityFrames < input.frameCount) {
            ++mDiagnostics.invalidPreDspRenderCalls;
            return false;
        }
        if (input.selectionToken == 0 || input.generation == 0) {
            std::fill_n(
                output,
                static_cast<std::size_t>(input.frameCount) * kStemwiseMusicChannelCount,
                0.0F);
            ++mDiagnostics.invalidOwnershipBlocks;
            return false;
        }

        recordLaneAvailability(input);
        for (std::uint32_t frame = 0U; frame < input.frameCount; ++frame) {
            float *destination = output +
                static_cast<std::size_t>(frame) * kStemwiseMusicChannelCount;
            destination[0U] = preDspLaneSample(input.original, frame, 0U);
            destination[1U] = preDspLaneSample(input.original, frame, 1U);
            std::fill_n(destination + 2U, kStemwiseMusicChannelCount - 2U, 0.0F);
            for (std::size_t lane = 0U; lane < mControls.stemLaneCount; ++lane) {
                destination[stemwiseStemChannel(lane, 0U)] =
                    preDspLaneSample(input.stems[lane], frame, 0U);
                destination[stemwiseStemChannel(lane, 1U)] =
                    preDspLaneSample(input.stems[lane], frame, 1U);
            }
        }
        ++mDiagnostics.preDspRenderCalls;
        mDiagnostics.preDspRenderedFrames += input.frameCount;
        return true;
    }


    bool renderPostDspMultibus(
        const PostDspMultibusRenderBlock &input,
        float *output,
        std::uint32_t outputCapacityFrames) noexcept {
        if (output == nullptr || input.processedMusicBuses == nullptr ||
            input.frameCount == 0 ||
            input.frameCount > mConfiguration.maximumBlockFrames ||
            outputCapacityFrames < input.frameCount || input.outputClockStartFrame < 0 ||
            input.outputClockStartFrame >
                std::numeric_limits<std::int64_t>::max() -
                    static_cast<std::int64_t>(input.frameCount) ||
            (input.framesToBoundary && *input.framesToBoundary < input.frameCount) ||
            !std::isfinite(input.sourceTimeline.startFrame) ||
            !std::isfinite(input.sourceTimeline.endFrameExclusive) ||
            input.sourceTimeline.endFrameExclusive < input.sourceTimeline.startFrame) {
            ++mDiagnostics.invalidPostDspRenderCalls;
            return false;
        }
        if (input.selectionToken == 0 || input.generation == 0) {
            std::fill_n(
                output,
                static_cast<std::size_t>(input.frameCount) * kStemwiseMultibusStride,
                0.0F);
            ++mDiagnostics.invalidOwnershipBlocks;
            return false;
        }

        applyPostDspBoundary(input);
        preparePostDspMetronome(input);
        const long double sourceStart = input.sourceTimeline.startFrame;
        const long double sourceSpan =
            static_cast<long double>(input.sourceTimeline.endFrameExclusive) - sourceStart;
        if (mControls.metronome.mode == MetronomeMode::BeatGrid && sourceSpan > 0.0L) {
            const auto sourceRate = static_cast<double>(sourceSpan / input.frameCount);
            const bool accelerated = mGridSourceRate > 0.0 && sourceRate > mGridSourceRate &&
                !timelineNearlyEqual(sourceRate, mGridSourceRate);
            if (mNextGridEvent && mClickVoice.remainingFrames != 0U && mGridSourceRate > 0.0 &&
                (mGridScheduleChanged || accelerated)) {
                // New beat timing, subdivisions or a faster clock can overtake this voice.
                const auto untilNext = (mNextGridEvent->frame - sourceStart) * input.frameCount / sourceSpan;
                if (untilNext >= 0.0L && untilNext < mClickVoice.remainingFrames) {
                    mClickVoice.releaseBefore(static_cast<std::uint64_t>(untilNext));
                }
            }
            if (input.framesToBoundary) mClickVoice.releaseBefore(*input.framesToBoundary);
            mGridSourceRate = sourceRate;
            mGridScheduleChanged = false;
        }
        for (std::uint32_t frame = 0U; frame < input.frameCount; ++frame) {
            const float *source = input.processedMusicBuses +
                static_cast<std::size_t>(frame) * kStemwiseMusicChannelCount;
            float *destination = output +
                static_cast<std::size_t>(frame) * kStemwiseMultibusStride;
            for (std::size_t channel = 0U; channel < kStemwiseMusicChannelCount; ++channel) {
                float sample = source[channel];
                scrubPostDspNonFinite(sample);
                destination[channel] = sample;
            }
            const auto clickKind = triggerGridClick(sourceStart, sourceSpan, frame, input);
            destination[kStemwiseMultibusMetronomeClickOnset] = !clickKind ? 0.0F :
                *clickKind == ClickKind::Subdivision ? kStemwiseMetronomeSubdivisionOnset : kStemwiseMetronomeBeatOnset;
            float click = mClickVoice.next(mControls.metronome.gain);
            scrubPostDspNonFinite(click);
            destination[kStemwiseMultibusClickChannel] = click;
            destination[kStemwiseMultibusEnvelopeChannel] = mDeclickRamp.next();
        }

        mPostExpectedOutputClockFrame =
            input.outputClockStartFrame + static_cast<std::int64_t>(input.frameCount);
        mPostExpectedSourceFrame = input.sourceTimeline.endFrameExclusive;
        mPostTimelineValid = true;
        if (mControls.metronome.mode == MetronomeMode::BeatGrid) {
            mGridExpectedSourceFrame = input.sourceTimeline.endFrameExclusive;
            mGridTimelineValid = true;
            if (sourceSpan > 0.0L) {
                mLastGridSample = {sourceStart, sourceSpan * (input.frameCount - 1U), input.frameCount};
            }
        }
        ++mDiagnostics.postDspRenderCalls;
        mDiagnostics.postDspRenderedFrames += input.frameCount;
        return true;
    }



    [[nodiscard]] MixerLateControlEndpoint lateControlEndpoint() const noexcept {
        MixerLateControlEndpoint endpoint{
            .mixerRevision = mAppliedControlRevision,
            .sourceMode = mControls.sourceMode,
            .musicGain = mControls.musicGain,
            .stemInputGain = mControls.stemInputGain,
            .mixHeadroom = mControls.mixHeadroom,
            .sourceRampFrames = mControls.sourceTransitionFrames,
            .laneRampFrames = mControls.laneRampFrames,
            .masterRampFrames = mControls.masterRampFrames,
            .freeMetronome = mControls.metronome.mode == MetronomeMode::FreeBpm
                ? FreeMetronomeControl{mControls.metronome.bpm, mControls.metronome.gain,
                    mControls.metronome.subdivision, mControls.metronome.beatsPerBar,
                    mControls.metronome.beatUnitDenominator}
                : FreeMetronomeControl{},
            .gridMetronomeAudible = mControls.metronome.mode == MetronomeMode::BeatGrid &&
                mGrid && mControls.metronome.gain > 0.0F,
        };
        const bool anySoloed = std::any_of(
            mControls.stems.begin(),
            mControls.stems.begin() + mControls.stemLaneCount,
            [](const StemLaneControl &lane) noexcept { return lane.soloed; });
        const bool anyAudibleStem = std::any_of(
            mControls.stems.begin(),
            mControls.stems.begin() + mControls.stemLaneCount,
            [anySoloed](const StemLaneControl &lane) noexcept {
                return !lane.muted && (!anySoloed || lane.soloed) &&
                    lane.gain > kAudibleEpsilon;
            });
        for (std::size_t laneIndex = 0U;
             laneIndex < endpoint.effectiveStemGains.size();
             ++laneIndex) {
            const StemLaneControl &lane = mControls.stems[laneIndex];
            endpoint.effectiveStemGains[laneIndex] =
                laneIndex < mControls.stemLaneCount && anyAudibleStem && !lane.muted && (!anySoloed || lane.soloed)
                ? lane.gain
                : 0.0F;
        }
        return endpoint;
    }

    [[nodiscard]] const StemwiseMixerDiagnostics &diagnostics() const noexcept {
        return mDiagnostics;
    }

    void clearDiagnostics() noexcept {
        mDiagnostics = {};
    }

private:






    static bool timelineNearlyEqual(double left, double right) noexcept {
        const double scale = std::max({1.0, std::abs(left), std::abs(right)});
        return std::abs(left - right) <= scale * 1.0e-10;
    }

    void applyPostDspBoundary(const PostDspMultibusRenderBlock &input) noexcept {
        const bool identityChanged = input.selectionToken != mSelectionToken ||
            input.generation != mGeneration;
        if (identityChanged) {
            if (mSelectionToken != 0) ++mDiagnostics.ownershipChanges;
            resetPostOwnedState(input.selectionToken, input.generation);
        } else if (mPostTimelineValid &&
                   (input.outputClockStartFrame != mPostExpectedOutputClockFrame ||
                    !timelineNearlyEqual(
                        input.sourceTimeline.startFrame,
                        mPostExpectedSourceFrame))) {
            ++mDiagnostics.timelineDiscontinuities;
            resetMetronomeScheduler();
        }
    }

    void resetPostOwnedState(
        std::uint64_t selectionToken,
        std::uint64_t generation) noexcept {
        const bool identityChanged = selectionToken != mSelectionToken ||
            generation != mGeneration;
        const bool hadOwnedSong = mSelectionToken != 0 || mGeneration != 0;
        if (identityChanged && hadOwnedSong) clearBeatGridInternal(true);
        mSelectionToken = selectionToken;
        mGeneration = generation;
        mPostTimelineValid = false;
        resetMetronomeScheduler();
    }





    std::uint32_t effectiveDeclickFrames(std::uint32_t requested) const noexcept {
        return requested == 0 ? mControls.defaultDeclickFrames : requested;
    }

    float preDspLaneSample(
        const StereoPcmBlock &lane,
        std::uint32_t frame,
        std::size_t channel) noexcept {
        if (lane.samples == nullptr || frame >= lane.frameCount) return 0.0f;
        float sample = lane.samples[static_cast<std::size_t>(frame) * 2U + channel];
        scrubPreDspNonFinite(sample);
        return sample;
    }

    void scrubPreDspNonFinite(float &sample) noexcept {
        if (!std::isfinite(sample)) {
            sample = 0.0f;
            ++mDiagnostics.preDspNonFiniteSamplesScrubbed;
        }
    }

    void scrubPostDspNonFinite(float &sample) noexcept {
        if (!std::isfinite(sample)) {
            sample = 0.0f;
            ++mDiagnostics.postDspNonFiniteSamplesScrubbed;
        }
    }

    void recordLaneAvailability(const PreDspRenderBlock &input) noexcept {
        if (input.original.samples == nullptr) {
            ++mDiagnostics.originalMissingBlocks;
            mDiagnostics.originalUnderrunFrames += input.frameCount;
        } else if (input.original.frameCount < input.frameCount) {
            mDiagnostics.originalUnderrunFrames += input.frameCount - input.original.frameCount;
        }
        for (std::size_t lane = 0; lane < mControls.stemLaneCount; ++lane) {
            if (input.stems[lane].samples == nullptr) {
                ++mDiagnostics.stemMissingBlocks[lane];
                mDiagnostics.stemUnderrunFrames[lane] += input.frameCount;
            } else if (input.stems[lane].frameCount < input.frameCount) {
                mDiagnostics.stemUnderrunFrames[lane] += input.frameCount - input.stems[lane].frameCount;
            }
        }
    }

    bool hasSubdivisionInterval(std::size_t beat) const noexcept {
        const auto &frames = mGrid->frames;
        if (beat + 1U >= frames.size()) return false;
        const auto flags = mGrid->flags[beat];
        constexpr auto nonadjacent = kAuthoredBeatGap | kUnverifiedBeatInterval;
        if ((flags & nonadjacent) != 0U) return false;
        if ((flags & kAuthoredBeatAdjacent) != 0U) return true;
        const auto interval = frames[beat + 1U] - frames[beat];
        // Long unlabelled spans may be gaps. Explicitly adjacent beats can be slower.
        if (interval > mConfiguration.sampleRateHz * 3LL) return false;
        // Unresolved spans cannot establish a neighboring beat period.
        const auto previous = beat > 0U && (mGrid->flags[beat - 1U] & nonadjacent) == 0U
            ? frames[beat] - frames[beat - 1U] : 0LL;
        const auto following = beat + 2U < frames.size() && (mGrid->flags[beat + 1U] & nonadjacent) == 0U
            ? frames[beat + 2U] - frames[beat + 1U] : 0LL;
        const auto neighbor = std::max(previous, following);
        if (neighbor == 0) return frames.size() == 2U;
        if (interval < neighbor) return true;
        // Each imported beat is rounded to a millisecond. Comparing one span with
        // twice another can accumulate up to three milliseconds of rounding error.
        const auto rounding = std::min<std::int64_t>(
            mConfiguration.sampleRateHz * 3LL / 1000LL, neighbor / 8);
        return interval - neighbor < neighbor - rounding;
    }

    std::optional<ClickEvent> gridEvent(std::size_t &ordinal) const noexcept {
        if (!mGrid) return {};
        const auto subdivisions = mControls.metronome.subdivision;
        auto beat = ordinal / subdivisions;
        auto division = static_cast<std::int64_t>(ordinal % subdivisions);
        const auto &frames = mGrid->frames;
        if (beat >= frames.size()) return {};
        if (division != 0 && !hasSubdivisionInterval(beat)) {
            ++beat;
            if (beat >= frames.size()) return {};
            ordinal = beat * subdivisions;
            division = 0;
        }
        const auto start = frames[beat];
        if (division == 0) return ClickEvent{start,
            (mGrid->flags[beat] & kAuthoredBeatAccent) != 0U ? ClickKind::Accent : ClickKind::BaseBeat};
        const auto interval = frames[beat + 1U] - start;
        const auto offset = interval / subdivisions * division +
            (interval % subdivisions * division + subdivisions / 2) / subdivisions;
        if (offset > std::numeric_limits<std::int64_t>::max() - start) return {};
        return ClickEvent{start + offset, ClickKind::Subdivision};
    }

    void advanceGridEvent() noexcept {
        mNextGridEvent = gridEvent(mGridOrdinal);
        if (!mNextGridEvent) return;
        auto lookahead = ++mGridOrdinal;
        // A densely authored interval can round multiple subdivisions onto the same beat.
        while (const auto following = gridEvent(lookahead)) {
            if (following->frame != mNextGridEvent->frame) break;
            if (clickPriority(following->kind) > clickPriority(mNextGridEvent->kind)) mNextGridEvent = following;
            mGridOrdinal = ++lookahead;
        }
    }

    void clearBeatGridInternal(bool countDiagnostic) noexcept {
        if (!mGrid) return;
        mGrid.reset();
        resetMetronomeScheduler();
        if (countDiagnostic) ++mDiagnostics.beatGridClears;
    }

    void resetMetronomeScheduler() noexcept {
        mGridTimelineValid = false;
        mGridScheduleChanged = false;
        mGridExpectedSourceFrame = 0.0;
        mGridSourceRate = 0.0;
        mLastGridSample = {};
        mNextGridEvent.reset();
        mClickVoice = {};
    }

    void preparePostDspMetronome(const PostDspMultibusRenderBlock &input) noexcept {
        if (mControls.metronome.mode != MetronomeMode::BeatGrid ||
            (mGridTimelineValid && timelineNearlyEqual(
                input.sourceTimeline.startFrame, mGridExpectedSourceFrame))) return;
        mNextGridEvent.reset();
        if (mGrid) {
            const auto &beats = mGrid->frames;
            const auto sourceStart = static_cast<long double>(input.sourceTimeline.startFrame);
            // A live edit can rebuild the queue between the authored beat and its first
            // output sample. Only samples already rendered on this clock retire events.
            const bool continuousEdit = mGridScheduleChanged && mLastGridSample.blockFrames != 0U;
            const auto alreadyRendered = [&](std::int64_t beat) noexcept {
                return continuousEdit ? mLastGridSample.reaches(beat) : beat < sourceStart;
            };
            const auto next = std::partition_point(beats.begin(), beats.end(), alreadyRendered);
            const auto beat = next == beats.begin() ? 0U : static_cast<std::size_t>(next - beats.begin() - 1);
            mGridOrdinal = beat * mControls.metronome.subdivision;
            advanceGridEvent();
            while (mNextGridEvent && alreadyRendered(mNextGridEvent->frame)) advanceGridEvent();
        }
        mGridTimelineValid = true;
        mGridExpectedSourceFrame = input.sourceTimeline.startFrame;
    }

    std::optional<ClickKind> triggerGridClick(
        long double sourceStart, long double sourceSpan,
        std::uint32_t outputFrame, const PostDspMultibusRenderBlock &input) noexcept {
        if (mControls.metronome.mode != MetronomeMode::BeatGrid ||
            sourceSpan <= 0.0L || !mNextGridEvent) return {};
        // Compare the sample's source position before dividing by the output count.
        // An event inside this sample's interval belongs to the following sample.
        // Otherwise pre-rendered PCM can sound an exclusive B beat in the last frame
        // of a live loop, before the consumer switches to the already prepared A.
        const auto outputFrames = input.frameCount;
        const GridSamplePosition sample{sourceStart, sourceSpan * outputFrame, outputFrames};
        std::optional<ClickEvent> chosen;
        while (mNextGridEvent) {
            if (!sample.reaches(mNextGridEvent->frame)) break;
            if (!chosen || clickPriority(mNextGridEvent->kind) > clickPriority(chosen->kind)) {
                chosen = mNextGridEvent;
            }
            advanceGridEvent();
        }
        if (!chosen || mControls.metronome.gain == 0.0f) return {};
        auto duration = mConfiguration.sampleRateHz / 40U;
        if (mNextGridEvent) {
            // Stop the envelope before the next mapped onset on a densely spaced grid.
            const auto sourceDistance = mNextGridEvent->frame - chosen->frame;
            const auto outputDistance = static_cast<long double>(sourceDistance) * outputFrames / sourceSpan;
            duration = static_cast<std::uint32_t>(std::clamp(outputDistance, 1.0L,
                static_cast<long double>(duration)));
        }
        if (input.framesToBoundary) {
            duration = static_cast<std::uint32_t>(std::min<std::uint64_t>(duration,
                *input.framesToBoundary - outputFrame));
        }
        if (mClickVoice.remainingFrames != 0U) ++mDiagnostics.metronomeVoiceSteals;
        mClickVoice.start(chosen->kind, mConfiguration.sampleRateHz, duration);
        ++mDiagnostics.metronomeEvents;
        switch (chosen->kind) {
            case ClickKind::Accent: ++mDiagnostics.metronomeAccentEvents; break;
            case ClickKind::BaseBeat: ++mDiagnostics.metronomeBaseBeatEvents; break;
            case ClickKind::Subdivision: ++mDiagnostics.metronomeSubdivisionEvents; break;
        }
        return chosen->kind;
    }

    const MixerConfiguration mConfiguration;
    MixerControlSnapshot mControls{};
    std::uint64_t mAppliedControlRevision = 0;
    StemwiseMixerDiagnostics mDiagnostics{};

    LinearRamp mDeclickRamp{};


    AuthoredBeatGrid::Handle mGrid;
    GridSamplePosition mLastGridSample{};
    double mGridSourceRate{};
    std::size_t mGridOrdinal{};
    std::optional<ClickEvent> mNextGridEvent;
    ClickVoice mClickVoice{};
    bool mGridTimelineValid = false;
    bool mGridScheduleChanged = false;
    double mGridExpectedSourceFrame = 0.0;

    std::uint64_t mSelectionToken = 0;
    std::uint64_t mGeneration = 0;
    bool mPostTimelineValid = false;
    std::int64_t mPostExpectedOutputClockFrame = 0;
    double mPostExpectedSourceFrame = 0.0;


};

StemwiseMixer::StemwiseMixer(const MixerConfiguration &configuration)
    : mImpl(std::make_unique<Impl>(configuration)) {}

StemwiseMixer::~StemwiseMixer() = default;

bool StemwiseMixer::applyControls(const MixerControlSnapshot &snapshot) noexcept {
    return mImpl->applyControls(snapshot);
}



bool StemwiseMixer::setBeatGrid(
    const std::int64_t *beatFrames,
    const std::uint8_t *accentFlags,
    std::size_t beatCount) noexcept {
    return mImpl->setBeatGrid(beatFrames, accentFlags, beatCount);
}

bool StemwiseMixer::setBeatGrid(const AuthoredBeatGrid::Handle &grid) noexcept {
    return mImpl->setBeatGrid(grid);
}

void StemwiseMixer::clearBeatGrid() noexcept {
    mImpl->clearBeatGrid();
}

void StemwiseMixer::setPostDspLoopFadeOut(std::uint64_t fadeFrames) noexcept {
    mImpl->setPostDspLoopFadeOut(fadeFrames);
}

void StemwiseMixer::continuePostDspAfterLoopPolicyChange(
    std::uint32_t fadeFrames) noexcept {
    mImpl->continuePostDspAfterLoopPolicyChange(fadeFrames);
}

void StemwiseMixer::completePostDspLoopWrap(
    std::uint64_t selectionToken,
    std::uint64_t generation,
    std::uint32_t fadeFrames) noexcept {
    mImpl->completePostDspLoopWrap(selectionToken, generation, fadeFrames);
}

void StemwiseMixer::resetPostDspForDiscontinuity(
    std::uint64_t selectionToken,
    std::uint64_t generation,
    std::uint32_t crossfadeFrames) noexcept {
    mImpl->resetPostDspForDiscontinuity(
        selectionToken,
        generation,
        crossfadeFrames);
}

bool StemwiseMixer::rebindPostDspOwner(std::uint64_t selectionToken,
    std::uint64_t previousGeneration, std::uint64_t nextGeneration) noexcept {
    return mImpl->rebindPostDspOwner(selectionToken, previousGeneration, nextGeneration);
}


bool StemwiseMixer::renderPreDspMultibus(
    const PreDspRenderBlock &input,
    float *interleavedMusicBuses,
    std::uint32_t outputCapacityFrames) noexcept {
    return mImpl->renderPreDspMultibus(
        input,
        interleavedMusicBuses,
        outputCapacityFrames);
}


bool StemwiseMixer::renderPostDspMultibus(
    const PostDspMultibusRenderBlock &input,
    float *interleavedRenderPayload,
    std::uint32_t outputCapacityFrames) noexcept {
    return mImpl->renderPostDspMultibus(
        input,
        interleavedRenderPayload,
        outputCapacityFrames);
}



MixerLateControlEndpoint StemwiseMixer::lateControlEndpoint() const noexcept {
    return mImpl->lateControlEndpoint();
}

const StemwiseMixerDiagnostics &StemwiseMixer::diagnostics() const noexcept {
    return mImpl->diagnostics();
}

void StemwiseMixer::clearDiagnostics() noexcept {
    mImpl->clearDiagnostics();
}

}  // namespace stemwise::audio
