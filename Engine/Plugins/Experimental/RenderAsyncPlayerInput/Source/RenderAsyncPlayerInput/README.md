---
name: 'RenderAsyncPlayerInput'
purpose: 'Shows Enhanced Input that no game tick has consumed yet, once per rendered frame, on a lock-free copy of the state the game published.'
status: 'experimental'
status_remark: 'plugin is EnabledByDefault=false, and RenderAsyncPlayerInput.Enable is 0 by default: then nothing is mirrored and nothing is registered with the input pump'
---

## Usage Notes

- **Strictly one-directional pipeline (GT -> RT):** Game Thread owns authoritative state and publishes lock-free triple-buffered snapshots. Render Thread evaluates pending input after the published cut onto a scratch copy and publishes lock-free presented snapshots. Nothing is ever sent from RT back to GT.
- **Idiomatic `UEnhancedInputComponent` subclass:** Use `URenderAsyncEnhancedInputComponent` (subclass of `UEnhancedInputComponent`), owned by either an `APlayerController` or a possessed `APawn`.
  - `LookState = RenderInput->CreatePredictedState<FLookState>();` creates a move-only `TPredictedInputStateHandle<FLookState>` (following StateStream's `TStateStreamHandle` idiom).
  - `auto Reader = LookState.CreateReader();` creates a copyable `TPredictedInputStateReader<FLookState>` safe to hand to render/consumer threads independently of the GT handle's lifetime.
  - `RenderInput->BindPredictedAction(IA_Look, ETriggerEvent::Triggered, EPredictedInputKind::Delta, LookState, &ApplyLook);` binds one stateless handler for both GT and RT with explicit `EPredictedInputKind::Delta` (per-event impulse) or `EPredictedInputKind::Rate` (continuous per-second rate).
  - `uint64 EventHandle = RenderInput->BindPredictedEvent(IA_Fire, ETriggerEvent::Started, FireEligibility, &SpawnPredictedMuzzleFlash);` binds a render-thread presentation-only one-shot event (fires at most once per input batch across RenderLoop subframes, gated by GT-published eligibility state; GT binds its own authoritative Fire logic independently). Unbind individually with `RemovePredictedEvent(EventHandle)`.
  - `RemoveBindingByHandle`, `ClearActionBindings`, `ClearPredictedBindings`, `OnUnregister()`, and `BeginDestroy()` keep GT and RT bindings in sync.
- **Compile-time Goal 2 enforcement:** Handlers must be stateless function pointers or non-capturing lambdas. Capturing `this` or binding a `UObject` member function is a compile error. `FPredictedInputParams` carries `Value`, `TriggerEvent`, explicit `DeltaTime`, `bIsDelta`, `bIsPredicted`, `EventCycles`, and `EventSequence` (with zero `UObject` references).
- **Pause and blocking.** The lane disconnects during world pause. Actions allowed while paused remain authoritative on GT. When a higher component blocks input, the next lane update excludes the blocked component until Enhanced Input evaluates it again.
- **Timing.** Use separate Delta and Rate actions sharing one handle. Rate handlers receive undilated evaluation seconds on GT and covered capture intervals on the presentation copy. Use Started for a press. A Triggered event binding reports the start of a triggered interval.
- **Reconciliation.** EventCycles is the device capture timestamp. EventSequence orders presentation batches across route rebuilds. Keep the last shown effect identity on the presentation side and match confirmed effects using the published original capture time and action. The presentation sequence is local to this process and is not a GT acknowledgement.
- **Contention.** ReadPresented makes one attempt. Keep the previous copy or fall back to authoritative presentation if it returns false. Group fields that must be read atomically in a single state struct.

## Threads

- **Game thread:** `CreatePredictedState`, `BindPredictedAction`, `BindPredictedEvent`, `RemovePredictedEvent`, `ClearPredictedBindings`, mirror updates, lock-free triple-buffer `Publish`.
- **Render / driver thread:** `RunFrame()` is completely non-blocking (`FScopeTryLock` on `FrameLock` + `TryEvaluate` on `EvaluationLock`). Handlers are stateless, so `Present()` requires neither `EvaluationLock` nor `FGCScopeTryGuard`. `TPredictedInputStateHandle::ReadPresented` and `TPredictedInputStateReader::ReadPresented` use lock-free per-slot CAS pinning (no spinning on either reader or writer).
