---
name: 'PhysicsAsyncInput'
purpose: 'Evaluates Enhanced Input on the physics thread at the start of each sim step.'
status: 'experimental'
status_remark: 'plugin is EnabledByDefault=false; dormant until gameplay registers a player and pushes a component'
---

## Usage Notes

- `UPhysicsPlayerInputListenerSubsystem` is the only supported entry point. Use this to push and pop UInputComponent's for processing on the physics thread. You should not not add an input component to both the player controller and the physics thread subsystem.
- The subsystem is the physics lane of `UEnhancedInputAsyncListener` (Enhanced Input), which owns the per-player mirrors, pump consumers, injection sync and game-thread fallback. The subsystem decides when the physics route is on and evaluates the listener before each sim step.
- Two runtime switches govern routing: the physics route only carries events while the input thread is running (`input.UseInputThread`), and `PhysicsAsyncInput.Enable` (default on, runtime-togglable) selects between physics-thread evaluation and the game-thread fallback.
- Handlers fire mid-sim-step: results must go to physics-owned state, not game-thread systems. For Chaos modular vehicles the sanctioned merge point is `FModularVehicleSimulation::PreInputRecordCallback` - merging any later (e.g. presimulate) bypasses input recording and breaks resim and networked-input parity.
- For now, raw touch-driven gameplay must keep a game-thread input path: the consumers drop touch/motion/gesture and absolute mouse-move payloads by design. Touch widgets that press simulated keys (`FInputKeyEventArgs::IsSimulatedInput`) or use continuous injection on the registered subsystem do reach the physics thread.
- Simulated key events bypass the pump, so while the physics route is on the subsystem has the source player input hand them to the mirror (`IEnhancedPlayerInputAsyncMirror::HandleSourceSimulatedKeyEvent`, `PhysicsAsyncInput.ForwardSimulatedKeys`). A release forwards only after its key's simulated press did, which keeps the releases `UPlayerInput` synthesizes when flushing from releasing device-held keys in the mirror.
- The consumers register with the pump as `EInputConsumerRouting::DirectToGameplay`: they read the pump ahead of the game-thread routing, so nothing on that routing gates them. In builds with the developer console, the pump flushes them and sends them no input events while the console is open.

## Testing

- No in-tree automation tests. `StartContinuousInputInjectionForAction` is the intended test seam: it applies a value through the action's real modifiers/triggers on every sim step, deterministically, without a device.
- Changes to routing or evaluation must be validated on both routes (`PhysicsAsyncInput.Enable` on and off) and under resims - resimulated steps must replay their recorded inputs, never re-drain the pump.

## Dependencies

- `Chaos`/`PhysicsCore` are deliberately private: nothing in `Public/` names a Chaos type, so consumers do not inherit a physics dependency. Solver coupling (the sim callback) stays in `Private/`.
- The mirror depends on `UEnhancedPlayerInput`'s control-mapping rebuild being callable without an owning input subsystem. Treat EnhancedInput rebuild-path changes as a review trigger for this module.

## Adding new code

- Will the physics thread read it? Mutate it only under `FEnhancedInputAsyncListenerThreadState::EvaluationLock`, and remember to keep every UObject the evaluation can reach GC-rooted via a UPROPERTY on the listener (the lifetime contract is on the thread state struct).
- Forwarding a new device payload class? It needs an `On*` override in `FEnhancedInputAsyncListenerConsumer` (Enhanced Input) plus a platform-user routing decision consistent with `SetUserFilter` (release edges always forward), or splitscreen double-delivers events.
- Physics-lane-specific Enhanced Input behavior? Override the evaluation virtuals on `UPhysicsAsyncPlayerInput`; do not special-case the engine base class.
- Does it name a Chaos type? Then it belongs in `Private/`, per the dependency policy above.

## Performance Expectations

- The drain and evaluation run in the ProcessInputs phase of every sim step, ahead of vehicle simulation. No allocations, no per-event logging, and no locks beyond `EvaluationLock` on that path; per-mirror logging is fine because mirrors are rare.

## See also

- `Engine/Plugins/EnhancedInput` - owns the authoritative input state this module mirrors.
- `Engine/Source/Runtime/ApplicationCore/Public/GenericPlatform/AsyncInputConsumer.h` - the multi-threaded input pump the consumers register with.
- `Engine/Plugins/Experimental/ChaosModularVehicle` - `PreInputRecordCallback`, the merge point for physics-thread vehicle input.
