# NacreCraft Runtime Static Optimization Configuration

NacreCraft.Runtime can read optional optimization hints during CLR startup, before any managed code
runs. The hints let short-lived or frequently restarted applications tell the runtime which managed
types or methods are hot and how aggressively they should be optimized, instead of waiting for tiered
compilation and dynamic PGO to observe runtime behavior. Static hints are startup-time guidance: once
the runtime has collected dynamic PGO data or the assembly carries ReadyToRun-embedded PGO data, that
runtime profile takes precedence so long-running processes are not locked to startup guesses.

The configuration directory is resolved in this order:

1. `NC_CONFIG_DIR`, if set to a non-empty path.
2. The host-provided `APP_CONTEXT_BASE_DIRECTORY` (`AppContext.BaseDirectory`), if non-empty.
3. The directory containing the current executable (`GetModuleFileName` / `/proc/self/exe` equivalent),
   for custom hosts that do not provide `APP_CONTEXT_BASE_DIRECTORY`.

All files are optional. When no configuration file is present (or the master switch is disabled), the
runtime uses its stock heuristics and behavior.

## Configuration files

All files live directly in the resolved configuration directory:

| File | Purpose |
|---|---|
| `nacre-tiering.json` | Per-type / per-method tiered-compilation promotion weights |
| `nacre-pgo.json` | Per-type / per-method PGO influence multipliers |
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

### Type and method keys

All configuration files share one key syntax:

```
TypePattern[:MethodPattern[(ParameterTypes)]][, AssemblyName]
```

