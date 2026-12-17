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

The runtime can read two optional JSON files from the application base directory
(`AppContext.BaseDirectory`, exposed by the host as `APP_CONTEXT_BASE_DIRECTORY`) during CLR startup,
before any managed code runs. They let a frequently restarted application provide static hotness
hints instead of waiting for tiered compilation and dynamic PGO to warm up:

- `nacre-tiering.json`: per-type tier-promotion weights.
- `nacre-pgo.json`: per-type PGO optimization weights.

Both files are optional and share the same format: a JSON object (comments are allowed) mapping a
canonical metadata type name to a positive number:

```json
{
  "NacreCraft.Network.PacketProcessor": 30.0,
  "NacreCraft.World.ChunkManager": 2.0
}
```

Type names are metadata full names: namespace separated by `.`, nested types by `+`
(`Namespace.Outer+Inner`), generic type definitions keep the backtick arity suffix
(``System.Collections.Generic.List`1``). No assembly name or generic instantiation is used. A weight
applies to the type definition and therefore to every method declared on that type and to all generic
instantiations of it. Dynamic methods and non-TypeDef types are ignored. Missing files are silent;
malformed files print a warning to stderr and are ignored; invalid entries are skipped.

Tiering weights (`nacre-tiering.json`, range `0.01`-`100.0`, default `1.0`):

- Call-count threshold for each method's code version is scaled to `ceil(baseThreshold / weight)`,
  clamped to `[1, 65535]` (applied after the existing cast-helper halving rule).
- Weights greater than `1.0` are placed in a high-priority optimization queue so they are jit-compiled
  ahead of normal methods.
- If the file contains any weight greater than `1.0`, the initial call-counting delay is skipped for
  the process so weighted methods can start counting calls immediately during startup. If all weights
  are `<= 1.0`, the delay is unchanged.
- OSR: the JIT scales `TC_OnStackReplacement_InitialCounter` by `1 / weight` (rounded up, minimum 1)
  for the root method, so loops in configured types trigger OSR sooner.

PGO weights (`nacre-pgo.json`, range `0.05`-`16.0`, default `1.0`):

- The weight multiplies the JIT's profile-scale coefficient for the default `ExtendedDefaultPolicy`
  inliner when the root method has profile weights. With trusted profile data the formula is
  `multiplier *= (1 - profTrust) + min(profileFrequency, 1) * (profScale * pgoWeight)`; without
  trusted profile data it is `multiplier *= min(profileFrequency, 1) * (profScale * pgoWeight)`.
  Weights above `1.0` make PGO-hot callsites in the configured type more attractive to inline; weights
  below `1.0` dampen the profile influence.
- In this version the PGO weight applies to profile-driven inlining in `ExtendedDefaultPolicy` only
  and only when profile data exists.

Set `NC_PROFILE_TRACE=1` to print startup config loading, matched tiering weights/thresholds, queue
priority, OSR/JIT weight lookups, and malformed-entry details to stderr.

Static JIT hints are read from an optional `nacre-jit.json` in the same directory (enabled by default,
disable with `NC_STATIC_OPT=0`). It supports per-type/per-method `tier1` (skip Tier0 and compile
optimized on first JIT), `inlineBoost` (multiply inline size limit and profitability), `blocks`
(static basic-block weights injected as fallback PGO profile), `devirt` (guarded-devirtualization
likely class per IL offset) and `precompile` (methods prepared in the background after loader
injection). After injection hooks/code rewrites are installed, the loader calls
`System.Runtime.CompilerServices.NcRuntime.NotifyLoaderReady()`; a background thread resolves
`Type:Method` keys and calls `RuntimeHelpers.PrepareMethod` without executing methods or triggering
static constructors (`WaitForPrecompile(ms)` is available to wait for completion). See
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

Limits: type-definition granularity only (no per-method, wildcard, or assembly matching); shared
generic definitions share one weight; presence of any tiering weight `> 1.0` disables the initial
call-counting delay process-wide; ThreadPool presets apply only when `UseWindowsThreadPool` is not
enabled; the config files are read once at startup and not reloaded; custom hosts that do not provide
the `APP_CONTEXT_BASE_DIRECTORY` runtime property skip the files.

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
