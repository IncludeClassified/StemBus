#include "LateStemMixer.h"
#include "FinalPcmFrameTag.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace stemwise::audio {
namespace {

constexpr float kAudibleEpsilon = 1.0e-6F;
constexpr float kSustainedPeakMs = 2.0F;
// Leave one float step for the rounded division and multiply at the ceiling.
constexpr float kProtectedPeak = LateStemMixer::kLimiterCeiling -
    0.5F * std::numeric_limits<float>::epsilon();
constexpr float kMetronomeHeadroom = 0.08F;
constexpr float kMetronomeHeadroomKnee = LateStemMixer::kLimiterCeiling - 2.0F * kMetronomeHeadroom;

[[nodiscard]] bool validRamp(std::uint32_t frames, std::uint32_t sampleRateHz) noexcept {
    return frames != 0U && frames <= sampleRateHz * 2U;
}

[[nodiscard]] float fitMetronomeClick(float click, float left, float right) noexcept {
    const float towardCeiling = click > 0.0F ? std::max(left, right) : -std::min(left, right);
    const float room = std::max(0.0F, LateStemMixer::kLimiterCeiling - towardCeiling);
    if (room == 0.0F) return 0.0F;
    const float magnitude = std::abs(click);
    const float knee = room * 0.85F;
    if (magnitude <= knee) return click;
    // Keep the quiet part linear and approach the remaining space without a flat clipped peak.
    const float excess = magnitude - knee;
    const float remaining = room - knee;
    return std::copysign(knee + remaining * excess / (remaining + excess), click);
}

}  // namespace

