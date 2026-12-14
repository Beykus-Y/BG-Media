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
   command generation through a fixed-size control-to-render slot. A
   positive-frame callback must own the readiness→claimed transition
   before it changes transport, then publish a terminal receipt associated
   with that track and rendered epoch. Control-side cancellation,
   invalidation and expiry may win **only before that same claim**.
   Do not grab a new lock, allocate, use user media, or add a thread in
   the realtime callback. Existing retirement ownership remains intact.
3. A control tick can retire an unclaimed timed-out request even while
   paused or without any callback. If a positive callback is already
   in flight when the deadline arrives, the host may report
   `Unconfirmed` and stop queuing further work, but may not report
   `Cancelled`/`Expired` or start a second player. The already-claimed
   command needs a terminal result, or the established output-teardown
   path must finish before handoff. Any promise that a late callback
   cannot claim a deadline-expired request after control also stalls
   requires an RT-suitable monotonic deadline check or a narrower
   documented service contract; the present code provides neither.
4. Before publication bind the command to the owning session and queue
   generation. A newer seek, removal/queue mutation, stop or replacement
   cancels unclaimed work. Serialize these against claim so stale commands
   cannot reappear. A pause updates user intent independently of the
   temporary old-deck stop. Retire/clear safely only after the correlated
   receipt. Leave normal AutoMix and legacy DJ-client semantics alone.

## First required native regression

Build against real MixSession and synthetic positive/negative PCM with A
playing, B prepared, and C pending. After first acceptance, hold positive
render, issue a zero-frame callback, and assert **no typed Applied**.
After one real matching B render, assert deterministic `Applied` only
for that command and that target, then `TargetNotReady(C)` on the next
request. Remove C and verify stale-revision rejection followed by
`NoSuccessor` on the current revision. Reject duplicate IDs and stale
sessions; a stale receipt cannot cancel or complete a new request.

Repeat with paused intent, deliberately hold all callbacks until the
control deadline, and show that expiry wins before claim. A resumed render
must not begin B. Exercise the inverse ordering (claim wins; expiry cannot
be reported), and stop/retarget during the wait. Use a deterministic clock
or expired input, not sleeps or wall-clock latency assertions. Add
synthetic Android controller/renderer end-to-end checks only after this
native contract is established.
