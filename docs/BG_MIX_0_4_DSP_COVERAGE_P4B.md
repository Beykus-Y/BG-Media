# #87 P4b — PCM coverage requirements

Base dev: 4bc092bcb3a467110c1167ea96a6048691d8e19b.
No unmerged P3b/P4a code is used.

## Observed call path

MixEngine::loadDeck uses control-side resampleTrack / PcmTrack::resampled
to normalize source sample rate. renderDeck loads the full immutable
PcmTrack and uses the per-deck ITimeStretchStream when available (WSOLA);
otherwise it calls the stateless ITimeStretchProcessor (linear).
Engine rate is clamped to .25–2; step multiplies rate by source/output
sample-rate ratio, normally one after normalization. WSOLA takes start
and end steps; linear uses the start step. The standalone stretchers
clamp ratio to .05–8. Reset occurs on deck load, seek and transition
entry. Seek converts seconds to normalized source frames. The engine
also maintains a seek declick tail and checks physical track end before
calling the stretcher. Transition cancellation has a separate envelope;
it is not a guarantee of immediate cessation of source reads.

All ranges below are half-open source-frame intervals, not bytes or
interleaved sample indices. PCM for a frame contains all channels.
Native decoder frames must first be mapped through sample-rate conversion.
PcmTrack currently derives global length from its contiguous vector,
so passing a short window as a track changes EOF and index semantics.

## Source-level bounds and consumer probes

PcmTrack::resampled uses output i -> floor(i / ratio) = base, where ratio
is target/source sample rate. With cutoff min(1, ratio)*.97,
H=ceil(24/cutoff), taps are [base-H+1, base+H+1), clipped to true source
extent. Output length is rounded full source length times ratio. At
48->24 kHz, H=50; output 500 needs [951,1051). Actual resampler output
matches when only that interval is preserved, but differs when only
frame 1000 is preserved. Cancellation checkpoint can throw before a
complete result is returned; the test interrupts table generation.
The current API still allocates full output and table.

Linear uses floor(position) and next frame on each output sample;
positions <0 or >= sourceFrames-1 return zero. A request of 8 frames at
1.5x from 100.25 needs [100,112); dropping frame 111 changes observed
output. True EOF produces zeros.

WSOLA uses W=even-rounded 42 ms, clamped 1024–4096, hop=W/2, and
search=max(64,W/10). At 48 kHz: W=2016, hop=1008, search=201.
On reset, overlap history/ring and reference choice are cleared.
Stereo chooseReference reads the first min(track frames, sampleRate)
frames (both channels), even on a distant seek. Mono bypasses that scan.
Each initial synthesis window reads [base,base+W), clipping on actual
EOF; first hop output alone does not expose second-half history.
Subsequent primed synthesis may read transient probe at base and base+hop
(up to 256 frames each), similarity candidates within +/-search (stride
4 plus zero), and the chosen full window. A conservative envelope for one
primed generation is [max(0,base-search), min(N,base+search+W)).
The exact candidate can depend on PCM and previous overlap; base derives
from fractional media position, queued output, ratio ramp and generation
history, not simply callback start. Ring drain can avoid any new reads.
Near real EOF the code zero-pads, drains accumulated overlap and eventually
returns zero; missing data before EOF must not be interpreted as padding.

Tests call the actual consumers on a deterministic 48 kHz two-tone
fixture with an intact global duration. The mask zeroes outside an
explicit range only as a diagnostic perturbation. Equal output for one
mask is evidence on that trace, not a proof of minimal read footprint
or permission to substitute zero in playback.

| Probe | Observed adequate range | Missing coverage |
|---|---|---|
| Mono WSOLA two 1008-frame hops at .75x | [6000,8973) | [6000,7008) matches first hop but second differs |
| Mono WSOLA at 1x | [6000,9225) | same |
| Mono WSOLA at 1.5x | [6000,9729) | same |
| Stereo opposite polarity seek 60000, 1.5x, two hops | [0,48000) plus [60000,64000) | local-only changes output |
| Mono queued ramp, 16 x 128 frames, .75→1.39 | [9000,16000) | [10000,10128) differs |

WSOLA reset after stable rendering matches a fresh stream at 80000.
Seek 32 frames before true EOF matches when preserving those last 32
frames, and the subsequent call beyond EOF emits zero in the tested
trace. This is the standalone stretcher behavior; MixEngine's EOF
fade, transition cancellation and seek tail are not simulated here.

## Reproduce and limits

Build Release desktop off, run `bgmedia_tests mix.dsp_window` and
`ctest --test-dir build --output-on-failure`. Tests are added in an
independent test_dsp_window_coverage.cpp entry adjacent to test_mix.cpp
in tests/CMakeLists.txt; P3b adds its separate entry near test_analysis.cpp.

No production DSP, MixEngine, AutoMix, JNI or window publication code
changed. The remaining integration gate is a source accessor or other
verified way to preserve global frame coordinates and EOF while
providing every actual required sample, with explicit readiness for
stereo reference scan, resampler filter support, WSOLA state and ratio
ramp. Public API does not expose the internal search winner/ring state
or per-read tracing; exact minimal per-callback coverage for arbitrary
inputs is not established. No device, Android or production transition
equivalence is claimed.
