# Changelog

## 2.6.0

- Expand statically verified native vtable fast-paths across Skyrim `1.5.97.0`, `1.6.1170.0`, and `1.7.104.0` with 11 extra leaf classes (`BSLookAtModifier`, `BSLimbIKModifier`, `BSIStateManagerModifier`, `BSTimerModifier`, `BSEventEveryNEventsModifier`, `BSEventOnFalseToTrueModifier`, `BSInterpValueModifier`, `BSPassByTargetTriggerModifier`, `hkbReferencePoseGenerator`, `BGSGamebryoSequenceGenerator`, `BSRagdollContactListenerModifier`), direct single-child wrapper reads (`hkbModifierWrapper`, `hkbDelayedModifier`, `hkbEventDrivenModifier`, `BSiStateTaggingGenerator`), direct pointer-array reads (`hkbManualSelectorGenerator`, `hkbModifierList`), and direct flag-checked `hkbBlendingTransitionEffect` child skips.
- Expand offline HKX packfile analysis (`Cache/Offline`) to cover `hkbModifierGenerator` modifiers, `hkbModifierList`, `hkbBlenderGenerator`, `hkbPoseMatchingGenerator`, `hkbModifierWrapper`, `hkbDelayedModifier`, `hkbEventDrivenModifier`, `BSModifyOnceModifier`, `BSiStateTaggingGenerator`, `BSBoneSwitchGenerator`, `BSCyclicBlendTransitionGenerator`, `BSOffsetAnimationGenerator`, `BSSynchronizedClipGenerator`, state-machine `hkbBlendingTransitionEffect` / `hkbGeneratorTransitionEffect` transitions, and 52 verified leaf/modifier classes (`hkbSequence`, etc.); bump the `.off` cache header magic (`0x3242474fu`) so upgrades rebuild previously unsupported entries.
- Fix `GraphCacheStore::ResolvePreparedMismatch` cross-cache `differentShape` propagation between offline and standard prepared lookups, fix `Hooks` `replay == false` topology mismatch detection, pack legacy `.topo` edges cleanly, fast-path raw-vs-16-bit edge comparison, and share `AccessibleSpan` / `VerifyCachedNode` validation helpers.
- Improve HKX preloading and UI polish: reuse directory listings and source buffers, add `FILE_FLAG_SEQUENTIAL_SCAN`, skip missing `actors` / OAR lookups cleanly, fix `HkxDirectoryIndex` `notPlain` handling so non-directory/reparse entries do not block stale index pruning, add transparent `DirectoryIndex` lookups, and add double-buffered startup progress painting with `WM_DESTROY` timer cleanup and `IsDialogMessageW` keyboard navigation.
- Extend `BehaviorGraphPlan` and `BehaviorOfflineGraph` unit tests for newly supported HKX node types, `.off` cache format upgrade handling, cross-cache shape mismatch propagation, missing-OAR `_1stperson` preloading, and `notPlain` directory pruning.

## 2.5.5

- Update build baseline to CommonLibSSE-NG v19.0.0 (`SE` + `AE` Flatrim, `commonlib-shared` pinned at `def5f6c93db28d20307d8e55a62118fc1c4f0b6c`) and integrate portable `SKSEBuildStandard` (`Build.bat`, `skse-build.json`, `build-hooks/prebuild.ps1`) with deterministic privacy build flags.
- Extend statically verified vtable leaf/non-machine fast-paths (`BSTweenerModifier`, `hkbManualSelectorGenerator`, `hkbBlenderGenerator`, `hkbModifierList`, `hkbBehaviorReferenceGenerator`) across Skyrim `1.5.97.0`, `1.6.1170.0`, and `1.7.104.0`, fuse state-machine classification into a single traversal pass above 32,766 nodes, expand the instance fast-path cache to 16 entries (64 MiB shared cap), and harden atomic hook chaining and `VerifyCachedNode` reads.
- Fix `GraphCacheStore::FindPrepared` fallback priority (prefer verified payload/unique offline topology before ID-only fallback), prune deleted HKX roots on `ERROR_PATH_NOT_FOUND`, keep telemetry/cache singletons destruction-safe across shutdown, fix interactive progress dialog cursor loading and duration clamping, and optimize offline HKX packfile lookup with a flat open-addressed map and unrolled FNV-1a hashing.
- Extend unit tests (`BehaviorGraphPlan`, `BehaviorOfflineGraph`, `BehaviorSlimming`) for prepared plan selection order, missing directory index pruning, concurrent invalidations, and offline admission limits.

## 2.5.3

- Harden Havok graph and transition-map commits by verifying the native table header, complete writable bucket span, live native insert function fingerprint, and active/recycled node-ID invariants before publishing replacements or ID assignments.
- Improve cached instance replay and shared payload safety: guard child array pointers against buffer overlap and native reinitialization, retain shared transition invalidation tracking across aliases, and support multi-width ordinal encoding cleanly (`16-bit` / `24-bit`).
- Add bounded startup offline HKX topology precomputation (`Cache/Offline`) with stamped invalidation, NTFS directory index budgeting (`HKXIndex.bin`), combined `.graph` background caching, and live-verified `traversal=offline-topology` / `traversal=offline-verified` paths.
- Expand per-hook and HKX timing telemetry with lock-wait metrics, clipped leaf fast-paths on Skyrim 1.7.104.0, and ship default production INI (`bEnablePerformanceLogging = false`).
- Extend unit/benchmark coverage across malformed dense IDs, concurrent invalidations, offline admission budgets, and packed replay resumption; statically reverify hook sites and Havok transition insert spans for Skyrim `1.5.97.0`, `1.6.1170.0`, and `1.7.104.0`.

## 2.5.0

- Precompute topology and ID plans from supported loose behavior HKX files at startup, persist across restarts, and validate against live graphs before applying.
- Reuse valid dense ID plans when cached topologies rebuild and check additional startup candidates when records cannot be used.
- Prioritize character, first-person, and OAR assets during optional HKX file warming and avoid rewriting unchanged HKX directory indexes.
- Streamline compact topology traversal, reuse thread-local scratch buffers, and share identical immutable cached payloads.
- Invalidate shared-transition instances on native reinitialization, validate Havok transition map commits, add `bPrecomputeOfflineGraphs`, and separate offline cache metrics in performance logs.
