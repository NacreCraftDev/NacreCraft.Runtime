# NacreCraft Runtime Static Optimization Configuration

NacreCraft.Runtime can read optional optimization hints from the application base directory
(`AppContext.BaseDirectory`, provided by the host as `APP_CONTEXT_BASE_DIRECTORY`) during CLR startup,
before any managed code runs. The hints let short-lived or frequently restarted applications tell the
runtime which managed types are hot and how aggressively they should be optimized, instead of waiting
for tiered compilation and dynamic PGO to observe runtime behavior.

All files are optional. When no configuration file is present (or the master switch is disabled), the
runtime uses its stock heuristics and behavior.

## Configuration files

All files live directly in the application base directory:

| File | Purpose |
|---|---|
| `nacre-tiering.json` | Per-type tiered-compilation promotion weights |
| `nacre-pgo.json` | Per-type PGO influence multipliers |
| `nacre-jit.json` | Static JIT hints (tier selection, inlining, block profile, devirtualization, precompilation) |
| `nacre-runtime.json` | GC role presets and ThreadPool worker thread bounds |

All four files are JSON objects with optional comments. They are parsed once during `EEStartup`
and are not reloaded while the process runs.

### Master switch and diagnostics

- `NC_STATIC_OPT`: controls `nacre-jit.json` static JIT hints, including the precompilation list.
  Enabled by default. Set `NC_STATIC_OPT=0`, `false`, or `off` to disable all `nacre-jit.json` hints
  without rebuilding the runtime. The tiering and PGO weight files are independent of this switch.
- `NC_RUNTIME_OPT`: controls `nacre-runtime.json` GC role presets and ThreadPool presets, enabled by
  default. Set `NC_RUNTIME_OPT=0`, `false`, or `off` to disable all runtime presets without
  rebuilding. The other configuration files are independent of this switch.
- `NC_PROFILE_TRACE=1`: prints `NCPROF:` diagnostic lines to stderr (configuration load summary,
  matched weights and JIT hints, precompilation progress, and applied GC/ThreadPool presets).

### Type and method names

Type keys use the canonical metadata type name:

