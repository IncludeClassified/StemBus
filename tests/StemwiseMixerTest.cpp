#include "AllocationProbeAttributes.h"
#include "FinalPcmFrameTag.h"
#include "StemwiseMixer.h"
#include "LateStemMixer.h"
#include "MergerKnownAnswer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <limits>
#include <new>
#include <source_location>
#include <vector>

namespace {

std::atomic<bool> gTrackAllocations{false};
std::atomic<std::uint64_t> gAllocationCount{0};
std::atomic<std::size_t> gAllocationBytes{0};

}  // namespace

STEMWISE_ALLOCATION_HOOK void *operator new(std::size_t size) {
    if (gTrackAllocations.load(std::memory_order_relaxed)) {
        gAllocationCount.fetch_add(1, std::memory_order_relaxed);
        gAllocationBytes.fetch_add(size, std::memory_order_relaxed);
    }
    if (void *allocation = std::malloc(size)) return allocation;
    throw std::bad_alloc();
}

STEMWISE_ALLOCATION_HOOK void *operator new[](std::size_t size) {
    return ::operator new(size);
}

STEMWISE_ALLOCATION_HOOK void operator delete(void *allocation) noexcept {
    std::free(allocation);
}

STEMWISE_ALLOCATION_HOOK void operator delete[](void *allocation) noexcept {
    std::free(allocation);
}

STEMWISE_ALLOCATION_HOOK void operator delete(void *allocation, std::size_t) noexcept {
    std::free(allocation);
}

STEMWISE_ALLOCATION_HOOK void operator delete[](void *allocation, std::size_t) noexcept {
    std::free(allocation);
}


#include <cassert>