- Type names use canonical metadata names: namespace and type separated by `.`
  (`NacreCraft.Network.PacketProcessor`), nested types separated by `+`
  (`NacreCraft.World.Outer+Inner`), generic type definitions keep their metadata arity suffix (for
  example ``System.Collections.Generic.List`1``).
- A method key appends `:Method` (for example `NacreCraft.Network.PacketProcessor:Handle`).
- An optional parameter list disambiguates overloads: `(ParamType1,ParamType2,...)`. Parameter types
  use the same canonical metadata names (`System.Int32`, `System.String`, `System.Boolean`,
  `System.Object`, namespace-qualified types, nested `+`, generic definitions with backtick arity),
  plus `Type`1<System.Int32>` for constructed generics, `[]` / `[,]` for arrays, `&` for byref,
  `*` for pointer, and `!N` / `!!N` for generic type/method parameters. `()` matches a parameterless
  method. Whitespace inside the parameter list is ignored. Return types are not part of the signature.
- A trailing `, AssemblyName` limits the entry to one simple assembly name (case-insensitive;
  an optional `.dll` suffix is ignored). It can be placed on type keys and method keys.
- `*` matches any sequence of characters and `?` matches one character in `TypePattern` and
  `MethodPattern` (not inside the parameter list).
- Keys without `Method` are type entries and apply to every method declared on the type definition
  (and all generic instantiations). Keys with `:Method` are method entries and override type entries
  for matching methods.
- When several entries match, the most specific wins: method entry over type entry, explicit
  parameter signature over no signature, assembly-qualified over unqualified, exact name over
  wildcard. Equal specificity resolves to the last definition in the file. For `nacre-jit.json`,
  method entries override matching type entry fields; missing fields fall back to the matching type
  entry.
- Dynamic methods and types without a metadata TypeDef are ignored for weight/JIT matching.
- Precompile keys may additionally specify closed generic instantiations for generic type or method
  definitions: `Namespace.Generic`1<System.Int32>:Echo(System.Int32)` and
  `Namespace.GenericMethod:Echo<System.Int32>(System.Int32)`.

Missing files are silent. A malformed file prints a warning to stderr and is ignored. Invalid entries
are skipped.

## Tiering weights: `nacre-tiering.json`

A JSON object mapping canonical type or method keys to numeric weights (default `1.0`, valid range
`0.01`–`100.0`):

```json
{
  "NacreCraft.Network.PacketProcessor": 30.0,
  "NacreCraft.World.ChunkManager:Update*": 2.0,
  "NacreCraft.Network.PacketProcessor:Handle(System.Int32), NacreCraft.Network": 8.0,
  "NacreCraft.Utility.ColdType, NacreCraft.Utility": 0.5
}
```

Behavior:

- Call-count thresholds are scaled to `ceil(baseThreshold / weight)`, clamped to `[1, 65535]`
  (applied after the existing cast-helper rule). The threshold is per native code version, so every
  tiered promotion stage (for example Tier0 → Instrumented → Tier1) is accelerated.
- Methods whose effective weight (method entry over type entry) is `> 1.0` are placed in a
  high-priority optimization queue ahead of normal methods.
- Methods whose effective weight is `> 1.0` bypass the initial call-counting delay **individually**:
  each such method begins call counting without waiting for the process-wide delay. Unconfigured
  methods and methods with weight `<= 1.0` keep the normal delay, so cold paths are unaffected.
  There is no process-wide disable of the tiering delay.
- OSR initial patchpoint counters are scaled by `1 / weight` (rounded up, minimum 1) for the root
  method, so loops in weighted types/methods trigger OSR sooner.

## PGO weights: `nacre-pgo.json`

A JSON object mapping canonical type or method keys to numeric weights (default `1.0`, valid range
`0.05`–`16.0`):

```json
{
  "NacreCraft.Network.PacketProcessor": 4.0,
  "NacreCraft.Network.PacketProcessor:Handle(System.Int32), NacreCraft.Network": 8.0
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

A JSON object with `types` (type keys only) and `methods` (method keys). Type keys support wildcards
and assembly qualifiers; method keys additionally support overload parameter signatures and closed
generic arguments for precompilation. Method fields override matching type entry fields; unset fields
fall back to the matching type entry.

```json
{
  "types": {
    "NacreCraft.World.ChunkManager*": {
      "tier1": true,
      "inlineBoost": 2.0
    }
  },
  "methods": {
    "NacreCraft.Network.PacketProcessor:Handle(System.Int32), NacreCraft.Network": {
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
    },
    "NacreCraft.Network.PacketProcessor:Handle(System.Byte[])": {
      "tier1": true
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
Static block hints are deliberately fallback-only: they are used only when neither dynamic PGO data
nor ReadyToRun-embedded PGO data is available for the method. Once runtime PGO or R2R PGO exists it
replaces the static profile so long-running workloads are optimized from measured behavior rather
than pinned to startup guesses.

### `devirt` (object: IL offset string → assembly-qualified type name)

Provides a likely target type for a virtual/interface call site at the given IL offset. The value is
an assembly-qualified type name (for example `Namespace.ImplType, AssemblyName`). The VM resolves the
type and synthesizes a `GetLikelyClass` PGO schema record, causing the JIT to treat the call site as
a guarded-devirtualization candidate: it emits a type guard and direct call with the normal slow-path
fallback. A wrong guess costs a type check and does not affect correctness.

As with `blocks`, static devirtualization hints are fallback-only and are ignored when dynamic or
ReadyToRun PGO profile data is available for the method, allowing runtime profile evidence to win.
Up to 32 devirt hints per method are processed.

### `precompile` (boolean)

Marks a method for background precompilation after loader injection completes. After all loader
injection hooks and code rewrites are installed, the loader calls:

```csharp
System.Runtime.CompilerServices.NcRuntime.NotifyLoaderReady();
```

The call starts a background thread that reads the configured method keys through internal QCall
helpers and resolves them using the full key syntax: assembly qualifiers, wildcard type/method
patterns, overload parameter signatures, and closed generic type/method arguments. Types are
resolved from the currently loaded assemblies; if an assembly-qualified key names an assembly that is
not loaded, the worker loads that assembly by simple name (metadata load only - no method body or
static constructor runs). Wildcard type patterns scan types in the loaded (or specified) assembly and
match their canonical metadata names. For each matching method it calls
`RuntimeHelpers.PrepareMethod`; methods are compiled and published without executing their bodies or
running static constructors. Failures for individual entries are ignored.

```csharp
bool completed = System.Runtime.CompilerServices.NcRuntime.WaitForPrecompile(5000);
```

Constraints:

- Call `NotifyLoaderReady()` only after the loader has finished injecting code/hooks. Triggering JIT
  compilation earlier can cause methods to be compiled at their original location before injection.
- `WaitForPrecompile` returns `true` when no background precompilation is running (including when no
  `precompile` entries exist).
- The method list is bounded by `NC_STATIC_OPT`; with `NC_STATIC_OPT=0`, precompilation is a no-op.
- Only closed generic types/methods can be prepared: a generic type or generic method definition is
  skipped unless the key supplies concrete generic arguments. Wildcard matches can prepare more
  methods than configured keys, so the trace count format remains `prepared=N/M` where `M` is the
  configured key count.
- Assembly-qualified keys load the named assembly on demand in the default load context; no method
  bodies, module initializers, or static constructors are executed by precompilation itself.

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
  directory resolution (`NC_CONFIG_DIR` → `APP_CONTEXT_BASE_DIRECTORY` → executable directory), key
  parsing for methods/wildcards/assembly qualifiers, canonical metadata type/method/parameter
  signature matching without GC allocations, weight lookup, JIT hint lookup, precompile key
  enumeration, GC bool/int override lookup, and ThreadPool preset getters.
- `src/coreclr/vm/jithost.cpp`: exposes hint lookups to the JIT through `ICorJitHost` configuration
  keys (`NcPgoWeightsEnabled`, `NcTierWeightsEnabled`, `NcJitHintsEnabled`, `NcPgoWeight:<Type>`,
  `NcTierWeight:<Type>`, `NcInlineBoost:<Type>:<Method>`). Queries resolve against the root
  `MethodDesc` recorded by `src/coreclr/vm/jitinterface.cpp` (`invokeCompileMethod`) so method-level
  entries, overload signatures, wildcards, and assembly qualifiers apply accurately without changing
  the JIT-EE interface.
- `src/coreclr/vm/callcounting.cpp`, `codeversion.cpp`, `tieredcompilation.cpp`: tiering threshold
  scaling, per-method initial delay bypass for weights `> 1.0`, and high-priority promotion queue.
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
  precompilation implementation (key parsing, assembly loading, wildcard/signature/generic
  resolution), public `NotifyLoaderReady` / `WaitForPrecompile` API, and internal ThreadPool
  min/max QCall accessors.
- `src/libraries/System.Private.CoreLib/src/System/Threading/PortableThreadPool.cs`: applies
  `nacre-runtime.json` min/max worker thread overrides, falling back to the existing ThreadPool
  configuration values when unset.
- `src/libraries/System.Runtime/ref/System.Runtime.cs`: reference API declarations for `NcRuntime`.

## Diagnostics

With `NC_PROFILE_TRACE=1`, the runtime emits `NCPROF:` lines including:

- `loaded tiering=N entries pgo=N entries jitTypes=N jitMethods=N precompile=N tieringFast=N staticOpt=0|1 gcBool=N gcInt=N tpMin=N tpMax=N runtimeOpt=0|1`
- `using config directory from NC_CONFIG_DIR`
- `APP_CONTEXT_BASE_DIRECTORY unavailable; using executable directory for profile config`
- `runtime preset gc.server=0|1`
- `gc bool override key=... value=0|1`
- `gc int override key=... value=...`
- `runtime presets disabled (NC_RUNTIME_OPT=0)`
- `tier threshold type=... weightMilli=... base=... effective=...`
- `tiering delay bypass method=... weightMilli=...`
- `tier1-first method=...`
- `jit weight lookup key=... milli=...`
- `jit inline candidate calleeIL=... maxIL=... boostMilli=... decision=...`
- `jit inline profitability calleeIL=... multiplier=... threshold=... calleeSize=... accepted=...`
- `static pgo hints method=... blocks=... devirt=...`
- `jit block weight ilOffset=... weight=...`
- `jit gdv ilOffset=... classes=... methods=...`
- `managed precompile complete prepared=N/M`

## Limitations

- Wildcards (`*`, `?`) apply only to type and method name patterns; parameter lists and assembly
  names are matched literally (assembly simple name case-insensitively). Method signatures describe
  parameter types only; IL overloads that differ solely by return type share configuration.
- Weight and JIT hints match metadata type/method definitions (including generic definitions);
  constructed generic syntax (`Type`1<...>`) is used for precompilation, not for per-instantiation
  weight/JIT hint matching.
- Static block and devirtualization hints are fallback data and are intentionally ignored when
  dynamic or ReadyToRun PGO data exists for the method, so runtime profiles from long-running
  workloads take precedence over startup guesses. Incorrect static hints can degrade layout or
  inlining decisions before dynamic data exists, but guarded devirtualization remains correct.
- `tier1` skips dynamic PGO collection for the method; such methods do not receive dynamic PGO
  benefits unless static `blocks`/`devirt` hints are supplied.
- Tiering delay bypass is per method/type with effective weight `> 1.0`; unconfigured and cold
  methods keep the normal process-wide delay behavior.
- The JSON files are read once at startup and are not hot-reloaded. Configuration directory lookup
  falls back from `NC_CONFIG_DIR` to `APP_CONTEXT_BASE_DIRECTORY` to the executable directory.
- GC presets are limited to the documented boolean/integer field mapping; values are validated by
  CoreCLR's GC configuration parser. `gc.server=true` has no effect on a single-CPU process.
- ThreadPool presets apply to the managed `PortableThreadPool` only; they do not configure
  `WindowsThreadPool` when `System.Threading.ThreadPool.UseWindowsThreadPool` is enabled. A
  `nacre-runtime.json` entry overrides the matching stock ThreadPool/GC configuration key.
- Precompilation prepares only closed methods: open generic type/method definitions are skipped
  unless concrete generic arguments are supplied in the key. Assembly-qualified keys load the named
  assembly in the default load context if not already loaded; wildcard scanning can inspect many
  loaded types. It does not execute method bodies or run static constructors, and it must be triggered
  after loader injection is complete.