- Namespace and type separated by `.` (for example `NacreCraft.Network.PacketProcessor`).
- Nested types separated by `+` (for example `NacreCraft.World.Outer+Inner`).
- Generic type definitions keep their metadata arity suffix (for example
  ``System.Collections.Generic.List`1``).
- Do not include assembly names or generic instantiation arguments.

A type entry applies to the type definition, so all methods declared on that type and all generic
instantiations share its weight. Method entries use `Type:Method` (for example
`NacreCraft.Network.PacketProcessor:Handle`). Method matching is by metadata method name; overloads
with the same name share the entry. Dynamic methods and types without a metadata TypeDef are ignored.

Missing files are silent. A malformed file prints a warning to stderr and is ignored. Invalid entries
are skipped.

## Tiering weights: `nacre-tiering.json`

A JSON object mapping canonical type names to numeric weights (default `1.0`, valid range
`0.01`–`100.0`):

```json
{
  "NacreCraft.Network.PacketProcessor": 30.0,
  "NacreCraft.World.ChunkManager": 2.0,
  "NacreCraft.Utility.ColdType": 0.5
}
```

Behavior:

- Call-count thresholds are scaled to `ceil(baseThreshold / weight)`, clamped to `[1, 65535]`
  (applied after the existing cast-helper rule). The threshold is per native code version, so every
  tiered promotion stage (for example Tier0 → Instrumented → Tier1) is accelerated.
- Methods of types with `weight > 1.0` are placed in a high-priority optimization queue ahead of
  normal methods.
- If `nacre-tiering.json` contains any entry with `weight > 1.0`, the process skips the initial
  call-counting delay so weighted methods can begin counting calls immediately during startup. If
  all weights are `<= 1.0`, the delay is unchanged.
- OSR initial patchpoint counters are scaled by `1 / weight` (rounded up, minimum 1) for the root
  method, so loops in weighted types trigger OSR sooner.

## PGO weights: `nacre-pgo.json`

A JSON object mapping canonical type names to numeric weights (default `1.0`, valid range
`0.05`–`16.0`):

```json
{
  "NacreCraft.Network.PacketProcessor": 4.0
}
```

The weight multiplies the JIT's profile-scale coefficient in the default `ExtendedDefaultPolicy`
inliner when the root method has profile weights:

- Trusted profile data:
  `multiplier *= (1 - profTrust) + min(profileFrequency, 1) * (profScale * pgoWeight)`
- Untrusted profile data:
  `multiplier *= min(profileFrequency, 1) * (profScale * pgoWeight)`

A weight above `1.0` makes PGO-hot callsites in the configured type more attractive to inline; a
weight below `1.0` dampens the profile influence. The weight is only applied when profile data is
available; it does not change when profile data is collected.

## Static JIT hints: `nacre-jit.json`

A JSON object with `types` (keyed by canonical type name) and `methods` (keyed by `Type:Method`).
Method fields override fields from the matching type entry; unset fields fall back to the type entry.

```json
{
  "types": {
    "NacreCraft.World.ChunkManager": {
      "tier1": true,
      "inlineBoost": 2.0
    }
  },
  "methods": {
    "NacreCraft.Network.PacketProcessor:Handle": {
      "tier1": true,
      "inlineBoost": 8.0,
      "blocks": {
        "0": 1000,
        "12": 100000,
        "37": 1
      },
      "devirt": {
        "24": "NacreCraft.Network.TcpConnection, NacreCraft.Network"
      },
      "precompile": true
    }
  }
}
```

### `tier1` (boolean)

When `true`, the method does not participate in tiered compilation: its first JIT compilation is
optimized, no Tier0 code is generated, and no call-counting stub is installed. This has the same
runtime effect as `[MethodImpl(MethodImplOptions.AggressiveOptimization)]`, but can be applied to
existing methods through configuration without recompiling the assembly.

Methods that skip Tier0 do not go through the dynamic PGO instrumentation tier; pair this hint with
`blocks`/`devirt` when static profile guidance is desired.

### `inlineBoost` (number, `0.25`–`16.0`)

Multiplies inlining profitability and the ExtendedDefaultPolicy IL size limit for the root method:

- `maxCodeSize` is multiplied by the boost and clamped to `[8, 4096]` bytes.
- The final inline profitability multiplier is multiplied by the boost.

Values above `1.0` allow larger or more expensive callees to be inlined; values below `1.0` make
inlining more conservative. Large boosts increase code size, JIT time, and register pressure.

### `blocks` (object: IL offset string → positive integer weight)

Provides static basic-block profile weights for the method. Keys are basic-block IL offsets (decimal
strings); values are positive execution counts (up to 32-bit unsigned, clamped). For example, valid
block offsets can be obtained with `ildasm` or the IL byte stream.

The VM synthesizes `BasicBlockIntCount` PGO schema records containing these weights, which the JIT
consumes through its normal profile incorporation path (`fgIncorporateBlockCounts`, profile repair
and layout/inlining heuristics). The synthetic profile source is treated as trusted text PGO data.
Static block hints are only used when neither dynamic PGO data nor ReadyToRun-embedded PGO data is
available for the method.

### `devirt` (object: IL offset string → assembly-qualified type name)

Provides a likely target type for a virtual/interface call site at the given IL offset. The value is
an assembly-qualified type name (for example `Namespace.ImplType, AssemblyName`). The VM resolves the
type and synthesizes a `GetLikelyClass` PGO schema record, causing the JIT to treat the call site as
a guarded-devirtualization candidate: it emits a type guard and direct call with the normal slow-path
fallback. A wrong guess costs a type check and does not affect correctness.

As with `blocks`, static devirtualization hints are only used when no dynamic or ReadyToRun PGO
profile is available for the method. Up to 32 devirt hints per method are processed.

### `precompile` (boolean)

Marks a method for background precompilation after loader injection completes. After all loader
injection hooks and code rewrites are installed, the loader calls:

```csharp
System.Runtime.CompilerServices.NcRuntime.NotifyLoaderReady();
```

The call starts a background thread that reads the configured `Type:Method` keys through internal
QCall helpers, resolves types from the currently loaded assemblies, finds matching non-generic method
definitions, and calls `RuntimeHelpers.PrepareMethod` for each. Methods are compiled and published
without executing their bodies or running static constructors. Failures for individual entries are
ignored.

An optional helper waits for completion:

```csharp
bool completed = System.Runtime.CompilerServices.NcRuntime.WaitForPrecompile(5000);
```

Constraints:

- Call `NotifyLoaderReady()` only after the loader has finished injecting code/hooks. Triggering JIT
  compilation earlier can cause methods to be compiled at their original location before injection.
- `WaitForPrecompile` returns `true` when no background precompilation is running (including when no
  `precompile` entries exist).
- The method list is bounded by `NC_STATIC_OPT`; with `NC_STATIC_OPT=0`, precompilation is a no-op.

## Runtime role presets: `nacre-runtime.json`

`nacre-runtime.json` is a JSON object with optional `gc` and `threadPool` objects. It is controlled by
the `NC_RUNTIME_OPT` master switch (enabled by default). Missing files are silent; a malformed file
prints a warning and is ignored; invalid or unknown fields print a warning and are skipped.

```json
{
  "gc": {
    "server": true,
    "concurrent": false,
    "retainVM": false,
    "gen0Size": 134217728,
    "lohThreshold": 262144
  },
  "threadPool": {
    "minThreads": 7,
    "maxThreads": 12
  }
}
```

### GC role presets (`gc`)

Boolean fields map to CoreCLR GC configuration keys:

| JSON field | GC private key |
|---|---|
| `server` | `gcServer` (also updates the VM's startup GC heap type before GC initialization) |
| `concurrent` | `gcConcurrent` |
| `retainVM` | `GCRetainVM` |
| `noAffinitize` | `GCNoAffinitize` |
| `cpuGroup` | `GCCpuGroup` |
| `largePages` | `GCLargePages` |
| `conservativeGC` | `gcConservative` |
| `forceCompact` | `gcForceCompact` |
| `numaAware` | `GCNumaAware` |

Integer fields map to CoreCLR GC configuration keys (64-bit signed values):

| JSON field | GC private key |
|---|---|
| `gen0Size` | `GCgen0size` |
| `lohThreshold` | `GCLOHThreshold` |
| `heapCount` | `GCHeapCount` |
| `maxHeapCount` | `GCMaxHeapCount` |
| `heapAffinitizeMask` | `GCHeapAffinitizeMask` |
| `dynamicAdaptationMode` | `GCDynamicAdaptationMode` |
| `conserveMemory` | `GCConserveMemory` |
| `highMemoryPercent` | `GCHighMemPercent` |
| `gen0MaxBudget` | `GCGen0MaxBudget` |
| `gen1MaxBudget` | `GCGen1MaxBudget` |
| `heapHardLimit` | `GCHeapHardLimit` |
| `heapHardLimitPercent` | `GCHeapHardLimitPercent` |
| `regionSize` | `GCRegionSize` |
| `segmentSize` | `GCSegmentSize` |
| `latencyMode` | `GCLatencyMode` |
| `latencyLevel` | `GCLatencyLevel` |
| `compactRatio` | `GCCompactRatio` |

Presets take precedence over matching stock `runtimeconfig.json`/environment GC knobs for the
configured keys. `server` updates the VM's startup GC heap type before GC heap creation (a single-CPU
process still selects workstation GC); other keys are applied when `GCConfig::Initialize` queries
`GCToEEInterface::GetBooleanConfigValue` / `GetIntConfigValue`. Values are passed through to CoreCLR's
GC configuration parser, so the usual ranges and semantics apply.

### ThreadPool presets (`threadPool`)

- `minThreads`: positive integer in `[1, 32767]`, or `0` to disable the JSON override (default unset).
- `maxThreads`: positive integer in `[1, 32767]`, or `0` to disable the JSON override (default unset).
- A configured value overrides the matching stock `System.Threading.ThreadPool.MinThreads` /
  `MaxThreads` (or `ThreadPool_ForceMinWorkerThreads` / `ThreadPool_ForceMaxWorkerThreads`) value for
  the managed portable thread pool. `ThreadPool.GetMinThreads` / `GetMaxThreads` reflect the values.
- If both are set and `maxThreads < minThreads`, `maxThreads` is ignored with a warning.
- Applies to `PortableThreadPool` (the default on Windows and Linux). If
  `System.Threading.ThreadPool.UseWindowsThreadPool` is enabled, the OS thread pool implementation is
  used and these presets are not applied.

## Implementation overview

- `src/coreclr/vm/ncprofileconfig.h` / `ncprofileconfig.cpp`: startup parsing of the four JSON files,
  canonical metadata name matching without GC allocations, weight lookup, JIT hint lookup, precompile
  key enumeration, GC bool/int override lookup, and ThreadPool preset getters.
- `src/coreclr/vm/jithost.cpp`: exposes hint lookups to the JIT through `ICorJitHost` configuration
  keys (`NcPgoWeightsEnabled`, `NcTierWeightsEnabled`, `NcJitHintsEnabled`, `NcPgoWeight:<Type>`,
  `NcTierWeight:<Type>`, `NcInlineBoost:<Type>:<Method>`).
- `src/coreclr/vm/callcounting.cpp`, `codeversion.cpp`, `tieredcompilation.cpp`: tiering threshold
  scaling, initial delay bypass, and high-priority promotion queue.
- `src/coreclr/jit/compiler.cpp`, `compiler.h`, `jitconfigvalues.h`: consumes JIT host hints; caches
  PGO/tier/inline hints per compilation.
- `src/coreclr/jit/inlinepolicy.cpp`: applies `inlineBoost` to the ExtendedDefaultPolicy IL limit
  and profitability multiplier.
- `src/coreclr/jit/patchpoint.cpp`: scales OSR initial counters for tiering weights.
- `src/coreclr/vm/method.cpp`: applies `tier1` by excluding configured methods from tiered
  compilation.
- `src/coreclr/vm/pgo.cpp`: synthesizes static `BasicBlockIntCount` and `GetLikelyClass` schema
  records as fallback profile data.
- `src/coreclr/jit/fgprofile.cpp`, `importercalls.cpp`: consume static profile weights and GDV
  hints through existing JIT paths.
- `src/coreclr/vm/ceemain.cpp`: calls `NCProfileConfig::ApplyRuntimePresets()` after configuration
  loading to update the startup GC heap type before GC initialization.
- `src/coreclr/vm/gcenv.ee.cpp`: consults `NCProfileConfig` GC boolean/integer overrides in
  `GCToEEInterface::GetBooleanConfigValue` / `GetIntConfigValue`.
- `src/coreclr/vm/ncruntimeconfig_qcall.h`, `qcallentrypoints.cpp`: precompilation and ThreadPool
  preset QCalls.
- `src/coreclr/System.Private.CoreLib/src/System/Runtime/CompilerServices/NcRuntime.cs`: background
  precompilation implementation, public `NotifyLoaderReady` / `WaitForPrecompile` API, and internal
  ThreadPool min/max QCall accessors.
- `src/libraries/System.Private.CoreLib/src/System/Threading/PortableThreadPool.cs`: applies
  `nacre-runtime.json` min/max worker thread overrides, falling back to the existing ThreadPool
  configuration values when unset.
- `src/libraries/System.Runtime/ref/System.Runtime.cs`: reference API declarations for `NcRuntime`.

## Diagnostics

With `NC_PROFILE_TRACE=1`, the runtime emits `NCPROF:` lines including:

- `loaded tiering=N entries pgo=N entries jitTypes=N jitMethods=N precompile=N disableTieringDelay=0|1 staticOpt=0|1 gcBool=N gcInt=N tpMin=N tpMax=N runtimeOpt=0|1`
- `runtime preset gc.server=0|1`
- `gc bool override key=... value=0|1`
- `gc int override key=... value=...`
- `runtime presets disabled (NC_RUNTIME_OPT=0)`
- `tier threshold type=... weightMilli=... base=... effective=...`
- `tier1-first method=...`
- `jit inline candidate calleeIL=... maxIL=... boostMilli=... decision=...`
- `jit inline profitability calleeIL=... multiplier=... threshold=... calleeSize=... accepted=...`
- `static pgo hints method=... blocks=... devirt=...`
- `jit block weight ilOffset=... weight=...`
- `jit gdv ilOffset=... classes=... methods=...`
- `managed precompile complete prepared=N/M`

## Limitations

- Weight files (`nacre-tiering.json`, `nacre-pgo.json`) match at type-definition granularity; they do
  not support per-method entries, wildcards, or assembly-qualified names.
- `nacre-jit.json` method entries match by metadata method name; overloads share an entry.
- Static block and devirtualization hints are fallback data and are ignored when dynamic or R2R PGO
  data exists for the method. Incorrect static hints can degrade layout or inlining decisions, but
  guarded devirtualization remains correct.
- `tier1` skips dynamic PGO collection for the method; such methods do not receive the dynamic PGO
  benefits unless static `blocks`/`devirt` hints are supplied.
- Any `nacre-tiering.json` entry with weight `> 1.0` disables the initial call-counting delay for the
  whole process.
- The JSON files are read once at startup and are not hot-reloaded. Custom hosts that do not provide
  the `APP_CONTEXT_BASE_DIRECTORY` runtime property skip all configuration files.
- GC presets are limited to the documented boolean/integer field mapping; values are validated by
  CoreCLR's GC configuration parser. `gc.server=true` has no effect on a single-CPU process.
- ThreadPool presets apply to the managed `PortableThreadPool` only; they do not configure
  `WindowsThreadPool` when `System.Threading.ThreadPool.UseWindowsThreadPool` is enabled. A
  `nacre-runtime.json` entry overrides the matching stock ThreadPool/GC configuration key.
- Precompilation only prepares methods whose type can be resolved from already loaded assemblies;
  generic method definitions are skipped. It does not execute methods or run static constructors.
  It must be triggered after loader injection is complete.
