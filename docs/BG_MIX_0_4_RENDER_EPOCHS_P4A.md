# #87 P4a — experimental SPSC render epochs

Base dev: 9b5958b8644702792c00b3bfddd411ba79a5b503 (P2).
Existing MixEngine publishes raw pointers backed by control-side shared
owners; retireTrack records renderEpoch + 1 and reclaimRetired releases
owners after the observed epoch reaches the threshold. Its render entry
increments renderEpoch. This experiment does not change or certify that
implementation; it uses explicit entry/exit acknowledgement.

## Contract

RenderWindowEpochs has a fixed number of slots, one serialized control
publisher and one serialized simulated render consumer. No concurrent
publishers, nested render callbacks or reentrant calls. The handoff must
outlive both participants; join render before teardown. The consumer keeps
only a borrowed const pointer within one beginEpoch/endEpoch pair.
The owner is a P2 immutable PcmWindow, and remains charged to P2's
per-cache budget while a slot owns it.

Each slot follows Free -> Published -> Retired -> Free. The control
thread owns the Free state and writes the shared owner before storing
Published with release. Render observes Published with acquire and
reads the immutable window. The slot stays Published throughout that
epoch: the publisher cannot overwrite or retire it. endEpoch stores
Retired with release after the last read. Only control reclaims after
an acquire load of Retired, resets the owner and reuses the slot. FIFO
producer/consumer indices are each confined to their thread and wrap
only across this state machine. No pointer survives endEpoch.
No owning shared_ptr operation occurs on render, no mutex, allocation,
I/O, decoding or spin/retry loop. Empty epochs return null. Full queue
returns Backpressure, rather than dropping or overwriting a live slot.
Reclamation is bounded by slot count.

Control sets source generation with release; publish rejects stale
owners and render checks generation with acquire. Old queued slots are
consumed as empty epochs, one per callback, and retired normally. An
already captured snapshot can finish when seek/cancellation changes
generation. This is not instantaneous revocation. Host must use distinct
generation tokens and coordinate generation changes with P2 bind.
requestStop prevents new publications; an in-flight callback may finish.
Only after external join/quiescence may control clear all slots or
destroy the handoff. The stop flag alone is not quiescence.

Constructor checks actual native atomic instances (unsigned slot state,
uint64_t generation and bool stop) with is_lock_free. The handoff refuses
to publish and returns empty epochs if any are not lock-free.
No claim about other platforms or hard real-time scheduling latency.

## Reproduce

Build Release desktop off, then run:
```sh
build/bin/bgmedia_tests audio.render_window_epoch
ctest --test-dir build --output-on-failure
```

Deterministic ownership test exercises retained old-generation snapshot,
queue overflow, seek invalidation, retirement/reclamation, stopped queue
and post-join release. Threaded test transfers 50,000 ordered windows
across three slots, varying positions, with 4 windows (2048 payload bytes)
as the P2 budget. Consumer compares every sample against full WAV decoding;
publisher enforces budget, both join, then cache unbind yields zero retained
bytes. The synthetic source is the existing deterministic PCM16 fixture.
Linux x86_64 GCC 14.2: all native atomic checks returned true. Both focused
tests and all 28 CTest groups passed. ASan+UBSan and TSan focused audio-only
runner also passed (no reported findings); these are simulations, not proof
of every possible interleaving or a real audio-device check.

Sanitizer command (replace address,undefined with thread for TSan):
```sh
g++ -std=c++20 -O1 -g -fsanitize=address,undefined -Iinclude -Itests \
 tests/test_main.cpp tests/test_prefix_wav.cpp src/audio/AudioData.cpp \
 src/audio/WavDecoder.cpp src/audio/experimental/{ByteSource,PrefixWavDecoder,PcmWindowCache}.cpp \
 -pthread -o /tmp/epoch-tests
/tmp/epoch-tests audio.render_window_epoch
```

## Remaining integration gates

No production MixEngine, AutoMix, DSP, JNI, network or BeyGram changes.
Need complete analysis/feature evidence, sample-rate/WSOLA window coverage,
seek cancellation semantics and a host-controlled joined output lifetime
before any opt-in production connection. Test real callback timing and
lock-free status on each target (including Windows/Android).