using namespace stemwise::audio;
namespace {
constexpr std::size_t kFrames = 256;
using Music = std::array<float, kFrames * kStemwiseMusicChannelCount>;
using Payload = std::array<float, kFrames * kStemwiseMultibusStride>;
void render(StemwiseMixer &mixer, Music &music, Payload &payload, std::int64_t output,
            double start, double end, std::uint64_t generation = 1) {
    const auto before = gAllocationCount.load();
    gTrackAllocations.store(true);
    const bool accepted = mixer.renderPostDspMultibus(
        {music.data(), kFrames, output, {start, end}, 1, generation}, payload.data(), kFrames);
    gTrackAllocations.store(false);
    assert(accepted && gAllocationCount.load() == before);
}
MixerConfiguration configuration() {
    MixerConfiguration result{};
    result.maximumBlockFrames = kFrames;
    return result;
}
void publishedStemsPreserveUnityAndFollowLateMuteAndSolo() {
    StemwiseMixer mixer(configuration());
    MixerControlSnapshot controls{};
    controls.stemLaneCount = 3U;
    controls.mixHeadroom = 1.0F;
    assert(mixer.applyControls(controls));
    const float original[]{.5F, -.5F};
    const float first[]{.25F, -.125F};
    const float second[]{-.125F, .25F};
    const float remaining[]{.125F, -.25F};
    PreDspRenderBlock input{};
    input.selectionToken = input.generation = 1U;
    input.frameCount = 1U;
    input.original = {original, 1U};
    input.stems[0] = {first, 1U};
    input.stems[1] = {second, 1U};
    input.stems[2] = {remaining, 1U};
    Music raw{};
    assert(mixer.renderPreDspMultibus(input, raw.data(), kFrames));
    assert(raw[2] == .25F && raw[3] == -.125F && raw[4] == -.125F && raw[5] == .25F &&
           raw[6] == .125F && raw[7] == -.25F);
    Payload payload{};
    auto publish = [&](std::int64_t clock) {
        const auto start = static_cast<double>(clock);
        const PostDspMultibusRenderBlock post{raw.data(), 1U, clock, {start, start + 1.0}, 1U, 1U, {}};
        const auto before = gAllocationCount.load();
        gTrackAllocations = true;
        const bool accepted = mixer.renderPostDspMultibus(post, payload.data(), kFrames);
        gTrackAllocations = false;
        assert(accepted && before == gAllocationCount.load());
    };
    publish(0);
    assert(std::equal(raw.begin(), raw.begin() + kStemwiseMusicChannelCount, payload.begin()));
    // A callback may select the prepared Stems buses after Original was rendered.
    auto check = [&](float left, float right) {
        ++controls.revision;
        assert(mixer.applyControls(controls));
        const auto endpoint = mixer.lateControlEndpoint();
        LateStemMixControlSnapshot callback{};
        callback.publicationSequence = callback.generation = callback.selectionToken = 1U;
        callback.canonicalControlRevision = callback.sourceIntentRevision = callback.stemIntentRevision = 1U;
        callback.sourceMode = endpoint.sourceMode == MixerSourceMode::Stems
            ? LateStemSourceMode::Stems : LateStemSourceMode::Original;
        callback.requiredStemMask = stemwiseRequiredStemMask(3U);
        callback.effectiveStemGains = endpoint.effectiveStemGains;
        callback.mixHeadroom = endpoint.mixHeadroom;
        LateStemMixer late;
        float pcm[2]{};
        assert(late.applyControl(callback, callback.requiredStemMask));
        assert(late.mix(payload.data(), 1U, callback.requiredStemMask, pcm));
        assert(pcm[0] == left && pcm[1] == right);
    };
    check(.5F, -.5F);
    controls.sourceMode = MixerSourceMode::Stems;
    check(.25F, -.125F);
    controls.stems[0].muted = true;
    check(0.0F, 0.0F);
    controls.stems[2].soloed = true;
    check(.125F, -.25F);
    controls.stems[2].soloed = false;
    controls.stems[0] = {1.0F, false, true};
    check(.25F, -.125F);
}
void currentMultibusPreservesMusicAndSeparatesClickAndEnvelope() {
    StemwiseMixer mixer(configuration());
    MixerControlSnapshot controls{};
    controls.metronome = {MetronomeMode::BeatGrid, 120.f, 1.f, 1, 4, 4};
    assert(mixer.applyControls(controls));
    const std::int64_t grid[]{0, 24'000};
    const std::uint8_t accents[]{1, 0};
    assert(mixer.setBeatGrid(grid, accents, 2));
    Music music{}; Payload payload{};
    for (std::size_t i=0;i<music.size();++i) music[i] = static_cast<float>(i % 47)/32.f;
    music[17] = std::numeric_limits<float>::quiet_NaN();
    render(mixer,music,payload,0,0,kFrames);
    bool click=false;
    for (std::size_t frame=0;frame<kFrames;++frame) {
        for (std::size_t c=0;c<kStemwiseMusicChannelCount;++c) {
            const auto source=music[frame*kStemwiseMusicChannelCount+c];
            assert(payload[frame*kStemwiseMultibusStride+c] == (std::isfinite(source)?source:0.f));
        }
        click |= payload[frame*kStemwiseMultibusStride+kStemwiseMultibusClickChannel] != 0.f;
        assert(payload[frame*kStemwiseMultibusStride+kStemwiseMultibusEnvelopeChannel] == 1.f);
    }
    assert(click && mixer.diagnostics().postDspNonFiniteSamplesScrubbed == 1);
    assert(mixer.diagnostics().metronomeEvents == 1);
}
void identicalBeatGridPreservesLiveClickTail() {
    StemwiseMixer reference(configuration()), repeated(configuration());
    MixerControlSnapshot controls{};
    controls.metronome = {MetronomeMode::BeatGrid, 120.f, 1.f, 1, 4, 1};
    const std::int64_t grid[]{0, 24'000};
    const std::uint8_t accents[]{1, 0};
    for (auto *mixer : {&reference, &repeated}) {
        assert(mixer->applyControls(controls));
        assert(mixer->setBeatGrid(grid, accents, 2));
    }
    Music music{}; Payload expected{}, actual{};
    render(reference, music, expected, 0, 0, kFrames);
    render(repeated, music, actual, 0, 0, kFrames);
    assert(expected == actual);
    assert(repeated.setBeatGrid(grid, accents, 2));
    ++controls.revision;
    controls.metronome.bpm = 98.4f;
    assert(repeated.applyControls(controls));
    render(reference, music, expected, kFrames, kFrames, 2 * kFrames);
    render(repeated, music, actual, kFrames, kFrames, 2 * kFrames);
    assert(std::any_of(expected.begin(), expected.end(), [](float value) { return value != 0.f && value != 1.f; }));
    assert(expected == actual);
}

void gridGainChangesApplyToTheCurrentClickWithoutMovingTheNextBeat() {
    StemwiseMixer reference(configuration()), edited(configuration());
    MixerControlSnapshot controls{};
    controls.metronome = {MetronomeMode::BeatGrid, 120.f, 1.f, 1, 4, 4};
    const std::int64_t grid[]{0, 24'000};
    const std::uint8_t accents[]{1, 0};
    for (auto *mixer : {&reference, &edited}) {
        assert(mixer->applyControls(controls));
        assert(mixer->setBeatGrid(grid, accents, 2));
    }
    Music music{};
    Payload expected{}, actual{};
    render(reference, music, expected, 0, 0, kFrames);
    render(edited, music, actual, 0, 0, kFrames);
    assert(actual[kStemwiseMultibusClickChannel] == 1.f);
    ++controls.revision;
    controls.metronome.gain = .25f;
    assert(edited.applyControls(controls));
    render(reference, music, expected, kFrames, kFrames, 2 * kFrames);
    render(edited, music, actual, kFrames, kFrames, 2 * kFrames);
    assert(expected[kStemwiseMultibusClickChannel] != 0.f);
    for (std::size_t frame = 0U; frame < kFrames; ++frame) {
        const auto offset = frame * kStemwiseMultibusStride;
        assert(actual[offset + kStemwiseMultibusClickChannel] ==
            .25f * expected[offset + kStemwiseMultibusClickChannel]);
        assert(actual[offset + kStemwiseMultibusMetronomeClickOnset] == 0.f);
    }

    // The still-decaying attack must be inaudible under mute and cannot reappear
    // if the user unmutes before its original tail would have finished.
    for (const float gain : {0.f, .25f}) {
        ++controls.revision;
        controls.metronome.gain = gain;
        assert(edited.applyControls(controls));
        const auto start = gain == 0.f ? 2 * kFrames : 3 * kFrames;
        render(edited, music, actual, start,
            static_cast<double>(start), static_cast<double>(start + kFrames));
        for (std::size_t frame = 0U; frame < kFrames; ++frame) {
            const auto offset = frame * kStemwiseMultibusStride;
            assert(actual[offset + kStemwiseMultibusClickChannel] == 0.f);
            assert(actual[offset + kStemwiseMultibusMetronomeClickOnset] == 0.f);
        }
    }
    for (std::uint32_t frame = 4 * kFrames; frame <= 24'000U; ++frame) {
        assert(edited.renderPostDspMultibus(
            {music.data(), 1U, frame, {static_cast<double>(frame), static_cast<double>(frame + 1U)}, 1U, 1U},
            actual.data(), 1U));
        assert(actual[kStemwiseMultibusMetronomeClickOnset] ==
            (frame == 24'000U ? kStemwiseMetronomeBeatOnset : 0.f));
    }
    assert(actual[kStemwiseMultibusClickChannel] == .25f * .86f);
}

void freeGainChangesApplyToTheCurrentClickWithoutMovingTheNextBeat() {
    FreeMetronomeClock reference(48'000U), edited(48'000U);
    FreeMetronomeControl controls{120.f, 1.f, 1U, 4U, 4U};
    reference.select(1U, 1U, controls);
    edited.select(1U, 1U, controls);
    assert(reference.next().value == 1.f);
    assert(edited.next().value == 1.f);
    controls.gain = .25f;
    edited.select(1U, 1U, controls);
    const auto expected = reference.next();
    const auto reduced = edited.next();
    assert(expected.value != 0.f);
    assert(reduced.value == .25f * expected.value && !reduced.onset);

    controls.gain = 0.f;
    edited.select(1U, 1U, controls);
    const auto muted = edited.next();
    assert(muted.value == 0.f && !muted.onset);
    controls.gain = .25f;
    edited.select(1U, 1U, controls);
    for (std::uint32_t frame = 3U; frame <= 24'000U; ++frame) {
        const auto click = edited.next();
        assert(click.value == (frame == 24'000U ? .25f * .86f : 0.f));
        assert(click.onset == (frame == 24'000U));
    }
}

void freeSubdivisionEditReleasesTheCurrentVoiceBeforeTheNextAttack() {
    FreeMetronomeClock reference(48'000U), edited(48'000U);
    const FreeMetronomeControl original{400.f, 1.f, 1U, 4U, 32U};
    for (auto *clock : {&reference, &edited}) clock->select(1U, 1U, original);
    for (std::uint32_t frame = 0U; frame < 180U; ++frame) {
        assert(edited.next().value == reference.next().value);
    }

    // One beat is 900 frames. Four subdivisions bring the next attack forward
    // to frame 225 while the first accent is still sounding.
    auto faster = original;
    faster.subdivision = 4U;
    edited.select(1U, 1U, faster);
    for (std::uint32_t frame = 180U; frame < 225U; ++frame) {
        const auto previous = reference.next();
        const auto click = edited.next();
        assert(!click.onset);
        if (frame == 180U) assert(click.value == previous.value);
        if (frame == 224U) {
            assert(std::abs(previous.value) > .03f);
            assert(std::abs(click.value) < .002f);
        }
    }
    const auto subdivision = edited.next();
    assert(subdivision.onset && !subdivision.baseBeatOnset && subdivision.value == .62f);
}

void editingGridAccentAndSubdivisionPreservesTheCurrentClick() {
    StemwiseMixer reference(configuration()), edited(configuration());
    MixerControlSnapshot controls{};
    controls.metronome = {MetronomeMode::BeatGrid, 120.f, 1.f, 1, 4, 4};
    const std::int64_t grid[]{0, 24'000, 48'000};
    const std::uint8_t original[]{1, 0, 0}, changed[]{1, 1, 0};
    for (auto *mixer : {&reference, &edited}) {
        assert(mixer->applyControls(controls));
        assert(mixer->setBeatGrid(grid, original, 3));
    }
    Music music{}; Payload expected{}, actual{};
    render(reference, music, expected, 0, 0, kFrames);
    render(edited, music, actual, 0, 0, kFrames);
    assert(edited.setBeatGrid(grid, changed, 3));
    ++controls.revision;
    controls.metronome.subdivision = 2;
    assert(edited.applyControls(controls));
    render(reference, music, expected, kFrames, kFrames, 2 * kFrames);
    render(edited, music, actual, kFrames, kFrames, 2 * kFrames);
    assert(expected[kStemwiseMultibusClickChannel] != 0.f);
    assert(expected == actual);
    for (std::size_t clock = 2 * kFrames; clock <= 24'000; clock += kFrames) {
        render(edited, music, actual, clock, static_cast<double>(clock), static_cast<double>(clock + kFrames));
        if (clock <= 12'000 && 12'000 < clock + kFrames) {
            assert(actual[(12'000 - clock) * kStemwiseMultibusStride + kStemwiseMultibusMetronomeClickOnset] ==
                kStemwiseMetronomeSubdivisionOnset);
        }
        if (24'000 < clock + kFrames) {
            assert(actual[(24'000 - clock) * kStemwiseMultibusStride + kStemwiseMultibusClickChannel] == 1.f);
        }
    }
}

void denseSongScheduleEditReleasesTheCurrentClickBeforeTheNextAttack() {
    for (const bool updateBeatCoverage : {false, true}) {
        StemwiseMixer reference(configuration()), edited(configuration());
        MixerControlSnapshot controls{};
        controls.metronome = {MetronomeMode::BeatGrid, 400.f, 1.f,
            static_cast<std::uint8_t>(updateBeatCoverage ? 4U : 1U), 4, 4};
        const std::int64_t grid[]{0, 4'800, 9'600};
        const std::uint8_t original[]{static_cast<std::uint8_t>(kAuthoredBeatAccent |
            (updateBeatCoverage ? kUnverifiedBeatInterval : 0U)), 0, 0};
        Music music{};
        Payload expected{}, actual{};
        for (auto *mixer : {&reference, &edited}) {
            assert(mixer->applyControls(controls));
            assert(mixer->setBeatGrid(grid, original, 3));
            render(*mixer, music, actual, 0, 0, 2 * kFrames);
        }
        if (updateBeatCoverage) {
            // New meter evidence verifies adjacency across two previously unlinked beats.
            const std::uint8_t confirmed[]{kAuthoredBeatAccent | kAuthoredBeatAdjacent, 0, 0};
            assert(edited.setBeatGrid(grid, confirmed, 3));
        } else {
            ++controls.revision;
            controls.metronome.subdivision = 4;
            assert(edited.applyControls(controls));
        }

        // At 2x the 100 ms source beat lasts 2,400 output frames. The new subdivision
        // lands at frame 600 while the original 1,200-frame accent is still sounding.
        constexpr std::size_t attack = 600U;
        for (std::size_t clock = kFrames; clock <= attack; clock += kFrames) {
            const auto sourceStart = static_cast<double>(2 * clock);
            const auto sourceEnd = static_cast<double>(2 * (clock + kFrames));
            render(reference, music, expected, clock, sourceStart, sourceEnd);
            render(edited, music, actual, clock, sourceStart, sourceEnd);
            if (clock == kFrames) {
                assert(expected[kStemwiseMultibusClickChannel] != 0.f);
                assert(actual[kStemwiseMultibusClickChannel] == expected[kStemwiseMultibusClickChannel]);
            }
            for (std::size_t i = 0; i < kFrames; ++i) {
                const auto sample = i * kStemwiseMultibusStride + kStemwiseMultibusClickChannel;
                const auto marker = i * kStemwiseMultibusStride + kStemwiseMultibusMetronomeClickOnset;
                assert(actual[marker] == (clock + i == attack ? kStemwiseMetronomeSubdivisionOnset : 0.f));
                if (clock + i + 1U == attack) {
                    assert(std::abs(expected[sample]) > .01f);
                    assert(std::abs(actual[sample]) < .002f);
                }
                if (clock + i == attack) assert(actual[sample] == .62f);
            }
        }
        assert(edited.diagnostics().metronomeVoiceSteals == 0U);
    }
}

void movingAFutureBeatOnlyShortensAnOverlappingClickTail() {
    constexpr std::int64_t oldBeat = 3'072, naturalTailEnd = 1'200;
    for (const std::int64_t newBeat : {1'024, 1'280}) {
        StemwiseMixer reference(configuration()), edited(configuration());
        MixerControlSnapshot controls{};
        controls.metronome = {MetronomeMode::BeatGrid, 120.f, 1.f, 1, 4, 4};
        const std::int64_t original[]{0, oldBeat, 24'000}, revised[]{0, newBeat, 24'000};
        const std::uint8_t accents[]{1, 0, 1};
        Music music{};
        Payload expected{}, actual{};
        for (auto *mixer : {&reference, &edited}) {
            assert(mixer->applyControls(controls));
            assert(mixer->setBeatGrid(original, accents, 3));
            render(*mixer, music, actual, 0, 0, kFrames);
        }
        assert(edited.setBeatGrid(revised, accents, 3));
        for (std::int64_t first = kFrames; first <= oldBeat; first += kFrames) {
            render(edited, music, actual, first,
                static_cast<double>(first), static_cast<double>(first + kFrames));
            if (first < newBeat) {
                render(reference, music, expected, first,
                    static_cast<double>(first), static_cast<double>(first + kFrames));
                if (first == kFrames) {
                    assert(expected[kStemwiseMultibusClickChannel] != 0.f);
                    assert(expected[kStemwiseMultibusClickChannel] == actual[kStemwiseMultibusClickChannel]);
                }
                if (newBeat > naturalTailEnd) assert(expected == actual);
                else if (first + static_cast<std::int64_t>(kFrames) == newBeat) {
                    const auto lastSample = (kFrames - 1U) * kStemwiseMultibusStride + kStemwiseMultibusClickChannel;
                    assert(std::abs(expected[lastSample]) > .002f);
                    assert(std::abs(actual[lastSample]) < .002f);
                }
            }
            for (std::size_t frame = 0; frame < kFrames; ++frame) {
                const auto marker = first == newBeat && frame == 0U ? kStemwiseMetronomeBeatOnset : 0.f;
                assert(actual[frame * kStemwiseMultibusStride + kStemwiseMultibusMetronomeClickOnset] == marker);
            }
            if (first == newBeat) assert(actual[kStemwiseMultibusClickChannel] == .86f);
        }
        assert(edited.diagnostics().metronomeVoiceSteals == 0U);
    }
}

void variableGridFindsTheNextSubdivisionAfterSeekAndControlChange() {
    StemwiseMixer mixer(configuration());
    MixerControlSnapshot controls{};
    controls.metronome = {MetronomeMode::BeatGrid, 120.f, 1.f, 2, 4, 4};
    assert(mixer.applyControls(controls));
    const std::int64_t beats[]{0, 1000, 2400, 3000};
    const std::uint8_t accents[]{1, 0, 0, 1};
    assert(mixer.setBeatGrid(beats, accents, 4));
    Music music{}; Payload payload{};
    auto requireOnset = [&](std::size_t expected) {
        for (std::size_t i = 0; i < expected; ++i) assert(payload[i*kStemwiseMultibusStride+kStemwiseMultibusClickChannel] == 0.f);
        assert(payload[expected*kStemwiseMultibusStride+kStemwiseMultibusClickChannel] != 0.f);
    };
    render(mixer, music, payload, 0, 460, 716);
    requireOnset(40); // half of the 0..1000 interval
    controls.revision++;
    controls.metronome.subdivision = 4;
    assert(mixer.applyControls(controls));
    render(mixer, music, payload, kFrames, 1520, 1776);
    requireOnset(180); // second subdivision of the 1000..2400 interval
    assert(mixer.diagnostics().metronomeSubdivisionEvents == 2U && mixer.diagnostics().metronomeEvents == 2U);
}
void explicitGridAccentsAndSubdivisionDuplicateAndOverflowBounds() {
    StemwiseMixer mixer(configuration()); Music music{}; Payload payload{};
    MixerControlSnapshot controls{};
    controls.metronome = {MetronomeMode::BeatGrid, 120.f, 1.f, 4, 4, 4};
    assert(mixer.applyControls(controls));
    const std::int64_t grid[]{0,100,200,300}; const std::uint8_t accents[]{0,1,0,1};
    assert(mixer.setBeatGrid(grid,accents,4));
    render(mixer,music,payload,0,0,400);
    assert(mixer.diagnostics().metronomeEvents == 13);
    assert(mixer.diagnostics().metronomeAccentEvents == 2);
    assert(mixer.diagnostics().metronomeBaseBeatEvents == 2);
    assert(mixer.diagnostics().metronomeSubdivisionEvents == 9);
    const auto before=mixer.diagnostics().invalidBeatGridsRejected;
    const std::uint8_t twoAccents[]{1,0};
    const std::int64_t invalid[]{1,1}; assert(!mixer.setBeatGrid(invalid,twoAccents,2));
    assert(mixer.diagnostics().invalidBeatGridsRejected == before+1);
    const std::int64_t extremes[]{INT64_MAX-1000,INT64_MAX};
    assert(mixer.setBeatGrid(extremes,twoAccents,2));
    const std::int64_t shortGrid[]{0,1};
    assert(mixer.setBeatGrid(shortGrid,twoAccents,2));
    mixer.clearDiagnostics();
    mixer.resetPostDspForDiscontinuity(1,1,1);
    render(mixer,music,payload,0,0,2);
    assert(mixer.diagnostics().metronomeEvents == 2);
}
void freeBpmUsesOutputClockAndMeterAndRetainsVoiceAcrossUnrelatedControls() {
    FreeMetronomeClock clock(48'000U);
    const FreeMetronomeControl controls{120.f, 0.5f, 2U, 6U, 8U};
    clock.select(1U, 2U, controls);
    for (std::uint32_t frame = 0; frame < 25'000; ++frame) {
        if (frame % 256U == 0U) clock.select(1U, 2U, controls);
        const auto click = clock.next();
        assert(click.onset == (frame % 6'000U == 0U));
        if (click.onset) {
            const auto strength = frame == 0U ? 1.0f : (frame % 12'000U == 0U ? .86f : .62f);
            assert(click.value == controls.gain * strength);
        }
    }
    clock.select(2U, 2U, controls);
    assert(clock.next().onset);
}

void freeTempoEditRetainsElapsedPhaseAfterABeat() {
    FreeMetronomeClock reference(48'000U), edited(48'000U);
    const FreeMetronomeControl tempo120{120.f, 1.f, 1U, 4U, 4U};
    auto tempo119 = tempo120;
    tempo119.bpm = 119.f;
    reference.select(1U, 1U, tempo120);
    edited.select(1U, 1U, tempo120);
    for (std::uint32_t frame = 0; frame <= 24'000; ++frame) {
        const auto before = edited.next();
        assert(before.onset == (frame % 24'000 == 0));
        assert(before.value == reference.next().value);
    }
    // The second attack has already sounded. One sample of the previous 500 ms beat
    // has elapsed, leaving almost one full beat at 119 BPM, not another attack at 4 ms.
    edited.select(1U, 1U, tempo119);
    assert(edited.next().value == reference.next().value);
    for (std::uint32_t frame = 24'002; frame <= 48'203; ++frame) {
        const auto after = edited.next();
        assert(after.onset == (frame == 48'202U));
        assert(after.baseBeatOnset == after.onset);
    }
}

void freeTempoEditPreservesPhaseAtAnUnplayedRoundedBeat() {
    FreeMetronomeClock clock(48'000U);
    clock.select(1U, 1U, {397.f, 1.f, 2U, 4U, 32U});
    for (std::uint32_t frame = 0; frame < 907U; ++frame) {
        const auto click = clock.next();
        assert(click.onset == (frame == 0U || frame == 453U));
        assert(click.baseBeatOnset == (frame == 0U));
    }

    // The second beat is at 360000/397 frames and still owes its attack at 907.
    // At the edit, 907*397/360000 beats have elapsed. The next half and full
    // beats at 20 BPM are at 288780.6 and 576780.6 frames on this clock.
    clock.select(1U, 1U, {20.f, 1.f, 2U, 4U, 1U});
    for (std::uint32_t frame = 907U; frame <= 576'907U; ++frame) {
        const auto click = clock.next();
        assert(click.onset == (frame == 907U || frame == 288'781U || frame == 576'781U));
        assert(click.baseBeatOnset == (frame == 907U || frame == 576'781U));
    }
}

void freeSubdivisionEditDropsAnUnplayedAttackOutsideTheNewGrid() {
    FreeMetronomeClock clock(48'000U);
    clock.select(1U, 1U, {397.f, 1.f, 4U, 4U, 32U});
    for (std::uint32_t frame = 0; frame < 227U; ++frame) {
        const auto click = clock.next();
        assert(click.onset == (frame == 0U));
    }

    // The old quarter-subdivision attack rounds up to frame 227. The new grid
    // omits it, but its elapsed phase still places the next half beat at 144036.6.
    clock.select(1U, 1U, {20.f, 1.f, 2U, 4U, 1U});
    for (std::uint32_t frame = 227U; frame <= 144'227U; ++frame) {
        const auto click = clock.next();
        assert(click.onset == (frame == 144'037U));
        assert(!click.baseBeatOnset);
    }
}

void enablingFreeClickStartsAtTheFirstConsumedFrame() {
    constexpr std::uint32_t wholeNoteFrames = 576'000U;
    FreeMetronomeClock clock(48'000U);
    const FreeMetronomeControl controls{20.f, .35f, 1U, 4U, 1U};
    clock.select(1U, 2U, {});
    for (std::uint32_t frame = 0; frame < 1000; ++frame) {
        assert(!clock.next().onset);
    }
    clock.select(1U, 2U, controls);
    for (std::uint32_t frame = 0; frame <= wholeNoteFrames; ++frame) {
        if (frame % 256U == 0U) clock.select(1U, 2U, controls);
        const auto click = clock.next();
        assert(click.onset == (frame == 0U || frame == wholeNoteFrames));
        assert(click.baseBeatOnset == click.onset);
    }
    clock.select(1U, 2U, {});
    assert(clock.next().value == 0.f);
    clock.select(1U, 2U, controls);
    assert(clock.next().baseBeatOnset);
}

void sparseGridSubdividesOnlySupportedIntervals() {
    StemwiseMixer mixer(configuration());
    MixerControlSnapshot controls{};
    controls.metronome = {MetronomeMode::BeatGrid, 120.f, 1.f, 2, 4, 4};
    assert(mixer.applyControls(controls));
    // Exactly doubled and one-ms-shorter missing beats, then a long uncovered gap.
    const std::int64_t grid[]{0, 24'000, 72'000, 96'000, 143'952, 167'952, 384'000, 408'000};
    const std::uint8_t accents[]{1, 0, 0, 1, 0, 0, 0, 0};
    assert(mixer.setBeatGrid(grid, accents, 8));
    Music music{}; Payload payload{};
    std::vector<std::size_t> onsets;
    for (std::size_t clock = 0; clock < 432'000; clock += kFrames) {
        render(mixer, music, payload, clock, static_cast<double>(clock), static_cast<double>(clock + kFrames));
        for (std::size_t frame = 0; frame < kFrames; ++frame) {
            if (payload[frame * kStemwiseMultibusStride + kStemwiseMultibusMetronomeClickOnset] != 0.f) {
                onsets.push_back(clock + frame);
            }
        }
    }
    const std::vector<std::size_t> expected{
        0, 12'000, 24'000, 72'000, 84'000, 96'000, 143'952, 155'952, 167'952, 384'000, 396'000, 408'000
    };
    assert(onsets == expected);
}
void denseClickVoicesFinishBeforeTheNextAttack() {
    FreeMetronomeClock clock(48'000U);
    clock.select(1U, 1U, {400.f, 1.f, 4U, 4U, 32U});
    // 400 quarter notes/minute, eight 32nds per quarter and four clicks per beat.
    // Every click begins with only its own amplitude even at these adjacent onsets.
    for (std::uint32_t frame = 0; frame < 8'000; ++frame) {
        const auto click = clock.next();
        assert(click.onset == (frame % 225U == 0U));
        if (click.onset) {
            const auto ordinal = frame / 225U;
            assert(click.value == (ordinal % 16U == 0U ? 1.f : ordinal % 4U == 0U ? .86f : .62f));
        }
    }
    StemwiseMixer mixer(configuration());
    MixerControlSnapshot controls{};
    controls.metronome = {MetronomeMode::BeatGrid, 120.f, 1.f, 4, 4, 4};
    assert(mixer.applyControls(controls));
    const std::int64_t grid[]{0, 100, 200, 300};
    const std::uint8_t accents[]{1, 0, 0, 0};
    assert(mixer.setBeatGrid(grid, accents, 4));
    Music music{}; Payload payload{};
    render(mixer, music, payload, 0, 0, kFrames);
    for (std::size_t frame = 0; frame < kFrames; frame += 25U) {
        const float *sample = payload.data() + frame * kStemwiseMultibusStride;
        assert(sample[kStemwiseMultibusMetronomeClickOnset] ==
            (frame % 100U == 0U ? kStemwiseMetronomeBeatOnset : kStemwiseMetronomeSubdivisionOnset));
        assert(sample[kStemwiseMultibusClickChannel] == (frame == 0U ? 1.f : frame % 100U == 0U ? .86f : .62f));
    }
}

void denseFreeClockKeepsItsBarPhaseAcrossLiveMeterChanges() {
    FreeMetronomeClock clock(48'000U);
    FreeMetronomeControl control{400.f, 1.f, 4U, 32U, 32U};
    clock.select(1U, 1U, control);
    // 400 quarter notes per minute puts 32nd-note beats 900 frames apart.
    // Edit the meter three frames before its second bar wrap while the last
    // subdivision is still ringing. The beat number and cadence keep running.
    constexpr std::uint32_t beatFrames = 900U, stepFrames = 225U;
    constexpr std::uint32_t editFrame = 64U * beatFrames - 3U;
    for (std::uint32_t frame = 0U; frame < 79U * beatFrames; ++frame) {
        if (frame == editFrame) {
            control.beatsPerBar = 7U;
            clock.select(1U, 1U, control);
        }
        const auto sample = clock.next();
        assert(sample.onset == (frame % stepFrames == 0U));
        assert(sample.baseBeatOnset == (frame % beatFrames == 0U));
        assert(std::isfinite(sample.value) && std::abs(sample.value) <= 1.f);
        if (frame % stepFrames == stepFrames - 1U) assert(std::abs(sample.value) < .002f);
        if (sample.baseBeatOnset) {
            const auto beat = frame / beatFrames;
            // Accents at 0 and 32 in the first meter. Beat 64 is still on time,
            // and the new meter makes 70 and 77 downbeats.
            const bool accent = beat == 0U || beat == 32U || beat == 70U || beat == 77U;
            assert(sample.value == (accent ? 1.f : .86f));
        } else if (sample.onset) {
            assert(sample.value == .62f);
        }
    }
}

void knownGapCannotAuthorizeASubdivisionInItsUnnumberedNeighbor() {
    const auto run = [](const auto &beats, const auto &flags) {
        StemwiseMixer mixer(configuration());
        MixerControlSnapshot controls{};
        controls.metronome = {MetronomeMode::BeatGrid, 120.f, 1.f, 2, 4, 4};
        assert(mixer.applyControls(controls));
        assert(mixer.setBeatGrid(beats.data(), flags.data(), beats.size()));
        Music music{};
        Payload payload{};
        std::vector<std::size_t> subdivisions;
        for (std::size_t clock = 0; clock <= static_cast<std::size_t>(beats.back()); clock += kFrames) {
            render(mixer, music, payload, clock, static_cast<double>(clock), static_cast<double>(clock + kFrames));
            for (std::size_t frame = 0; frame < kFrames; ++frame) {
                if (payload[frame * kStemwiseMultibusStride + kStemwiseMultibusMetronomeClickOnset] ==
                    kStemwiseMetronomeSubdivisionOnset) subdivisions.push_back(clock + frame);
            }
        }
        return subdivisions;
    };
    const std::array<std::int64_t, 4> mixed{0, 24'000, 72'000, 168'000};
    const std::array<std::int64_t, 4> onlyGaps{0, 96'000, 144'000, 240'000};
    assert((run(mixed, std::array<std::uint8_t, 4>{kAuthoredBeatAdjacent, 0, kAuthoredBeatGap, 0}) ==
        std::vector<std::size_t>{12'000U}));
    assert(run(onlyGaps, std::array<std::uint8_t, 4>{kAuthoredBeatGap, 0, kAuthoredBeatGap, 0}).empty());
}

void authoredBeatAdjacencyOwnsSubdivisionAtTempoChanges() {
    StemwiseMixer mixer(configuration());
    MixerControlSnapshot controls{};
    controls.metronome = {MetronomeMode::BeatGrid, 120.f, 1.f, 2, 4, 4};
    assert(mixer.applyControls(controls));
    const std::int64_t grid[]{0, 24'000, 60'000, 84'000, 132'000, 156'000};
    const std::uint8_t flags[]{kAuthoredBeatAccent | kAuthoredBeatAdjacent, kAuthoredBeatGap, 0, kAuthoredBeatAdjacent, 0, 0};
    assert(mixer.setBeatGrid(grid, flags, 6));
    Music music{}; Payload payload{};
    std::vector<std::size_t> subdivisions;
    for (std::size_t clock = 0; clock < 157'000; clock += kFrames) {
        render(mixer, music, payload, clock, static_cast<double>(clock), static_cast<double>(clock + kFrames));
        for (std::size_t frame = 0; frame < kFrames; ++frame) {
            if (payload[frame * kStemwiseMultibusStride + kStemwiseMultibusMetronomeClickOnset] ==
                kStemwiseMetronomeSubdivisionOnset) subdivisions.push_back(clock + frame);
        }
    }
    assert((subdivisions == std::vector<std::size_t>{12'000, 72'000, 108'000, 144'000}));
}
void slowedGridEmitsEveryVerifiedBeatAndSubdivisionExactlyOnce() {
    constexpr double tempo = 0.77;
    std::array<std::int64_t, 32> grid{};
    std::array<std::uint8_t, grid.size()> accents{};
    for (std::size_t beat = 0; beat < grid.size(); ++beat) {
        const auto milliseconds = 117 + std::llround(static_cast<double>(beat) * 60'000.0 / 98.0);
        grid[beat] = milliseconds * 48;
        accents[beat] = beat % 4 == 0 ? 1 : 0;
    }
    const auto end = static_cast<std::int64_t>(std::ceil(static_cast<double>(grid.back()) / tempo)) + 2'048;
    for (const auto subdivisions : {std::uint8_t{1}, std::uint8_t{2}, std::uint8_t{4}}) {
        StemwiseMixer mixer(configuration());
        MixerControlSnapshot controls{};
        controls.metronome = {MetronomeMode::BeatGrid, 98.f * static_cast<float>(tempo), 1.f,
            subdivisions, 4, 4};
        assert(mixer.applyControls(controls));
        assert(mixer.setBeatGrid(grid.data(), accents.data(), grid.size()));
        Music music{}; Payload payload{};
        std::vector<std::int64_t> onsets;
        std::vector<float> kinds;
        for (std::int64_t clock = 0; clock < end; clock += kFrames) {
            render(mixer, music, payload, clock, static_cast<double>(clock) * tempo,
                static_cast<double>(clock + kFrames) * tempo);
            for (std::size_t frame = 0; frame < kFrames; ++frame) {
                const auto offset = frame * kStemwiseMultibusStride;
                const float onset = payload[offset + kStemwiseMultibusMetronomeClickOnset];
                if (onset != 0.f) {
                    assert(payload[offset + kStemwiseMultibusClickChannel] != 0.f);
                    onsets.push_back(clock + static_cast<std::int64_t>(frame));
                    kinds.push_back(onset);
                }
            }
        }
        const auto expectedCount = 1 + (grid.size() - 1) * subdivisions;
        assert(onsets.size() == expectedCount);
        for (std::size_t index = 0; index < expectedCount; ++index) {
            const auto beat = index / subdivisions;
            const auto subdivision = index % subdivisions;
            const auto sourceFrame = subdivision == 0 ? grid[beat] : std::llround(
                std::lerp(static_cast<double>(grid[beat]), static_cast<double>(grid[beat + 1]),
                    static_cast<double>(subdivision) / subdivisions));
            // This offset avoids ties with the 77/100 output interval's exact endpoints.
            assert((sourceFrame * 100) % 77 != 0);
            assert(onsets[index] == (sourceFrame * 100 + 76) / 77);
            assert(kinds[index] == (subdivision == 0
                ? kStemwiseMetronomeBeatOnset : kStemwiseMetronomeSubdivisionOnset));
        }
        assert(mixer.diagnostics().metronomeEvents == expectedCount);
        assert(mixer.diagnostics().metronomeAccentEvents == 8);
        assert(mixer.diagnostics().metronomeVoiceSteals == 0);
    }
}

void longVerifiedAdjacentBeatsKeepTheirSubdivision() {
    constexpr std::int64_t midpoint = 144'000;
    constexpr std::size_t center = kFrames / 2;
    const std::int64_t beats[]{0, 2 * midpoint};
    for (const auto flag : {kAuthoredBeatAdjacent, kAuthoredBeatGap, std::uint8_t{0U}}) {
        StemwiseMixer mixer(configuration());
        MixerControlSnapshot controls{};
        controls.metronome = {MetronomeMode::BeatGrid, 20.f, .35f, 2, 2, 2};
        assert(mixer.applyControls(controls));
        const std::uint8_t flags[]{flag, 0U};
        assert(mixer.setBeatGrid(beats, flags, 2));
        Music music{}; Payload payload{};
        render(mixer, music, payload, 0, midpoint - center, midpoint + center);
        for (std::size_t frame = 0; frame < kFrames; ++frame) {
            const auto onset = payload[frame * kStemwiseMultibusStride + kStemwiseMultibusMetronomeClickOnset];
            assert(onset == (flag == kAuthoredBeatAdjacent && frame == center
                    ? kStemwiseMetronomeSubdivisionOnset : 0.f));
        }
    }
}

void exclusiveSourceEndLeavesTheBoundaryBeatForTheNextBlock() {
    StemwiseMixer mixer(configuration());
    MixerControlSnapshot controls{};
    controls.metronome = {MetronomeMode::BeatGrid, 120.f, .35f, 1, 4, 4};
    assert(mixer.applyControls(controls));
    const std::int64_t beats[]{100, 24'100};
    const std::uint8_t flags[]{kAuthoredBeatAccent, 0U};
    assert(mixer.setBeatGrid(beats, flags, 2));
    Music music{}; Payload payload{};
    constexpr std::uint32_t frames = 120;
    assert(mixer.renderPostDspMultibus(
        {music.data(), frames, 0, {7.6, 100.0}, 1, 1}, payload.data(), kFrames));
    assert(mixer.diagnostics().metronomeEvents == 0U);
    render(mixer, music, payload, frames, 100, 100 + kFrames);
    assert(payload[kStemwiseMultibusMetronomeClickOnset] == kStemwiseMetronomeBeatOnset);
    assert(payload[kStemwiseMultibusClickChannel] == .35f);
    assert(mixer.diagnostics().metronomeEvents == 1U);
}

void gridEditsKeepTheBeatBetweenAdjacentOutputSamples() {
    for (const bool reviseGrid : {false, true}) {
        for (const double previousEnd : {100.25, 101.25}) {
            for (const bool jump : {false, true}) {
                StemwiseMixer mixer(configuration());
                MixerControlSnapshot controls{};
                controls.metronome = {MetronomeMode::BeatGrid, 120.f, .35f, 1, 4, 4};
                const std::int64_t beats[]{100, 24'100, 48'100};
                const std::uint8_t accents[]{1U, 0U, 0U};
                assert(mixer.applyControls(controls));
                assert(mixer.setBeatGrid(beats, accents, 3));
                Music music{};
                Payload payload{};
                constexpr auto frames = 100U;
                assert(mixer.renderPostDspMultibus({music.data(), frames, 0,
                    {previousEnd - frames, previousEnd}, 1, 1}, payload.data(), frames));
                const bool alreadyPlayed = previousEnd == 101.25;
                assert(mixer.diagnostics().metronomeEvents == (alreadyPlayed ? 1U : 0U));

                if (reviseGrid) {
                    const std::uint8_t revisedAccents[]{1U, 1U, 0U};
                    assert(mixer.setBeatGrid(beats, revisedAccents, 3));
                } else {
                    ++controls.revision;
                    controls.metronome.subdivision = 2;
                    assert(mixer.applyControls(controls));
                }

                // The authored beat is at 100. The unchanged mapping would first reach
                // it at 100.25, so a continuous edit must keep the owed attack on that
                // sample. A fresh source jump must never replay the passed beat.
                const auto sourceStart = previousEnd + (jump ? .25 : 0.);
                assert(mixer.renderPostDspMultibus({music.data(), frames, frames,
                    {sourceStart, sourceStart + frames}, 1, 1}, payload.data(), frames));
                const bool owed = !alreadyPlayed && !jump;
                assert(payload[kStemwiseMultibusMetronomeClickOnset] ==
                    (owed ? kStemwiseMetronomeBeatOnset : 0.f));
                if (owed) assert(payload[kStemwiseMultibusClickChannel] == .35f);
                assert(mixer.diagnostics().metronomeEvents == (alreadyPlayed || owed ? 1U : 0U));
            }
        }
    }
}

void exactInteriorSourceEdgesBelongToTheFollowingOutputFrame() {
    struct TimingCase {
        double sourceStart, sourceEnd;
        std::uint32_t outputFrames;
        std::int64_t sourceBeat;
        std::uint32_t expectedOnset;
    };
    const TimingCase cases[]{
        {0.0, 15.0, 15U, 3, 3U},
        {0.0, 15.0, 30U, 3, 6U},
        {0.0, 30.0, 15U, 6, 3U},
        {.25, 15.25, 15U, 3, 3U},
        {.75, 15.75, 15U, 4, 4U}
    };
    for (const auto &timing : cases) {
        StemwiseMixer mixer(configuration()), split(configuration());
        MixerControlSnapshot controls{};
        controls.metronome = {MetronomeMode::BeatGrid, 120.f, .35f, 1, 4, 4};
        const std::int64_t beats[]{timing.sourceBeat, timing.sourceBeat + 24'000};
        const std::uint8_t flags[]{1, 0};
        for (auto *renderer : {&mixer, &split}) {
            assert(renderer->applyControls(controls));
            assert(renderer->setBeatGrid(beats, flags, 2));
        }
        Music music{};
        Payload payload{}, splitPayload{};
        assert(mixer.renderPostDspMultibus({music.data(), timing.outputFrames, 0,
            {timing.sourceStart, timing.sourceEnd}, 1, 1}, payload.data(), timing.outputFrames));
        const auto cut = timing.expectedOnset;
        const auto remaining = timing.outputFrames - cut;
        const auto sourceCut = timing.sourceStart +
            (timing.sourceEnd - timing.sourceStart) * cut / timing.outputFrames;
        assert(split.renderPostDspMultibus({music.data(), cut, 0, {timing.sourceStart, sourceCut}, 1, 1},
            splitPayload.data(), cut));
        assert(split.renderPostDspMultibus({music.data(), remaining, cut, {sourceCut, timing.sourceEnd}, 1, 1},
            splitPayload.data() + cut * kStemwiseMultibusStride, remaining));
        assert(splitPayload == payload);
        for (std::uint32_t frame = 0U; frame < timing.outputFrames; ++frame) {
            const auto offset = frame * kStemwiseMultibusStride;
            assert(payload[offset + kStemwiseMultibusMetronomeClickOnset] ==
                (frame == timing.expectedOnset ? kStemwiseMetronomeBeatOnset : 0.f));
            const auto sample = payload[offset + kStemwiseMultibusClickChannel];
            if (frame < timing.expectedOnset) assert(sample == 0.f);
            if (frame == timing.expectedOnset) assert(sample == .35f);
        }
    }
}

void gridAttackAtLoopHeadIsAudibleWhileMusicFadesIn() {
    StemwiseMixer mixer(configuration());
    MixerControlSnapshot controls{};
    controls.metronome = {MetronomeMode::BeatGrid, 120.f, .35f, 1, 4, 4};
    assert(mixer.applyControls(controls));
    const std::int64_t beats[]{0, 24'000};
    const std::uint8_t flags[]{kAuthoredBeatAccent, 0U};
    assert(mixer.setBeatGrid(beats, flags, 2));
    Music music{}; Payload payload{};
    music.fill(.5f);
    render(mixer, music, payload, 0, 500, 500 + kFrames);
    mixer.completePostDspLoopWrap(1, 1, 240);
    render(mixer, music, payload, kFrames, 0, kFrames);
    assert(payload[kStemwiseMultibusEnvelopeChannel] == 0.f);
    LateStemMixer late;
    LateStemMixControlSnapshot callback{};
    callback.publicationSequence = callback.generation = callback.selectionToken = 1;
    callback.canonicalControlRevision = callback.sourceIntentRevision = callback.stemIntentRevision = 1;
    assert(late.applyControl(callback));
    std::array<float, kFrames * 2U> output{};
    std::array<OutputTimelineFrameTag, kFrames> tags{};
    assert(late.mix(payload.data(), kFrames, 0, output.data(), nullptr, tags.data(),
        mixer.lateControlEndpoint().gridMetronomeAudible));
    assert(output[0] == .35f && output[1] == .35f && tags[0].metronomeClickOnset);
    assert(!tags[1].metronomeClickOnset);
}

void linearGridBlocksKeepTheirTailAndSourceJumpsRetireIt() {
    for (const bool explicitWrap : {false, true}) {
        StemwiseMixer mixer(configuration());
        MixerControlSnapshot controls{};
        controls.metronome = {MetronomeMode::BeatGrid, 120.f, .35f, 1, 4, 4};
        assert(mixer.applyControls(controls));
        const std::int64_t beats[]{0, 24'000};
        const std::uint8_t flags[]{kAuthoredBeatAccent, 0U};
        assert(mixer.setBeatGrid(beats, flags, 2));
        Music music{}; Payload payload{};
        render(mixer, music, payload, 0, 0, kFrames);
        render(mixer, music, payload, kFrames, kFrames, 2 * kFrames);
        assert(payload[kStemwiseMultibusClickChannel] != 0.f);
        assert(mixer.diagnostics().metronomeEvents == 1U);
        if (explicitWrap) mixer.completePostDspLoopWrap(1, 1, 240);
        render(mixer, music, payload, 2 * kFrames, 10'000, 10'000 + kFrames);
        for (std::size_t frame = 0; frame < kFrames; ++frame) {
            const auto offset = frame * kStemwiseMultibusStride;
            assert(payload[offset + kStemwiseMultibusClickChannel] == 0.f);
            assert(payload[offset + kStemwiseMultibusMetronomeClickOnset] == 0.f);
        }
    }
}

void denseClicksPreserveOrdinaryMusicAndReserveSpaceInHotStereo() {
    LateStemMixControlSnapshot callback{};
    callback.publicationSequence = callback.generation = callback.selectionToken = 1;
    callback.canonicalControlRevision = callback.sourceIntentRevision = callback.stemIntentRevision = 1;
    callback.mixHeadroom = 1.f;
    constexpr float ceiling = LateStemMixer::kLimiterCeiling;
    for (const float amplitude : {.7f, 4.f}) {
        for (const float leftSign : {1.f, -1.f}) {
            for (const float rightSign : {1.f, -1.f}) {
                LateStemMixer reference;
                LateStemMixer dense;
                assert(reference.applyControl(callback));
                assert(dense.applyControl(callback));
                FreeMetronomeClock clock(48'000);
                clock.select(1, 1, {400.f, 1.f, 4, 4, 32});
                Payload payload{};
                for (std::size_t frame = 0; frame < kFrames; ++frame) {
                    const auto offset = frame * kStemwiseMultibusStride;
                    payload[offset] = amplitude * leftSign;
                    payload[offset + 1] = amplitude * rightSign;
                    payload[offset + kStemwiseMultibusEnvelopeChannel] = 1.f;
                }
                bool foundNegativeClick = false;
                for (std::size_t first = 0; first < 4 * 900; first += kFrames) {
                    std::array<float, 2 * kFrames> baseline{}, actual{};
                    std::array<OutputTimelineFrameTag, kFrames> tags{};
                    assert(reference.mix(payload.data(), kFrames, 0, baseline.data()));
                    assert(dense.mix(payload.data(), kFrames, 0, actual.data(), &clock, tags.data()));
                    for (std::size_t frame = 0; frame < kFrames; ++frame) {
                        const float musicLeft = amplitude == 4.f ? .9f * leftSign : baseline[frame * 2];
                        const float musicRight = amplitude == 4.f ? .9f * rightSign : baseline[frame * 2 + 1];
                        const float leftClick = actual[frame * 2] - musicLeft;
                        const float rightClick = actual[frame * 2 + 1] - musicRight;
                        assert(std::abs(leftClick - rightClick) < 2.e-6f);
                        assert(std::abs(actual[frame * 2]) <= ceiling);
                        assert(std::abs(actual[frame * 2 + 1]) <= ceiling);
                        const auto outputFrame = first + frame;
                        assert(tags[frame].metronomeClickOnset == (outputFrame % 900 == 0));
                        if (outputFrame % 225 == 0) assert(leftClick > .05f);
                        foundNegativeClick |= leftClick < -.01f;
                    }
                }
                assert(foundNegativeClick);
                assert(dense.diagnostics().limiterActiveFrames == reference.diagnostics().limiterActiveFrames);
                clock.select(1, 1, {400.f, 0.f, 4, 4, 32});
                std::array<float, 2 * kFrames> baseline{}, muted{};
                for (int block = 0; block < 2; ++block) {
                    assert(reference.mix(payload.data(), kFrames, 0, baseline.data()));
                    assert(dense.mix(payload.data(), kFrames, 0, muted.data(), &clock));
                }
                assert(muted == baseline);
            }
        }
    }

    // A queued attack marker alone cannot claim an audible pulse.
    LateStemMixer late;
    assert(late.applyControl(callback));
    const std::array<float, kStemwiseMultibusStride> silentAttack = [] {
        std::array<float, kStemwiseMultibusStride> frame{};
        frame[kStemwiseMultibusEnvelopeChannel] = 1.f;
        frame[kStemwiseMultibusMetronomeClickOnset] = kStemwiseMetronomeBeatOnset;
        return frame;
    }();
    std::array<float, 2> output{};
    OutputTimelineFrameTag tag{};
    assert(late.mix(silentAttack.data(), 1, 0, output.data(), nullptr, &tag));
    assert(!tag.metronomeClickOnset);

    // The reserved headroom tapers high music levels rather than flattening them.
    std::array<float, 2 * kStemwiseMultibusStride> nearCeiling{};
    nearCeiling[0] = nearCeiling[1] = .91f;
    nearCeiling[kStemwiseMultibusStride] = nearCeiling[kStemwiseMultibusStride + 1U] = .96f;
    nearCeiling[kStemwiseMultibusEnvelopeChannel] =
        nearCeiling[kStemwiseMultibusStride + kStemwiseMultibusEnvelopeChannel] = 1.f;
    std::array<float, 4> highs{};
    LateStemMixer tapered;
    assert(tapered.applyControl(callback));
    assert(tapered.mix(nearCeiling.data(), 2, 0, highs.data(), nullptr, nullptr, true));
    assert(highs[0] > .82f && highs[2] > highs[0] && highs[2] < .90f);
}

void metronomeHeadroomFollowsOwnedControlsWithoutSteppingHotMusic() {
    const LateStemMixControlSnapshot owned{
        .publicationSequence = 1U, .generation = 1U, .selectionToken = 1U,
        .canonicalControlRevision = 1U, .sourceIntentRevision = 1U, .stemIntentRevision = 1U,
        .requiredStemMask = 0U, .mixHeadroom = 1.f
    };
    LateStemMixer late;
    assert(late.applyControl(owned, 0U));
    Payload hot{};
    for (std::size_t frame = 0U; frame < kFrames; ++frame) {
        const auto offset = frame * kStemwiseMultibusStride;
        hot[offset] = 4.f;
        hot[offset + 1U] = -4.f;
        hot[offset + kStemwiseMultibusEnvelopeChannel] = 1.f;
    }
    std::array<float, 2 * kFrames> pcm{};
    FreeMetronomeClock free(48'000U);
    FreeMetronomeControl click{120.f, .25f, 1U, 4U, 4U};
    assert(late.mix(hot.data(), kFrames, 0U, pcm.data(), nullptr, nullptr, true));
    float previous = pcm[2U * (kFrames - 1U)];
    assert(std::abs(previous - .9f) < 1.e-6f);
    auto verifySteps = [&](std::size_t frames) {
        for (std::size_t frame = 0U; frame < frames; ++frame) {
            // The identical click is added to both channels. Their difference
            // isolates the antisymmetric music from the metronome signal.
            const float music = (pcm[2U * frame] - pcm[2U * frame + 1U]) * .5f;
            assert(std::abs(music - previous) < .001f);
            previous = music;
        }
    };
    assert(late.mix(hot.data(), kFrames, 0U, pcm.data()));
    verifySteps(kFrames);
    assert(std::abs(previous - LateStemMixer::kLimiterCeiling) < 1.e-6f);

    free.select(1U, 1U, click);
    std::array<OutputTimelineFrameTag, kFrames> tags{};
    // Reverse the transition while its headroom ramp and click are still active.
    constexpr std::size_t shortRun = 60U;
    assert(late.mix(hot.data(), shortRun, 0U, pcm.data(), &free, tags.data()));
    assert(tags[0].metronomeClickOnset);
    verifySteps(shortRun);
    assert(previous > .9f && previous < LateStemMixer::kLimiterCeiling);
    click.gain = 0.f;
    free.select(1U, 1U, click);
    assert(late.mix(hot.data(), kFrames, 0U, pcm.data(), &free));
    for (std::size_t frame = 0U; frame < kFrames; ++frame) {
        assert(pcm[2U * frame] == -pcm[2U * frame + 1U]);
    }
    verifySteps(kFrames);
    assert(std::abs(previous - LateStemMixer::kLimiterCeiling) < 1.e-6f);

    late.reset();
    assert(late.applyControl(owned, 0U));
    assert(late.mix(hot.data(), 1U, 0U, pcm.data(), nullptr, nullptr, true));
    assert(std::abs(pcm[0] - .9f) < 1.e-6f);
}

void currentEnvelopeCanReverseAndResetsOnOwnershipDiscontinuity() {
    StemwiseMixer mixer(configuration()); Music music{};Payload payload{};
    render(mixer,music,payload,0,0,kFrames);
    mixer.setPostDspLoopFadeOut(512);
    render(mixer,music,payload,kFrames,kFrames,2*kFrames);
    const auto tail=payload[(kFrames-1)*kStemwiseMultibusStride+kStemwiseMultibusEnvelopeChannel];
    assert(tail>0.f && tail<1.f);
    mixer.continuePostDspAfterLoopPolicyChange(256);
    render(mixer,music,payload,2*kFrames,2*kFrames,3*kFrames);
    assert(payload[kStemwiseMultibusEnvelopeChannel]>tail-.005f);
    assert(payload[(kFrames-1)*kStemwiseMultibusStride+kStemwiseMultibusEnvelopeChannel]>.99f);
    mixer.completePostDspLoopWrap(1,1,256);
    render(mixer,music,payload,3*kFrames,0,kFrames);
    assert(payload[kStemwiseMultibusEnvelopeChannel]<.01f);
    assert(payload[(kFrames-1)*kStemwiseMultibusStride+kStemwiseMultibusEnvelopeChannel]>.99f);
    const std::int64_t beats[]{0,100};const std::uint8_t accents[]{1,0};
    assert(mixer.setBeatGrid(beats,accents,2));
    render(mixer,music,payload,4*kFrames,kFrames,2*kFrames,2);
    assert(mixer.diagnostics().beatGridClears==1);
}
void admittedEndpointUsesExactCurrentMuteSoloTargets() {
    StemwiseMixer mixer(configuration());MixerControlSnapshot controls{};
    constexpr std::size_t lastLane = kStemLaneCount - 1U;
    controls.sourceMode=MixerSourceMode::Stems;controls.stemLaneCount=kStemLaneCount;
    controls.stems[lastLane]={1.4f,false,true}; controls.stems[0]={2.f,false,false};
    assert(mixer.applyControls(controls));
    const auto target=mixer.lateControlEndpoint();
    for(std::size_t i=0;i<kStemLaneCount;++i)assert(target.effectiveStemGains[i]==(i==lastLane?1.4f:0.f));
    controls.revision++;controls.stems[lastLane].muted=true;
    assert(mixer.applyControls(controls));
    for(float gain:mixer.lateControlEndpoint().effectiveStemGains)assert(gain==0.f);
}

void everySubsetAndSoloMapsThroughRealControlsIntoNineLanePcm() {
    using namespace merger_known_answer;
    StemwiseMixer mapping(configuration());
    LateStemMixer late;
    MixerControlSnapshot controls{};
    controls.sourceMode = MixerSourceMode::Stems;
    controls.mixHeadroom = 1.0F;
    controls.sourceTransitionFrames = controls.laneRampFrames = controls.masterRampFrames = 9U;
    Payload payload{};
    std::array<float, kFrames * 2U> output{};
    for (std::size_t frame = 0U; frame < kFrames; ++frame)
        payloadFrame(payload.data() + frame * kStemwiseMultibusStride, frame);
    auto check = [&](const QuarterGains &expectedGains) {
        ++controls.revision;
        assert(mapping.applyControls(controls));
        const auto endpoint = mapping.lateControlEndpoint();
        LateStemMixControlSnapshot callback{};
        callback.publicationSequence = controls.revision;
        callback.generation = 1U; callback.selectionToken = 2U;
        callback.canonicalControlRevision = controls.revision;
        callback.sourceIntentRevision = callback.stemIntentRevision = 1U;
        callback.sourceMode = endpoint.sourceMode == MixerSourceMode::Stems
            ? LateStemSourceMode::Stems : LateStemSourceMode::Original;
        callback.effectiveStemGains = endpoint.effectiveStemGains;
        callback.musicGain = endpoint.musicGain;
        callback.mixHeadroom = endpoint.mixHeadroom;
        callback.sourceRampFrames = endpoint.sourceRampFrames;
        callback.laneRampFrames = endpoint.laneRampFrames;
        callback.masterRampFrames = endpoint.masterRampFrames;
        for (std::size_t lane = 0U; lane < kLanes; ++lane)
            assert(callback.effectiveStemGains[lane] == static_cast<float>(expectedGains[lane]) / 4.0F);
        assert(late.applyControl(callback));
        assert(late.mix(payload.data(), kFrames, kStemwiseAllStemBusesReadyMask, output.data()));
        for (std::size_t frame = 9U; frame < kFrames; ++frame)
            for (std::size_t channel = 0U; channel < 2U; ++channel)
                assert(output[frame * 2U + channel] == expected(frame, channel, expectedGains));
        assert(late.diagnostics().safeOriginalFallbackFrames == 0U &&
            late.diagnostics().limiterActiveFrames == 0U);
    };
    for (std::uint32_t mask = 0U; mask < 512U; ++mask) {
        QuarterGains gains{};
        for (std::size_t lane = 0U; lane < kLanes; ++lane) {
            controls.stems[lane] = {1.0F, (mask & (1U << lane)) == 0U, false};
            gains[lane] = (mask & (1U << lane)) != 0U ? 4 : 0;
        }
        check(gains);
    }
    for (std::size_t solo = 0U; solo < kLanes; ++solo) {
        for (auto &lane : controls.stems) lane = {1.0F, false, false};
        controls.stems[solo].soloed = true;
        QuarterGains gains{}; gains[solo] = 4;
        check(gains);
        // A muted solo still excludes non-soloed lanes and is itself silent.
        controls.stems[solo].muted = true;
        gains[solo] = 0;
        check(gains);
    }
    for (auto &lane : controls.stems) lane = {1.0F, false, false};
    controls.stems[1] = {0.5F, false, true};
    controls.stems[8] = {1.5F, false, true};
    QuarterGains gains{}; gains[1] = 2; gains[8] = 6;
    check(gains);
    // One sequential stream retains neither solo nor mute intent after explicit clearing.
    gains = {1, 2, 3, 4, 5, 6, 7, 8, 0};
    for (std::size_t lane = 0U; lane < kLanes; ++lane)
        controls.stems[lane] = {static_cast<float>(gains[lane]) / 4.0F, false, false};
    check(gains);
    for (std::size_t lane = 0U; lane < kLanes; ++lane)
        for (const std::int32_t gain : {0, 2, 4, 6, 8}) {
            gains.fill(4); gains[lane] = gain;
            for (std::size_t index = 0U; index < kLanes; ++index)
                controls.stems[index] = {static_cast<float>(gains[index]) / 4.0F, false, false};
            check(gains);
        }
    std::puts("Merger mapping passed: 512/512 subsets, 9/9 solos, muted solos, multiple solos, "
              "45 gain endpoints and fractional sequence through production PCM.");
}
}
int main() {
    auto startupBytes = [](std::uint32_t maximum) {
        auto cfg = configuration();
        cfg.maximumBeatGridPoints = maximum;
        gAllocationBytes = 0;
        gTrackAllocations = true;
        StemwiseMixer mixer(cfg);
        gTrackAllocations = false;
        return gAllocationBytes.load();
    };
    const auto small = startupBytes(2U);
    assert(startupBytes(configuration().maximumBeatGridPoints) == small);
    exclusiveSourceEndLeavesTheBoundaryBeatForTheNextBlock();
    gridEditsKeepTheBeatBetweenAdjacentOutputSamples();
    exactInteriorSourceEdgesBelongToTheFollowingOutputFrame();
    longVerifiedAdjacentBeatsKeepTheirSubdivision();
    enablingFreeClickStartsAtTheFirstConsumedFrame();
    gridAttackAtLoopHeadIsAudibleWhileMusicFadesIn();
    linearGridBlocksKeepTheirTailAndSourceJumpsRetireIt();
    denseClicksPreserveOrdinaryMusicAndReserveSpaceInHotStereo();
    metronomeHeadroomFollowsOwnedControlsWithoutSteppingHotMusic();
    everySubsetAndSoloMapsThroughRealControlsIntoNineLanePcm();
    publishedStemsPreserveUnityAndFollowLateMuteAndSolo();
    currentMultibusPreservesMusicAndSeparatesClickAndEnvelope();
    identicalBeatGridPreservesLiveClickTail();
    gridGainChangesApplyToTheCurrentClickWithoutMovingTheNextBeat();
    freeGainChangesApplyToTheCurrentClickWithoutMovingTheNextBeat();
    freeSubdivisionEditReleasesTheCurrentVoiceBeforeTheNextAttack();
    denseFreeClockKeepsItsBarPhaseAcrossLiveMeterChanges();
    editingGridAccentAndSubdivisionPreservesTheCurrentClick();
    denseSongScheduleEditReleasesTheCurrentClickBeforeTheNextAttack();
    movingAFutureBeatOnlyShortensAnOverlappingClickTail();
    variableGridFindsTheNextSubdivisionAfterSeekAndControlChange();
    explicitGridAccentsAndSubdivisionDuplicateAndOverflowBounds();
    freeBpmUsesOutputClockAndMeterAndRetainsVoiceAcrossUnrelatedControls();
    freeTempoEditRetainsElapsedPhaseAfterABeat();
    freeTempoEditPreservesPhaseAtAnUnplayedRoundedBeat();
    freeSubdivisionEditDropsAnUnplayedAttackOutsideTheNewGrid();
    sparseGridSubdividesOnlySupportedIntervals();
    knownGapCannotAuthorizeASubdivisionInItsUnnumberedNeighbor();
    authoredBeatAdjacencyOwnsSubdivisionAtTempoChanges();
    denseClickVoicesFinishBeforeTheNextAttack();
    slowedGridEmitsEveryVerifiedBeatAndSubdivisionExactlyOnce();
    currentEnvelopeCanReverseAndResetsOnOwnershipDiscontinuity();
    admittedEndpointUsesExactCurrentMuteSoloTargets();
}
