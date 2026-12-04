# BG Mix #87: matched playback-path A/B plan

This is a measurement protocol, not a result or an implementation. [P0](BG_MIX_0_4_STREAMING_P0.md) measures the full-track session; [P6b](BG_MIX_0_4_NATIVE_STREAM_CONTRACT_P6B.md) defines readiness and safety; [P6c](BG_MIX_0_4_WAV_MEASUREMENT_P6C.md) compares decoder calls. None defines a paired event/peak record that spans publication through output.

## First measurable pair

- Use the existing P6a synthetic 4-second mono PCM16 WAV generator. Freeze generator options, PCM range (first 4096 frames at 44.1 kHz), fixture SHA-256, source publication schedule, binary/repo SHA, build flags, machine and cache condition in the run manifest. Both arms use the **same** file bytes, requested native frame interval, clock and externally scheduled prefix updates.
- **A, full-track:** wait for final publication, then freshly decode once with the ordinary full WAV path and verify the requested prefix. **B, bounded:** use the P6a worker-side positional WAV/cache/coverage path to read and prove the same interval; an incomplete proof cannot advance the cursor. The full-decode oracle is prepared outside the timed interval, identical in both arms. Exclude its separate process from arm peak metrics, or clearly report its resident buffers as part of both arms.
- Use a single test harness and fresh process per arm, alternating AB/BA. Record PCM-window-cache, analysis/feature-cache and OS page-cache conditions separately; uncontrolled OS cache is not “cold”. Use at least 30 completed pairs per declared condition, retain raw rows and report P50 and nearest-rank P95 per arm and paired differences. Report attempts, timeouts, fallbacks and unavailable stages separately; never use zero to replace a missing event.
- Start with one staged local append trace. After functional parity, run separate traces for a paused/slow feed, far seek, and rapid Next/Next or reorder. Keep the queue script and request IDs matched. Do not mix fixtures, sources, global-analysis policies or latency distributions.

## Event row (one source generation / request / attempt)

All events are monotonic timestamps relative to the same request start. Record source/queue ID, generation, seek epoch, attempt, frame interval and the terminal result/reason. Host publication events apply to both arms, even if an arm ignores the prefix.

| Mark | Record only when |
| --- | --- |
| `prefix_ready`, `source_final` | Host publishes the declared prefix needed for the requested interval, or publishes final extent; record available source bytes at each mark. |
| `exact_pcm` | The requested sample interval is returned and validated against the independent full decode, with format and any lookaround recorded. A decoder-open event is not this mark. |
| `deck_ready` | The actual host/engine accepts playable PCM for the correct deck and generation with its render resources ready. Test coordinator readiness is a separate diagnostic, not this event. |
| `transition_ready` | Matching global analysis and identical plan are finalized, and both actual decks have proven required intervals plus DSP context. Log a plan fingerprint, gates and fallback reason. |
| `first_rendered_pcm`, `first_sound` | First valid output frame for the selected request at the audio callback, and first audible signal on a timestamped device loopback/capture respectively. Ignore fixture silence; specify signal marker/detection threshold. Offline and Null output never count as first sound. |

The initial pair can compare `prefix_ready`, `source_final` and `exact_pcm`. #104/#107 provide bounded sample copy and test-side readiness, #106/#108 headless callback quiescence, #102 offline MixEngine on fully assembled tracks, and #109 compact test-only slices with full analysis. None is a production bounded-deck/transition seam. Leave those host/device marks unavailable until equivalent routes can be instrumented; do not make B “ready” by changing the planner, pitch/tempo, DSP, lookaround or full-analysis requirement. When that seam exists, reuse one pinned outgoing/incoming pair, one plan and the same output rate/block schedule in both arms; report PCM tolerance and de-click/underrun/fallback checks before interpreting time differences.

## Bytes, memory and churn

- Record compressed bytes published, actual bytes returned to decoder callbacks, reads/reopens, and unique byte ranges where available. Keep disk/network transfer separate. On cancellation/fallback, report callback bytes and decoded frames for abandoned generations, deduplicated counts and retries, plus time from new request to first correct sample. A stale completion is counted as churn, never as readiness.
- Record peak **simultaneously live** PCM bytes from deduplicated allocation/lifetime events: active/candidate decks, decoder output, resample/scratch/lookaround, cached/borrowed and retired owners. Keep peak retained cache payload as a separate field. If only sampled capacity is available, label it as sampled and do not call it total. Measure each arm process peak RSS independently using the platform high-water mark with identical scope. Do not sum unrelated maxima or infer RSS from a cache budget.

## Existing fields, without backfilling the pair

| Existing evidence | Reusable fields and limits |
| --- | --- |
| [P0](BG_MIX_0_4_STREAMING_P0.md) full-track desktop baseline | First deck, both + plan, N+1, sampled prepared/retired PCM and process peak RSS; cold/warm refers to analysis/feature cache. No equivalent B or first sound. |
| [P6a](BG_MIX_0_4_STREAMING_MOCK_RENDER_P6A.md) / [P6c](BG_MIX_0_4_WAV_MEASUREMENT_P6C.md) | P6a prefix watermark and exact mock-window evidence; P6c decoder-call P50/P95 and input/output bytes on an already published local file. Different traces and endpoints, not pooled. |
| [P2](BG_MIX_0_4_PCM_WINDOWS_P2.md) / [P7d](BG_MIX_0_4_FLAC_RETRY_GATE_P7D.md) | P2 callback source bytes and retained PCM payload on a repeated-read trace; P7d FLAC callback bytes, reopens and first exact byte watermark per schedule. No streaming peak RSS or end-to-end latency. |

Report synthetic desktop, real desktop device and Android as separate experiments. No synthetic value represents an Android result.
