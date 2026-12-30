# NacreCraft.Runtime

A customized CLR (CoreCLR) repository for the environment required by NacreCraft.

This repository is a fork of [dotnet/runtime](https://github.com/dotnet/runtime.git). It is not
affiliated with or endorsed by the .NET Foundation or Microsoft.

## Customizations

This fork adds JVM-style **catchable stack overflow** support to CoreCLR. On Windows x64 and
Linux x64, a stack overflow detected by the JIT prologue check is raised as a managed
`StackOverflowException` instead of terminating the process, and the catch handler runs on the
catcher frame's stack. No vectored-exception-handler fallback is involved.

### Changed components

| Component | File | Change |
|---|---|---|
| JIT | `src/coreclr/jit/codegenxarch.cpp` | `genAllocLclFrame` emits `lea r11, [rsp-frameSize]` + `call JIT_StackProbe` for root prologues with `frameSize > 0`. |
| JIT helper (asm) | `src/coreclr/vm/amd64/JitHelpers_Fast.asm` (Windows), `src/coreclr/vm/amd64/jithelpers_fast.S` (Linux) | `JIT_StackProbe` has a real unwindable frame, preserves all volatile registers the JIT assumes are preserved, aligns `rsp` before calling into the VM, and has a cold path that captures a `CONTEXT` and dispatches the SOE. The Linux version uses a fixed `rbp` CFA, preserves the SysV volatile GPRs and `xmm0-15`, corrects the captured `RBP`, and retains the rsp-advancing probe loop. |
| VM (EH) | `src/coreclr/vm/excep.cpp` | `JIT_StackLimitCheck(frameLow)` compares against the thread soft limit; `JIT_StackOverflowDispatch(ctx, ip, sp)` attributes the exception to the caller's call site, unwinds one frame and dispatches the preallocated SOE. `NC_STACK_RESERVE_KB` configures the reserve. |
| VM (EH) | `src/coreclr/vm/exceptionhandling.cpp` | `CallCatchFunclet` runs the catch funclet of the preallocated SOE on the catcher frame's stack (`NC_CallEHFuncletOnStack`), after materializing the catcher's nonvolatile registers into the context. Normal exceptions keep the original path. |
| VM (asm) | `src/coreclr/vm/amd64/AsmHelpers.asm` (Windows), `src/coreclr/vm/amd64/asmhelpers.S` (Linux) | `NC_CallEHFuncletOnStack` switches the stack to the catcher frame's SP, calls `CallEHFunclet`, then restores the original stack. |
| VM (header) | `src/coreclr/vm/excep.h` | Declaration used by the catch path. |
| CoreLib | — | Unchanged. The exception type remains `System.StackOverflowException`. |

### How it works

1. **Soft limit.** `softLimit = Thread::m_CacheStackLimit + reserve`. The reserve is the shadow
   zone used by exception dispatch and by the catch body. The default is 384 KB, configurable in
   KB through `NC_STACK_RESERVE_KB`, and capped at half of the thread stack.
2. **Prologue check.** Before the frame is established, the JIT compares `frameLow = rsp - frameSize`
   with `softLimit`. Crossing it throws the **preallocated** `StackOverflowException`, so no
   allocation or resource loading can overflow again.
3. **Attribution to the caller.** The checked method has no frame yet, so the exception context is
   the caller's call site (return address and caller SP) and `VirtualUnwindCallFrame` moves one
   frame out. The overflowing frame therefore does not appear in the stack trace, and the caller's
   `try/catch` can handle the exception.
4. **Context captured in assembly.** The `CONTEXT` must be captured while the nonvolatile
   registers still hold the managed caller's values. Capturing inside the C++ helper would record
   the helper's own temporaries (observed: `R15` holding the fault IP), which corrupts the native
   call chain when the context is restored.
5. **Physical unwind of the catch funclet.** CoreCLR funclets normally run on the throwing stack.
   For this SOE a JIT-compiled catch funclet outside CoreLib is invoked on the catcher frame's
   stack, so the catch body has the stack space of its own frame and the funclet's physical layout
   matches its `CallerStackFrame`. CoreLib catches and ReadyToRun funclets (including the reflection
   invoker's wrapping catch) keep the regular throwing-stack invocation; the reserve provides room
   for their catch body and for any exception it throws.
6. **Nonvolatile registers materialized first.** Reusing the stack below the catcher frame
   overwrites the slots where the catcher's callee saved `rbp/rbx/r12-r15`. The catcher's
   nonvolatile registers are therefore materialized into the context **before** the funclet runs,
   and the context pointers are redirected to the context so GC stack walks read the correct
   values.
7. **Suppression during dispatch.** While the SOE is being dispatched, the JIT check returns
   immediately so the dispatcher's own prologues cannot trigger a nested overflow. The flag is
   cleared before the catch funclet runs. Funclet prologues never carry the check.

### Observed behavior

- A stack overflow raised by deep recursion is catchable with `catch (StackOverflowException)` or
  `catch (Exception)`; repeated overflows, `GC.Collect()` inside the catch, local writes and return
  values inside the catch, and `localloc` frames all work.
- A catch above a `System.Reflection.MethodBase.Invoke` frame works: the reflection invoker's
  CoreLib catch runs on the throwing stack and wraps the overflow in `TargetInvocationException`,
  which the caller can catch.
- The Linux x64 build passes the same test set: direct and repeated overflows, `GC.Collect()` inside
  the catch, catch return values, reflection invoke, and `NC_STACK_RESERVE_KB=16` (reserve floor).
- The NacreCraft dedicated server runs on a build of this fork (ready in ~2 s, listening on
  port 25565, main loop running without exceptions).
- `Exception.StackTrace` for the preallocated SOE is `null` (CoreCLR intentionally skips stack
  trace capture for stack overflow); this is accepted.

### Configuration and limits

- `NC_STACK_RESERVE_KB`: reserve size in KB (default 384, capped at `stackSize / 2`), read once per
  process.
- Windows x64 and Linux x64; macOS and arm64 ports of the assembly pieces are not implemented.
- `finally`/`filter` funclets still run on the throwing stack; debugger/profiler and thread-pool
  regressions have not been validated.
- Only JIT-compiled catch funclets outside CoreLib get the catcher-stack layout. CoreLib and
  ReadyToRun catches (including the reflection invoker) run on the throwing stack and rely on the
  reserve.
- The check is currently a call per frame; inlining it as `cmp`/`jb` plus a cold stub is planned.

### Startup profile weights (experimental)

The runtime can read optional JSON files during CLR startup, before any managed code runs, from a
config directory resolved in this order: `NC_CONFIG_DIR` environment variable, the host-provided
`APP_CONTEXT_BASE_DIRECTORY` (`AppContext.BaseDirectory`), then the executable's directory (for
custom hosts without `APP_CONTEXT_BASE_DIRECTORY`). They let a frequently restarted application
provide static hotness hints instead of waiting for tiered compilation and dynamic PGO to warm up:

- `nacre-tiering.json`: per-type/per-method tier-promotion weights.
- `nacre-pgo.json`: per-type/per-method PGO optimization weights.

Both files are optional and share one key syntax:
`TypePattern[:MethodPattern[(ParameterTypes)]][, AssemblyName]`. A JSON object (comments allowed)
maps a key to a positive number:

```json
{
  "NacreCraft.Network.PacketProcessor": 30.0,
  "NacreCraft.World.ChunkManager:Update*": 2.0,
  "NacreCraft.Network.PacketProcessor:Handle(System.Int32), NacreCraft.Network": 8.0
}
```

Type names use canonical metadata names: namespace separated by `.`, nested types by `+`
(`Namespace.Outer+Inner`), generic type definitions keep the backtick arity suffix
(``System.Collections.Generic.List`1``). Optional method keys append `:Method`; optional parameter
signatures `(System.Int32,System.String)` disambiguate overloads (canonical `System.*` primitive names,
nested `+`, generic definitions/constructed types, arrays `[]`, byref `&`, pointer `*`; return types
are not included). Optional `, AssemblyName` restricts matching to one simple assembly name
(case-insensitive, `.dll` optional). `*` and `?` wildcards are supported in type and method name
patterns. More specific entries win (method over type, signature over none, assembly-qualified over
unqualified, exact over wildcard); dynamic methods and non-TypeDef types are ignored. Missing files
are silent; malformed files print a warning to stderr and are ignored; invalid entries are skipped.

Tiering weights (`nacre-tiering.json`, range `0.01`-`100.0`, default `1.0`):

- Call-count threshold for each method's code version is scaled to `ceil(baseThreshold / weight)`,
  clamped to `[1, 65535]` (applied after the existing cast-helper halving rule).
- Methods whose effective weight is greater than `1.0` are placed in a high-priority optimization
  queue so they are jit-compiled ahead of normal methods.
- Methods whose effective weight is greater than `1.0` bypass the initial call-counting delay
  individually; unconfigured/weight `<= 1.0` methods keep the normal delay and cold paths are
  unaffected.
- OSR: the JIT scales `TC_OnStackReplacement_InitialCounter` by `1 / weight` (rounded up, minimum 1)
  for the root method, so loops in configured types/methods trigger OSR sooner.

PGO weights (`nacre-pgo.json`, range `0.05`-`16.0`, default `1.0`):

- The weight multiplies the JIT's profile-scale coefficient for the default `ExtendedDefaultPolicy`
  inliner when the root method has profile weights. With trusted profile data the formula is
  `multiplier *= (1 - profTrust) + min(profileFrequency, 1) * (profScale * pgoWeight)`; without
  trusted profile data it is `multiplier *= min(profileFrequency, 1) * (profScale * pgoWeight)`.
  Weights above `1.0` make PGO-hot callsites in the configured type/method more attractive to inline;
  weights below `1.0` dampen the profile influence.
- In this version the PGO weight applies to profile-driven inlining in `ExtendedDefaultPolicy` only
  and only when profile data exists.

Set `NC_PROFILE_TRACE=1` to print startup config loading, matched tiering weights/thresholds, queue
priority, per-method delay bypass, OSR/JIT weight lookups, and malformed-entry details to stderr.

Static JIT hints are read from an optional `nacre-jit.json` in the same directory (enabled by default,
disable with `NC_STATIC_OPT=0`). It supports type and method `tier1` (skip Tier0 and compile
optimized on first JIT), `inlineBoost` (multiply inline size limit and profitability), `blocks`
(static basic-block weights injected as fallback PGO profile), `devirt` (guarded-devirtualization
likely class per IL offset) and `precompile` (methods prepared in the background after loader
injection). Keys support overload signatures, wildcards, assembly qualifiers, and closed generic
type/method arguments for precompilation. After injection hooks/code rewrites are installed, the
loader calls `System.Runtime.CompilerServices.NcRuntime.NotifyLoaderReady()`; a background thread
resolves matching types/methods (loading an explicitly assembly-qualified assembly if necessary) and
calls `RuntimeHelpers.PrepareMethod` without executing methods or triggering static constructors
(`WaitForPrecompile(ms)` waits for completion). Static `blocks`/`devirt` are fallback-only: dynamic
or ReadyToRun PGO data takes precedence so long-running processes optimize from runtime behavior
rather than static guesses. See
[docs/design/nacre-static-prestart-optimizations.md](docs/design/nacre-static-prestart-optimizations.md)
for the full configuration reference, implementation overview and integration notes.

Runtime role presets are read from an optional `nacre-runtime.json` in the same directory (enabled by
default, disable with `NC_RUNTIME_OPT=0`). Its `gc` object sets CoreCLR GC configuration keys
(`server`, `concurrent`, `retainVM`, `noAffinitize`, `cpuGroup`, `largePages`, `gen0Size`, `lohThreshold`,
`heapCount`, `heapHardLimit`, `dynamicAdaptationMode`, and related boolean/integer keys) before GC
initialization; its `threadPool` object sets `minThreads`/`maxThreads` (`0` disables an override, valid
values `1`–`32767`) for the managed portable thread pool, overriding matching
`System.Threading.ThreadPool.*` configuration values. Overridden GC keys take precedence over matching
runtimeconfig/environment values; values are validated by the existing GC and ThreadPool configuration
logic.

Limits: weight/JIT hints match metadata type/method definitions (generic definitions share a weight;
constructed generic syntax is for precompilation); parameter signatures cover parameter types only
(return-type-only IL overloads share configuration); wildcards are limited to type/method name
patterns; ThreadPool presets apply only when `UseWindowsThreadPool` is not enabled; config files are
read once at startup and not reloaded; static block/devirt hints are ignored whenever dynamic or R2R
PGO data exists by design.

## Building

On Windows, from the repository root:

```bat
build.cmd -subset clr -configuration Release
```

The CLR output is placed in `artifacts/bin/coreclr/<os>.<arch>.<configuration>` (for example
`artifacts/bin/coreclr/windows.x64.Release`).

On Linux x64, the runtime and CoreLib subsets are enough for the overlay:

```bash
./build.sh clr.runtime+clr.corelib -c Release -arch x64
```

The output is `artifacts/bin/coreclr/linux.x64.Release`. The build used the repository-pinned .NET
SDK 10.0.115 and the usual Linux native prerequisites (clang, cmake, ninja, ICU, OpenSSL,
libunwind, zlib).

If the repository path contains characters that the native build cannot handle (such as `#`), the
build script automatically creates a junction under `%TEMP%\nc-runtime` and builds through it.

See [CONTRIBUTING.md](CONTRIBUTING.md) for the contribution workflow, and
[CODE-OF-CONDUCT.md](CODE-OF-CONDUCT.md) for community expectations.

## License

The runtime sources are licensed under the [MIT](LICENSE.TXT) license. Third-party components and
their licenses are listed in [THIRD-PARTY-NOTICES.TXT](THIRD-PARTY-NOTICES.TXT).
