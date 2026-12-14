# Native manual Next: a receipt requires a render ownership boundary

Design review only for [BeyGram #1801](https://github.com/Beykus-Y/BeyGram/issues/1801).
No transport, ABI, JNI, Android, or pinned-commit change is proposed in this
document-only draft. Source baseline: BG-Media `08f87c80de0e2bd8bbe0ad7b13456379c2331085`.

## Why a MixSession-only wrapper is insufficient

* [`MixSession::manualNext()`](https://github.com/Beykus-Y/BG-Media/blob/08f87c80de0e2bd8bbe0ad7b13456379c2331085/src/mix/MixSession.cpp#L1033-L1070)
  can identify a native successor yet returns only a status. Adding its ID
  would distinguish `TargetNotReady(C)` from `NoSuccessor`, but would not say
  whether a previously accepted switch actually applied or can still apply.
* [`applyManualRequest`](https://github.com/Beykus-Y/BG-Media/blob/08f87c80de0e2bd8bbe0ad7b13456379c2331085/src/mix/MixSession.cpp#L1091-L1170)
  issues separate seek, play, master and pause stores. It marks the outgoing
  item Played and discards the manual request before receiving a renderer
  acknowledgment. Its current error/timeout handling runs **before** those
  stores; it cannot roll back that entire sequence afterward.
* [`render`](https://github.com/Beykus-Y/BG-Media/blob/08f87c80de0e2bd8bbe0ad7b13456379c2331085/src/mix/MixEngine.cpp#L793-L805) advances the existing
  retirement epoch even on a zero-frame callback. That callback publishes
  the selected master but exits before the seek/play logic. Thus a new
  master plus a newer retirement epoch is not a command acknowledgment.
  [`seekApplied`](https://github.com/Beykus-Y/BG-Media/blob/08f87c80de0e2bd8bbe0ad7b13456379c2331085/src/mix/MixEngine.cpp#L1612-L1632) helps reject
  premature observations, but neither cancels the already published play
  request nor identifies the owner of a terminal failure.

A false `Applied` can advance the queued Next too early; a false `Expired`
can allow Exo to start while a formerly stopped native stream later resumes
with the accepted target. Do not infer a terminal result from a snapshot or
an Android wall-clock timeout. Leave the legacy transport unchanged until
the typed path has an unambiguous owner.

## Smallest separate implementation slice

Sketch, not shipped API:

```cpp
struct ManualNextRequest {
    uint64_t commandId;        // stable across retry; one scope per MixSession
    uint64_t queueRevision;    // native membership/order revision, not readiness
    uint64_t anchorQueueId;    // exact acknowledged source occurrence
    uint32_t ttlMs;            // validated positive bounded native interval
};
enum class ManualNextDecision {
    Accepted, TargetNotReady, NoSuccessor, StaleScope, InFlight, Rejected
};
struct ManualNextReceipt {
    ManualNextDecision decision;
    uint64_t commandId, queueRevision, targetQueueId;
};
enum class ManualNextTerminal { Applied, Cancelled, Expired, Failed };
struct ManualNextAck {
    ManualNextTerminal terminal;
    uint64_t commandId, queueRevision, targetQueueId, renderEpoch;
};
```

1. Opt in to one typed command slot per native session. Determine the
   exact successor against the passed revision and anchor before staging;
   readiness is not a queue-revision change. `TargetNotReady` carries
   the real ID and never stages anything. `NoSuccessor` has no ID.
   Explicit acknowledgment consumption releases the slot; duplicate
   submissions must not stage twice. Keep JNI `Busy` as distinct host
   admission outside this native API.
2. Prepare only an inactive target on the control thread. Transfer one
   command generation through a fixed-size control-to-render slot.
   Only a positive-frame callback can reserve `Pending → Claimed` by
   compare-and-swap (CAS) on the exact ticket. A successful, on-time
   claim linearizes at that CAS. The renderer must verify the ticket's
   native monotonic deadline at the claim boundary, even if the control
   thread has stalled. For example, a reservation followed by a validated
   deadline observation **before any transport effect** can reject a
   reservation whose timing cannot be proven. A pre-CAS time read alone
   is insufficient: preemption between the read and CAS could allow a
   late claim. An expired reservation has no transport effects; the
   renderer publishes its `Expired` terminal. Validation must use an
   existing supported monotonic source with a demonstrated realtime
   guarantee on every enabled target. No ad hoc time syscall, new lock,
   allocation, or extra thread in the callback. Until such a source and
   boundary are validated, the typed implementation remains blocked.
3. Control-side cancel, scope invalidation, or expiry can win only by a
   `Pending → terminal` CAS on the same ticket **before** the renderer's
   reservation; no reclaim or late render may apply a winning cancellation.
   A control tick can expire unclaimed work without callbacks. Once the
   renderer owns the slot, control cannot synthesize a `Cancelled` or
   `Expired` acknowledgment. A host timeout can report `Unconfirmed`,
   but neither timeout nor a post-claim `Failed` permits starting a
   second player until output is proven stopped or a certified safe
   terminal state proves that the old renderer cannot produce later
   output for that command. Local play/pause flags are not that proof.
   Existing retirement ownership remains intact.
4. Before publication bind the command to the owning session and queue
   generation. A newer seek, removal/queue mutation, stop or replacement
   cancels unclaimed work. Serialize these against claim so stale commands
   cannot reappear. A pause updates user intent independently of the
   temporary old-deck stop. Retire/clear safely only after the correlated
   receipt. Leave normal AutoMix and legacy DJ-client semantics alone.

## First required native regression

Use real MixSession with sign-distinct synthetic A/B PCM. Keep B
prepared and C pending. Drive these cases with deterministic control and
render steps and a test monotonic clock, never sleeps or timing guesses:

- Accept A → B and withhold a matching positive render. A zero-frame
  callback, a positive frame for the outgoing A or an older ticket, and
  a stale session/generation acknowledgment must all leave B unconfirmed.
  A positive frame alone is not sufficient. `Applied` requires the
  renderer to confirm the exact ticket, queue generation, B's published
  master identity, and consumption of the matching position reset.
  While paused, demonstrate B reset to position zero and emits silence;
  this is a transport acknowledgment, not audible-output proof. Playing
  tests can assert B's distinctive PCM in the output buffer, not device
  playback or latency.
- Issue the next request after the matched B acknowledgment. Verify
  `TargetNotReady(C)` carries C and stages nothing. Remove C and verify
  stale-revision refusal, then `NoSuccessor` on the current revision.
  Retry/duplicate identifiers may not create a new switch or complete a
  different command.
- Stall control **and** withhold render until the deadline passes. Resume
  with a positive callback while control remains stalled: the renderer
  must reject the expired ticket and never produce B from it. Separately
  delay arbitration after a pre-deadline time read until after the
  deadline; the stale read must not allow transport effects. Also prove
  that control can expire an unclaimed command with no callback at all.
- Test both CAS orders explicitly: cancel/retarget/stop wins first and no
  later B application occurs; renderer reserves first and control cannot
  report cancellation or enable fallback. For the latter also drive
  timeout and post-claim failure, demonstrating that fallback is refused
  until verified stop or certified safe terminal state.

A controller/JNI follow-up must exercise the same authority and single
output-owner contract; none of these typed paths exists yet.
