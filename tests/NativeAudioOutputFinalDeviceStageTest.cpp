// Standalone portable test of the final guard, without Android/Oboe or a fake device.
#include "NativeAudioOutputFinalDeviceStage.h"
#include <array>
#include <cassert>
#include <limits>

int main() {
    using namespace stemwise::audio;
    NativeAudioOutputFinalDeviceStage stage;
    constexpr auto ceiling = NativeAudioOutputFinalDeviceStage::kDeviceCeiling;
    std::array<float, 8> pcm{0.25f, -0.5f, 1.5f, -1.5f,
        std::numeric_limits<float>::quiet_NaN(),
        std::numeric_limits<float>::infinity(), ceiling, -ceiling};
    stage.finalize(nullptr, 4);
    stage.finalize(pcm.data(), 4);
    assert((pcm == std::array<float, 8>{0.25f, -0.5f, ceiling, -ceiling, 0.f, 0.f, ceiling, -ceiling}));
    const auto d = stage.diagnostics();
    assert(d.processedFrames == 4 && d.nonFiniteSamplesScrubbed == 2 && d.safetyClamps == 2);
    OutputTransitionCoverage coverage;
    assert(coverage.record(3, 5));
    assert(coverage.overlaps(2, 2) && !coverage.overlaps(8, 2));
    const std::array<OutputOwnedFrameSpan, 2> spans{{{0, 3}, {6, 2}}};
    assert(transitionTouchesAnyOwnedSpan(coverage, spans.data(), spans.size()));
}