bool LateStemMixControlSnapshot::valid() const noexcept {
    constexpr std::uint32_t kAllStemLanes =
        (1U << static_cast<std::uint32_t>(kStemwiseStemBusCount)) - 1U;
    if (publicationSequence == 0U || generation == 0U || selectionToken == 0U ||
        (sourceMode != LateStemSourceMode::Original && sourceMode != LateStemSourceMode::Stems) ||
        canonicalControlRevision == 0U || sourceIntentRevision == 0U ||
        stemIntentRevision == 0U ||
        (stemGainPreviewPublicationSequence == 0U) !=
            (stemGainPreviewCoversOfferSequence == 0U) ||
        (stemGainPreviewActiveMask & ~kAllStemLanes) != 0U ||
        (requiredStemMask & ~kAllStemLanes) != 0U ||
        (requiredStemMask & (requiredStemMask + 1U)) != 0U ||
        (sourceMode == LateStemSourceMode::Stems && requiredStemMask == 0U) ||
        (stemGainPreviewActiveMask & ~requiredStemMask) != 0U ||
        (stemGainPreviewPublicationSequence == 0U && stemGainPreviewActiveMask != 0U) ||
        !freeMetronome.valid() ||
        (gridMetronomeAudible && freeMetronome.bpm != 0.0F) ||
        !std::isfinite(musicGain) ||
        !std::isfinite(stemInputGain) || stemInputGain < 0.5F || stemInputGain > 2.0F ||
        !std::isfinite(mixHeadroom) || musicGain < 0.0F || musicGain > 2.0F ||
        mixHeadroom < 0.0F || mixHeadroom > 1.0F ||
        !validRamp(sourceRampFrames, 384'000U) ||
        !validRamp(laneRampFrames, 384'000U) ||
        !validRamp(masterRampFrames, 384'000U)) {
        return false;
    }
    const bool effectiveGainsValid = std::all_of(
        effectiveStemGains.begin(),
        effectiveStemGains.end(),
        [](float gain) noexcept {
            return std::isfinite(gain) && gain >= 0.0F && gain <= 2.0F;
        });
    const bool previewGainsValid = std::all_of(
        stemGainPreviewGainBits.begin(),
        stemGainPreviewGainBits.end(),
        [this](std::uint32_t bits) noexcept {
            if (stemGainPreviewPublicationSequence == 0U) return bits == 0U;
            const float gain = std::bit_cast<float>(bits);
            return std::isfinite(gain) && gain >= 0.0F && gain <= 2.0F;
        });
    return effectiveGainsValid && previewGainsValid;
}

void LateStemMixer::LinearRamp::setImmediate(float value) noexcept {
    mCurrent = value;
    mTarget = value;
    mStep = 0.0F;
    mRemaining = 0U;
}

void LateStemMixer::LinearRamp::setTarget(float value, std::uint32_t frames) noexcept {
    // A publication for another control must not restart this in-flight ramp.
    if (value == mTarget && frames > 1U) return;
    mTarget = value;
    if (frames <= 1U || std::abs(mTarget - mCurrent) <= kAudibleEpsilon) {
        setImmediate(value);
        return;
    }
    mRemaining = frames;
    mStep = (mTarget - mCurrent) / static_cast<float>(frames - 1U);
}

float LateStemMixer::LinearRamp::next() noexcept {
    if (mRemaining == 0U) return mCurrent;
    if (mRemaining == 1U) {
        // The final audible frame must land exactly on target, even after a long trim.
        setImmediate(mTarget);
        return mTarget;
    }
    const float result = mCurrent;
    mCurrent += mStep;
    --mRemaining;
    return result;
}

float LateStemMixer::LinearRamp::target() const noexcept {
    return mTarget;
}

LateStemMixer::LateStemMixer(std::uint32_t sampleRateHz)
    : mFrameMilliseconds(1'000.0F / static_cast<float>(std::max(1U, sampleRateHz))),
      mMetronomeHeadroomRampFrames(sampleRateHz / 200U),
      mStemInputRampFrames(sampleRateHz / 20U)
{
    if (sampleRateHz < 8'000U || sampleRateHz > 384'000U) {
        throw std::invalid_argument("LateStemMixer sample rate is unsupported");
    }
    mSourceRamp.setImmediate(0.0F);
    mStemInputRamp.setImmediate(1.0F);
    for (LinearRamp &ramp : mStemGainRamps) ramp.setImmediate(1.0F);
    mMasterRamp.setImmediate(0.9F);
}

void LateStemMixer::initializeForOwner(
    const LateStemMixControlSnapshot &snapshot,
    std::uint32_t stemBusReadyMask) noexcept {
    mGeneration = snapshot.generation;
    mSelectionToken = snapshot.selectionToken;
    mPublicationSequence = snapshot.publicationSequence;
    mRequestedSourceMode = snapshot.sourceMode;
    mRequiredStemMask = snapshot.requiredStemMask;
    mStemLaneCount = static_cast<std::size_t>(std::countr_one(mRequiredStemMask));
    mSourceRampFrames = snapshot.sourceRampFrames;
    mLaneRampFrames.fill(snapshot.laneRampFrames);
    mMasterRampFrames = snapshot.masterRampFrames;
    const bool stemsEndpoint = snapshot.sourceMode == LateStemSourceMode::Stems &&
        (mRequiredStemMask != 0U && (stemBusReadyMask & mRequiredStemMask) == mRequiredStemMask);
    mSourceRamp.setImmediate(stemsEndpoint ? 1.0F : 0.0F);
    mStemInputRamp.setImmediate(snapshot.stemInputGain);
    for (std::size_t lane = 0U; lane < mStemGainRamps.size(); ++lane) {
        mStemGainRamps[lane].setImmediate(snapshot.effectiveStemGains[lane]);
    }
    const bool allMutedStems = snapshot.sourceMode == LateStemSourceMode::Stems &&
        std::all_of(snapshot.effectiveStemGains.begin(),
            snapshot.effectiveStemGains.begin() + mStemLaneCount,
            [](float gain) noexcept { return gain <= kAudibleEpsilon; });
    mMasterRamp.setImmediate(allMutedStems ? 0.0F : snapshot.musicGain * snapshot.mixHeadroom);
    mLimiter = {};
    mReadinessInitialized = true;
    mLastAllStemsReady = (mRequiredStemMask != 0U && (stemBusReadyMask & mRequiredStemMask) == mRequiredStemMask);
    mHasLastMusicSample = false;
    mLastMusicLeft = 0.0F;
    mLastMusicRight = 0.0F;
    mFallbackFromLeft = 0.0F;
    mFallbackFromRight = 0.0F;
    mFallbackTotalFrames = 0U;
    mFallbackAppliedFrames = 0U;
    if (mDiagnostics.ownerResets != std::numeric_limits<std::uint64_t>::max()) {
        ++mDiagnostics.ownerResets;
    }
}

bool LateStemMixer::applyControl(
    const LateStemMixControlSnapshot &snapshot,
    std::uint32_t stemBusReadyMask) noexcept {
    if (!snapshot.valid() ||
        (stemBusReadyMask & ~kStemwiseAllStemBusesReadyMask) != 0U ||
        (mGeneration != 0U &&
         (snapshot.generation != mGeneration || snapshot.selectionToken != mSelectionToken)) ||
        (snapshot.generation == mGeneration && snapshot.selectionToken == mSelectionToken &&
         snapshot.publicationSequence <= mPublicationSequence)) {
        if (mDiagnostics.controlSnapshotsRejected !=
            std::numeric_limits<std::uint64_t>::max()) {
            ++mDiagnostics.controlSnapshotsRejected;
        }
        return false;
    }
    if (mGeneration == 0U) {
        initializeForOwner(snapshot, stemBusReadyMask);
    } else {
        mPublicationSequence = snapshot.publicationSequence;
        mRequestedSourceMode = snapshot.sourceMode;
        mRequiredStemMask = snapshot.requiredStemMask;
        mStemLaneCount = static_cast<std::size_t>(std::countr_one(mRequiredStemMask));
        mSourceRampFrames = snapshot.sourceRampFrames;
        mLaneRampFrames.fill(snapshot.laneRampFrames);
        mMasterRampFrames = snapshot.masterRampFrames;
        const bool stemsEndpoint = snapshot.sourceMode == LateStemSourceMode::Stems &&
            (mRequiredStemMask != 0U && (stemBusReadyMask & mRequiredStemMask) == mRequiredStemMask);
        // Prime the inaudible bank at its measured level and saved mix. Otherwise
        // the source blend exposes old mute states and a second, slower trim ramp.
        // A reversal with any Stems weight still needs the live control ramps.
        const bool stemsHidden = mSourceRamp.current() == 0.0F;
        mSourceRamp.setTarget(stemsEndpoint ? 1.0F : 0.0F, mSourceRampFrames);
        mStemInputRamp.setTarget(snapshot.stemInputGain, stemsHidden ? 1U : mStemInputRampFrames);
        const bool allMutedStems = snapshot.sourceMode == LateStemSourceMode::Stems &&
            std::all_of(
                snapshot.effectiveStemGains.begin(),
                snapshot.effectiveStemGains.begin() + mStemLaneCount,
                [](float gain) noexcept { return gain <= kAudibleEpsilon; });
        for (std::size_t lane = 0U; lane < mStemGainRamps.size(); ++lane) {
            mStemGainRamps[lane].setTarget(
                snapshot.effectiveStemGains[lane], stemsHidden ? 1U : mLaneRampFrames[lane]);
        }
        mMasterRamp.setTarget(
            allMutedStems ? 0.0F : snapshot.musicGain * snapshot.mixHeadroom,
            mMasterRampFrames);
    }
    if (mDiagnostics.controlSnapshotsApplied != std::numeric_limits<std::uint64_t>::max()) {
        ++mDiagnostics.controlSnapshotsApplied;
    }
    return true;
}

void LateStemMixer::reset() noexcept {
    mGeneration = 0U;
    mSelectionToken = 0U;
    mPublicationSequence = 0U;
    mRequestedSourceMode = LateStemSourceMode::Original;
    mSourceRamp.setImmediate(0.0F);
    mStemInputRamp.setImmediate(1.0F);
    for (LinearRamp &ramp : mStemGainRamps) ramp.setImmediate(1.0F);
    mMasterRamp.setImmediate(0.9F);
    mLimiter = {};
    mMetronomeHeadroomInitialized = false;
    mReadinessInitialized = false;
    mLastAllStemsReady = false;
    mHasLastMusicSample = false;
    mLastMusicLeft = 0.0F;
    mLastMusicRight = 0.0F;
    mFallbackFromLeft = 0.0F;
    mFallbackFromRight = 0.0F;
    mFallbackTotalFrames = 0U;
    mFallbackAppliedFrames = 0U;
}

void LateStemMixer::processLimiter(float &left, float &right) noexcept {
    const float peak = std::max(std::abs(left), std::abs(right));
    float gain = mLimiter.gain;
    if (gain < 1.0F) {
        // Give an isolated attack a short recovery. Repeated peaks need a hold
        // across bass half-cycles so the gain does not follow each oscillation.
        const float holdMs = mLimiter.sustained ? 20.0F : 1.0F;
        const float releaseMs = mLimiter.sustained ? 90.0F : 18.0F;
        const float elapsed = static_cast<float>(++mLimiter.framesSincePeak) * mFrameMilliseconds;
        if (elapsed >= holdMs + releaseMs) {
            mLimiter = {};
            gain = 1.0F;
        } else if (elapsed > holdMs) {
            const float t = (elapsed - holdMs) / releaseMs;
            gain += (1.0F - gain) * (t * t * (3.0F - 2.0F * t));
        }
    }
    if (peak > kLimiterCeiling) {
        // The attack must take effect on this frame. Remember the actual
        // stereo gain, including for peaks shorter than one callback.
        const float required = kProtectedPeak / peak;
        if (required <= gain) {
            gain = required;
            mLimiter.gain = required;
            mLimiter.framesSincePeak = 0U;
            mLimiter.sustained = static_cast<float>(mLimiter.ageFrames) * mFrameMilliseconds >= kSustainedPeakMs;
        }
    }
    if (gain >= 1.0F) return;
    if (!mLimiter.sustained) ++mLimiter.ageFrames;
    if (mDiagnostics.limiterActiveFrames != std::numeric_limits<std::uint64_t>::max()) {
        ++mDiagnostics.limiterActiveFrames;
    }
    left *= gain;
    right *= gain;
}

void LateStemMixer::scrubFinite(float &sample) noexcept {
    if (std::isfinite(sample)) return;
    sample = 0.0F;
    if (mDiagnostics.nonFiniteSamplesScrubbed !=
        std::numeric_limits<std::uint64_t>::max()) {
        ++mDiagnostics.nonFiniteSamplesScrubbed;
    }
}

void LateStemMixer::safetyClamp(float &sample) noexcept {
    const float clamped = std::clamp(sample, -kLimiterCeiling, kLimiterCeiling);
    if (clamped != sample &&
        mDiagnostics.limiterSafetyClamps != std::numeric_limits<std::uint64_t>::max()) {
        ++mDiagnostics.limiterSafetyClamps;
    }
    sample = clamped;
}

std::uint32_t LateStemMixer::controlRampFramesRemaining() const noexcept {
    auto remaining = std::max({mSourceRamp.remaining(), mMasterRamp.remaining(),
        mFallbackTotalFrames - mFallbackAppliedFrames, mMetronomeHeadroomRamp.remaining()});
    if (stemReadinessAffectsSource()) remaining = std::max(remaining, mStemInputRamp.remaining());
    for (std::size_t lane = 0U; lane < mStemLaneCount; ++lane) {
        remaining = std::max(remaining, mStemGainRamps[lane].remaining());
    }
    return remaining;
}

bool LateStemMixer::stemReadinessAffectsSource() const noexcept {
    // Stems can still be in the current mix after Original becomes the target.
    return mRequestedSourceMode == LateStemSourceMode::Stems ||
        mSourceRamp.current() > kAudibleEpsilon;
}

bool LateStemMixer::mix(
    const float *interleavedMultibus,
    std::size_t frameCount,
    std::uint32_t stemBusReadyMask,
    float *interleavedStereo,
    FreeMetronomeClock *freeMetronome,
    OutputTimelineFrameTag *timelineTags,
    bool gridMetronomeAudible,
    bool *wholeRunSettled) noexcept {
    if (mGeneration == 0U || interleavedMultibus == nullptr ||
        interleavedStereo == nullptr || frameCount == 0U ||
        (stemBusReadyMask & ~kStemwiseAllStemBusesReadyMask) != 0U) {
        return false;
    }
    const bool allStemsReady = (mRequiredStemMask != 0U && (stemBusReadyMask & mRequiredStemMask) == mRequiredStemMask);
    const bool readinessChanged = mReadinessInitialized &&
        allStemsReady != mLastAllStemsReady;
    if (readinessChanged && !allStemsReady && stemReadinessAffectsSource() && mHasLastMusicSample) {
        mFallbackFromLeft = mLastMusicLeft;
        mFallbackFromRight = mLastMusicRight;
        mFallbackTotalFrames = std::max(mSourceRampFrames, 1U);
        mFallbackAppliedFrames = 0U;
    }
    if (!allStemsReady) {
        // An incomplete set is one unavailable endpoint, never a partial mix. The bounded
        // fallback below owns continuity; source weighting must already represent Original.
        mSourceRamp.setImmediate(0.0F);
    }
    mReadinessInitialized = true;
    mLastAllStemsReady = allStemsReady;
    const float safeSourceTarget =
        mRequestedSourceMode == LateStemSourceMode::Stems && allStemsReady ? 1.0F : 0.0F;
    if (mSourceRamp.target() != safeSourceTarget) {
        mSourceRamp.setTarget(safeSourceTarget, mSourceRampFrames);
    }

    const bool reserveMetronomeHeadroom = gridMetronomeAudible ||
        (freeMetronome != nullptr && freeMetronome->hasAudibleControl());
    const float headroomTarget = reserveMetronomeHeadroom ? 1.0F : 0.0F;
    if (!mMetronomeHeadroomInitialized) {
        mMetronomeHeadroomRamp.setImmediate(headroomTarget);
        mMetronomeHeadroomInitialized = true;
    } else if (headroomTarget != mMetronomeHeadroomRamp.target()) {
        mMetronomeHeadroomRamp.setTarget(headroomTarget, mMetronomeHeadroomRampFrames);
        // Give a newly enabled attack headroom on its first frame.
        if (reserveMetronomeHeadroom) (void) mMetronomeHeadroomRamp.next();
    }
    // Readiness and the queued block's click mode can start ramps without a new mix publication.
    // Sample the actual state after those transitions are armed and before consuming any frames.
    if (wholeRunSettled != nullptr) *wholeRunSettled = controlRampFramesRemaining() == 0U;
    for (std::size_t frame = 0U; frame < frameCount; ++frame) {
        const float *payload = interleavedMultibus + frame * kStemwiseMultibusStride;
        float originalLeft = payload[stemwiseOriginalChannel(0U)];
        float originalRight = payload[stemwiseOriginalChannel(1U)];
        scrubFinite(originalLeft);
        scrubFinite(originalRight);

        float stemsLeft = 0.0F;
        float stemsRight = 0.0F;
        // The trim belongs to the recorded set. Advance once per frame, even
        // when unavailable, and never apply it to Original or the click bus.
        const float stemInputGain = mStemInputRamp.next();
        for (std::size_t lane = 0U; lane < mStemLaneCount; ++lane) {
            const float gain = mStemGainRamps[lane].next();
            if (allStemsReady) {
                float left = payload[stemwiseStemChannel(lane, 0U)];
                float right = payload[stemwiseStemChannel(lane, 1U)];
                scrubFinite(left);
                scrubFinite(right);
                stemsLeft += (left * stemInputGain) * gain;
                stemsRight += (right * stemInputGain) * gain;
            }
        }

#if defined(STEMWISE_MERGER_TEST_CAPTURE)
        if (mTestLinearCapture != nullptr) {
            mTestLinearCapture[frame * 2U] = stemsLeft;
            mTestLinearCapture[frame * 2U + 1U] = stemsRight;
        }
#endif
        const float sourceWeight = mSourceRamp.next();
        const float originalWeight = 1.0F - sourceWeight;
        const float masterGain = mMasterRamp.next();
        float click = payload[kStemwiseMultibusClickChannel];
        float envelope = payload[kStemwiseMultibusEnvelopeChannel];
        scrubFinite(click);
        scrubFinite(envelope);
        envelope = std::clamp(envelope, 0.0F, 1.0F);
        float musicLeft =
            (originalLeft * originalWeight + stemsLeft * sourceWeight) * masterGain;
        float musicRight =
            (originalRight * originalWeight + stemsRight * sourceWeight) * masterGain;
        // A brief decoder/readiness recovery must not tear down an in-flight safety fallback.
        // Continue the same cached-music transition while the newly complete Stems endpoint
        // begins its normal source ramp; otherwise the first ready frame can jump directly from
        // a partially blended fallback to live Original/Stems PCM.
        if (mFallbackAppliedFrames < mFallbackTotalFrames) {
            const float newWeight = mFallbackTotalFrames <= 1U
                ? 1.0F
                : static_cast<float>(mFallbackAppliedFrames) /
                    static_cast<float>(mFallbackTotalFrames - 1U);
            const float cachedWeight = 1.0F - newWeight;
            musicLeft = mFallbackFromLeft * cachedWeight + musicLeft * newWeight;
            musicRight = mFallbackFromRight * cachedWeight + musicRight * newWeight;
            ++mFallbackAppliedFrames;
        }
        mLastMusicLeft = musicLeft;
        mLastMusicRight = musicRight;
        mHasLastMusicSample = true;
        // Source discontinuities fade music only. A source-grid attack at Loop A keeps its onset.
        musicLeft *= envelope;
        musicRight *= envelope;
        scrubFinite(musicLeft);
        scrubFinite(musicRight);
        processLimiter(musicLeft, musicRight);
        // Reserve space on hot music while the click clock is active, independent of its waveform.
        const float headroom = mMetronomeHeadroomRamp.next();
        if (headroom > 0.0F) {
            const float peak = std::max(std::abs(musicLeft), std::abs(musicRight));
            if (peak > kMetronomeHeadroomKnee) {
                // A quadratic knee reaches the reserved ceiling with zero slope at full scale.
                const float excess = peak - kMetronomeHeadroomKnee;
                const float attenuation = excess * excess / (4.0F * kMetronomeHeadroom * peak);
                const float gain = 1.0F - headroom * attenuation;
                musicLeft *= gain;
                musicRight *= gain;
            }
        }
        const auto freeClick = freeMetronome != nullptr ? freeMetronome->next() : FreeMetronomeClock::Sample{};
        const float clickSample = click + freeClick.value;
        const float clickContribution = clickSample == 0.0F
            ? 0.0F : fitMetronomeClick(clickSample, musicLeft, musicRight);
        float left = musicLeft + clickContribution;
        float right = musicRight + clickContribution;
        safetyClamp(left);
        safetyClamp(right);
        if (timelineTags != nullptr) {
            const float gridOnset = payload[kStemwiseMultibusMetronomeClickOnset];
            const bool beatAttack = freeClick.baseBeatOnset ||
                gridOnset == kStemwiseMetronomeBeatOnset;
            timelineTags[frame].metronomeClickOnset = beatAttack &&
                (left != musicLeft || right != musicRight);
            timelineTags[frame].freeBeatInBar = freeClick.beatInBar;
            timelineTags[frame].gridClick = !gridMetronomeAudible ? GridClickFrame::None :
                gridOnset != 0.0F ? GridClickFrame::Attack : GridClickFrame::Tail;
            timelineTags[frame].metronomeContribution = clickContribution;
        }
        interleavedStereo[frame * 2U] = left;
        interleavedStereo[frame * 2U + 1U] = right;
        if (!allStemsReady && mRequestedSourceMode == LateStemSourceMode::Stems &&
            mDiagnostics.safeOriginalFallbackFrames !=
                std::numeric_limits<std::uint64_t>::max()) {
            ++mDiagnostics.safeOriginalFallbackFrames;
        }
    }
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    const auto frames = static_cast<std::uint64_t>(frameCount);
    mDiagnostics.renderedFrames = frames > maximum - mDiagnostics.renderedFrames
        ? maximum
        : mDiagnostics.renderedFrames + frames;
    return true;
}

const LateStemMixerDiagnostics &LateStemMixer::diagnostics() const noexcept {
    return mDiagnostics;
}

}  // namespace stemwise::audio
