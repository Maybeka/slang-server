# Configured syntax prefix cache

This experiment is off by default. It reuses authenticated syntax from preceding
roots in a configured single compilation unit, reducing repeated parsing after a
structural edit. It does not freeze those mutable roots or reuse their semantics.

Enable `experimentalSyntaxPrefixCache` and `experimentalCooperativeAnalysis`
for configured single compilation units. An ordinary unit can capture a boundary
during its first structural edit without a frozen scope. If local method queries
already record macro history and the syntax budget is unlimited, the initial
parse can record the boundaries for the first structural edit. With
`experimentalScopeSemanticCache`, the server can extend an ordered fixed scope
prefix or capture a syntax prefix during the required parse for an isolated fixed
declaration view. Named package and module freezing can also retain a startup
boundary for its own native fallback when the retention budgets are unlimited. See
[frozen source selection](frozen-sources.md#selection-and-preprocessing-boundaries)
for the input rules.

For a single configured unit that starts with the bundled UVM archive, enable
`experimentalUvmPrefixCache` alongside these options. The first edit can capture
the original preprocessing state before the earliest affected root, including
changes to included files. Later edits can replay just the suffix even when an
active macro override disables the optional UVM prefix. The server checks the
source and configuration inputs both before replay and before publication.
Source line remapping in the candidate prefix keeps the ordinary parse path.

Once enabled, this cache has no size limit by default. Set
`syntaxPrefixCacheMaxMiB` to limit the estimated retained CST owner beyond the
already charged fixed prefix. One pending or reusable owner is retained. Zero
disables retention and oversized entries are abandoned. An explicit
`syntaxPrefixCacheUnlimited: true` overrides the numeric limit, including zero.
An explicit `false` with no numeric limit selects 256 MiB. All modes require
the experiment and the same safety checks for the checkpoint and current inputs.
This is a separate budget from `frozenSources.maxMiB` (fixed semantic and body
owners) and `sourceHistoryMaxMiB` (source storage). These are cache budgets, not a
process RSS limit.

The required parse can capture a root boundary on the first structural edit.
A sealed startup record can supply that boundary earlier. An open root can stay
inside the scoped prefix when its current editor buffer shares the original
parse's live source storage. Changed roots and included files still limit reuse
to earlier roots.
When the bundled UVM archive is the fixed first root, a package-only scope can
retain boundaries from the initial project parse beyond that archive.
A later replay authenticates the recorded input bytes, aliases, failed include
lookups and editor overlays before preparing or using the view. A prefix
captured independently of an ordered fixed scope prefix also checks the
source-loader selection and configuration inputs. Earlier edits invalidate the
view. Configuration reload or driver retirement releases this driver-local
state.

Callbacks, unsupported preprocessing state, and declarations spanning the
boundary use the ordinary parse. Complete balanced plain `pragma protect begin`
and `end` regions have no terminal protection state; encoded, nested, unbalanced,
reset and diagnostic pragma state are not admitted by this implementation.

`slang.scopeLibraryStatus` reports a separate `syntaxReplay` object with the
budget, retained charge, pending/cached root counts, captures, hits, refusals and
failed input witnesses. In unlimited mode it reports `budgetUnlimited: true` and
`budgetBytes: 0`.

Controller regression tests cover both included files and directly opened root
documents, cancellation before delayed extraction, earlier prefix edits, disabled
mode, zero budget and oversized-entry refusal. SDK tests cover checkpoint
ownership and source boundaries.

If the mutable input witness fails, this driver refuses further results through
its old file/lookup cache. The server recovers with a fresh input context before
a subsequent request or background analysis, preserving unsaved documents.
Cancelling recovery before commit retains the previous driver as invalid rather
than publishing a result through it; a later request retries recovery.
