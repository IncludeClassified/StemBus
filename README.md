# StemBus

[![Build and tests](https://github.com/IncludeClassified/StemBus/actions/workflows/ci.yml/badge.svg)](https://github.com/IncludeClassified/StemBus/actions/workflows/ci.yml)

**Build responsive stem players without rebuilding a real-time mixing engine.**

For practice tools, accessibility mixers and interactive audio applications, separate control of aligned vocals, accompaniment and stems is useful only when transitions are predictable. StemBus supplies the portable PCM mixing layer with owned control snapshots, gain ramps, tagged ring-buffer primitives and safe Original fallback. The supplied compiler-host checks cover all 512 stem subsets, 45 gain endpoints and 167 exact arithmetic cases with zero observed mismatches.

The existing CMake package and C++ symbols are kept unchanged to preserve the tested integration API.

A C++20 static library for consuming already-aligned stereo PCM buses, not a music player or file decoder. Extracted from StemWise's actual native render and callback mixer, with no third-party runtime library required. Up to nine stem buses (eight named target parts plus a remaining bus) and one Original stereo bus share a timeline. The caller owns decoding, synchronized resampling, source selection, and lifecycle.

## What is here

- **Render worker** (`StemwiseMixer`): copy aligned music buses, validate and apply monotonic control revisions, produce a padded render payload including song-grid clicks, click-free boundary envelopes, and beat-onset markers.
- **Output consumer** (`LateStemMixer`): apply exact-owner control snapshots with bounded source/lane/master ramps; combine independently controlled stems or Original; fall back to Original instead of partial Stems on missing required buses; process limiter and click headroom. Free BPM follows the final output clock; use the explicit `FreeMetronomeClock` path when needed.
- **Optional thread boundary**: `LateStemMixControlMailbox`, `SpscTaggedMultibusRingBuffer`, and `NativeAudioOutputMultibusCallbackStage` bridge one producer and consumer using tagged runs. The callback stage checks per-owner control and source mappings rather than letting arbitrary UI fields change already queued PCM.
- **Final PCM guard**: `NativeAudioOutputFinalDeviceStage` zeroes non-finite samples and enforces the explicit device ceiling; it is not a sound-card driver or a second musical limiter.

Tempo/pitch transformation and leakage estimation are intentionally **not in this library**. The portable playback processing contract accepts music buses from an external DSP stage. Use an identity pass at unity speed, as in the demonstration; an external time/pitch implementation must supply the exact source-timeline mapping and preserve every music channel. The grid click, envelope and onset marker belong to the post-DSP payload, not to the DSP music inputs.

## Build and run

Requires a C++20 implementation; CMake 3.20+ or GNU Make with a compatible compiler. Tests use IEEE 32-bit floats and round-to-nearest for the arithmetic oracle. A platform must satisfy the atomic requirements in the shipped headers for the queue/mailbox path.

```sh
cmake -S . -B build-cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build-cmake --parallel
ctest --test-dir build-cmake --output-on-failure
build-cmake/stemwise_mixer_demo build-cmake/demo-output
```

The independently usable Make path (verified with GCC 14.2 on Linux):

```sh
make -j2 check
make demo
```

The synthetic demo writes two one-second 48 kHz stereo PCM WAV files and a JSON containing measured RMS values. It generates original oscillators; no musical recording, copyrighted melody or downloaded audio is needed. Build products and demo outputs are untracked. The bundled `tests/merger-oracle.h` fixture is generated from exact rational arithmetic; to regenerate it, use `python3 -B tests/oracle/merger_math.py --cpp-header tests/merger-oracle.h`. Python is optional for the ordinary build.

### Use as a library

The CMake target is `StemWise::Mixer` (include the source tree with `add_subdirectory`). The static archive has no Android runtime dependency. Related projects are [SungAlign](https://github.com/IncludeClassified/SungAlign) for the PC alignment engine, and [StemWise-DSP](https://github.com/IncludeClassified/ElasticAudioDSP) for the separate native DSP extraction. To install and use an installed package:

```sh
cmake --install build-cmake --prefix /path/to/stemwise-mixer
cmake -S examples/installed-consumer -B build-consumer -DCMAKE_PREFIX_PATH=/path/to/stemwise-mixer
cmake --build build-consumer
ctest --test-dir build-consumer --output-on-failure
```

```cmake
find_package(StemWiseMixer CONFIG REQUIRED)
target_link_libraries(my_application PRIVATE StemWise::Mixer)
```

The complete, buildable [demo](examples/native_mixer_demo.cpp) illustrates constructing both mixers, applying controls, generating aligned input, and rendering each block. The key unity-tempo processing sequence (with caller-allocated buffers and matching nonzero owner IDs) is:

```cpp
#include "StemwiseMixer.h"
#include "LateStemMixer.h"

// See native_mixer_demo.cpp for admitted controls, allocation and ownership setup.
worker.renderPreDspMultibus(input, musicBuses.data(), capacityFrames);
// Identity DSP: musicBuses contain kStemwiseMusicChannelCount floats per frame.
stemwise::audio::PostDspMultibusRenderBlock post{
    musicBuses.data(), frameCount, clockStart,
    {sourceStart, sourceEndExclusive}, selectionToken, generation
};
worker.renderPostDspMultibus(post, payload.data(), capacityFrames);
callbackMixer.mix(payload.data(), frameCount, validStemMask, stereo.data());
```

Check each returned status before using a result. `musicBuses` has room for `capacityFrames * kStemwiseMusicChannelCount` floats, `payload` for `capacityFrames * kStemwiseMultibusStride`, and `stereo` for `frameCount * 2`. Each input bus is stereo interleaved. The channel indices and fixed stride are defined by [StemwiseMultibus.h](include/StemwiseMultibus.h); use these constants instead of hardcoded offsets. Allocate distinct, non-overlapping buffers unless a specific API documents otherwise.

The render worker is thread-confined. Submit increasing control revisions between render calls; construct immutable beat-grid handles outside the render callback. The first valid late endpoint for a new nonzero generation and selection token initializes its owner, then later endpoints ramp. Transfer the actual sanitized `lateControlEndpoint()` fields into a valid `LateStemMixControlSnapshot` with monotonic publication/source/stem revisions and the declared required stem mask. Read diagnostics only from the owning thread or through a synchronized host handoff.

For a complete multi-threaded consumer, use the mailbox and ring's one-producer/one-consumer API and explicit stopped-role resets. Tag each published PCM run with the exact owner and readiness mask; provide caller-owned output/tag capacity; consume the `readAndMix` receipt before advancing host transport. The synthetic callback-stage tests are concrete examples. The ring may allocate on the **producer** as immutable run capacity grows, not in the consumer's read/mix. Android-specific trace profiling is excluded; do not enable the Android-only trace macro in a standalone host build. Do not call the render worker or perform IO in the audio callback.

## Verification and limits

Current local evidence (Linux x86-64, GCC 14.2.0, C++20, optimized build, 31 December 2026): six test executables and the demo passed through GNU Make and a clean CMake 3.31.6 Release build (7/7 CTest). CMake installation and an independent copied consumer using the installed archive and headers passed (1/1 CTest). The Python oracle generator independently passed 7/7 checks and regenerated its header byte-for-byte. The assertions cover:

- All 512 mute/subset combinations of nine stem lanes, nine solos, multiple/muted solo states, 45 gain endpoints, and fractional control sequences.
- 167 independently generated exact dyadic mix cases: zero bit mismatches against one consistent separate-rounding profile. These cases are not an audibility or whole-engine accuracy benchmark.
- A synthetic 240-frame ramp in a prefilled 2,304-frame queue: onset at sample 1, 95% at sample 228, endpoint at sample 239, with no tracked allocations on the measured path.
- Owned Original fallback, metronome and declick behavior, concurrent mailbox publication tests (200,000 publications), tagged-ring metadata/lease invariants, callback consumption with a held publisher, and the standalone final guard.
- Generated one-second PCM: Original RMS 0.11134092, adjusted Stems RMS 0.08953324, difference RMS 0.05126753, at 48,000 stereo frames.

These are Linux host checks of the C++ library, not Android/Xbox qualification, device latency or scheduler guarantees, a hard-real-time proof, hearing tests, a FLAC/WavPack decoder, a stem separation model, a streaming service, or evidence for every compiler/CPU. The Linux CMake and installed-consumer paths were actually executed. The predecessor revision also passed hosted GitHub Actions; the live workflow reports the current result. The tests do not qualify an external DSP or device integration.

## License and provenance

This standalone first-party extraction is distributed under MIT, retaining the IncludeClassified copyright from the source project; see [LICENSE](LICENSE). This license applies only to the code included in this extraction; it does not license a private source repository or omitted code or data. The library source has no vendored DSP, decoding library, trained model, or media data. [SOURCE-MANIFEST.json](SOURCE-MANIFEST.json) lists the exact source blobs, original paths, baseline comparison, and extraction changes. The main two mixer implementations are unchanged source, and the other portable callback components are preserved. The only source-level adaptations are two matched interface include guards and extraction of four exact generated beat-grid flags instead of bundling the entire Android packet schema. Current test fixtures are adapted narrowly to omit external leakage estimator and Android-specific wire/history checks. The final-stage test and build metadata are standalone additions.

## Using both native libraries

The mixer and DSP can be linked into one C++20 consumer. A local clean CMake 3.31.6 test against both installed packages passed in both public-header include orders. See the [combined consumer](https://github.com/IncludeClassified/ElasticAudioDSP/tree/main/tests/combined-consumer) for the commands; this tests coexistence, not audio-device scheduling.

For a working audio pipeline rather than header coexistence alone, [run the chained synthetic PCM integration](https://github.com/IncludeClassified/ElasticAudioDSP/tree/ddf78f5fb8544250e613088cb1b93abdad832c74/examples/chained-consumer). It builds against both v0.1.0 installations and verifies 16,384 output frames, exact authored beat onset mapping and 8,192 safe Original fallback frames in an offline Linux fixture.
