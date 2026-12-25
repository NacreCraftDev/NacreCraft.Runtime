// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef NCPROFILECONFIG_H
#define NCPROFILECONFIG_H

#include <stddef.h>
#include <stdint.h>

class MethodDesc;

struct NCBlockHint
{
    int ilOffset;
    unsigned int weight;
};

struct NCDevirtHint
{
    int ilOffset;
    int likelihood;
    const char* typeName;
};

// NacreCraft startup profile configuration.
//
// Reads optional <app base>/nacre-tiering.json, <app base>/nacre-pgo.json and
// <app base>/nacre-jit.json once during EE startup, before any managed code
// runs. Each weight file maps a canonical metadata type name
// ("Namespace.Outer+Inner", generic definitions keep the `N arity suffix) to a
// numeric weight. All methods declared on a matching type definition share its
// weight. Also reads <app base>/nacre-runtime.json for GC and ThreadPool role
// presets.
class NCProfileConfig
{
public:
    static void Initialize();

    static bool HasTieringWeights();
    static bool HasPgoWeights();
    static bool TraceEnabled();

    // Returns weight in thousandths (1000 = 1.0). Unconfigured methods return 1000.
    static int GetTieringWeightMilli(MethodDesc* pMethodDesc);
    static int GetPgoWeightMilli(MethodDesc* pMethodDesc);

    // Returns the configured weight in thousandths, or 0 when no entry matches.
    static int LookupTieringWeightMilliForMethod(MethodDesc* pMethodDesc);
    static int LookupPgoWeightMilliForMethod(MethodDesc* pMethodDesc);
    static int LookupInlineBoostMilliForMethod(MethodDesc* pMethodDesc);
    static bool ShouldBypassTieringDelay(MethodDesc* pMethodDesc);

    // Fallback lookups by canonical metadata name (no method signature/assembly context).
    // Return 0 when not configured.
    static int LookupTieringWeightMilli(const char* typeName);
    static int LookupPgoWeightMilli(const char* typeName);

    // Root method currently being JIT-compiled on this thread. The JIT reads
    // pre-resolved numeric hints through fixed JitHost integer keys instead of
    // formatting metadata names per compilation.
    static MethodDesc* SetCurrentJitMethod(MethodDesc* pMethodDesc);
    static MethodDesc* GetCurrentJitMethod();
    static int GetCurrentJitTierWeightMilli();
    static int GetCurrentJitPgoWeightMilli();
    static int GetCurrentJitInlineBoostMilli();

    // Static JIT hints from nacre-jit.json (master switch: NC_STATIC_OPT, enabled by default).
    static bool StaticOptimizationsEnabled();
    static bool HasStaticJitHints();
    static bool IsTier1First(MethodDesc* pMethodDesc);
    static int GetInlineBoostMilli(MethodDesc* pMethodDesc);
    static int LookupInlineBoostMilliForKey(const char* methodOrTypeKey);
    static bool GetStaticPgoHints(MethodDesc* pMethodDesc,
                                  const NCBlockHint** ppBlockHints,
                                  size_t* pBlockHintCount,
                                  const NCDevirtHint** ppDevirtHints,
                                  size_t* pDevirtHintCount);

    // Methods marked with "precompile": true in nacre-jit.json.
    static size_t GetPrecompileMethodCount();
    static const char* GetPrecompileMethodKey(size_t index);

    // Runtime role presets from nacre-runtime.json (master switch: NC_RUNTIME_OPT, enabled by default).
    static bool GetGcBoolOverride(const char* privateKey, bool* value);
    static bool GetGcIntOverride(const char* privateKey, int64_t* value);
    static int GetThreadPoolMinThreads();
    static int GetThreadPoolMaxThreads();
    static void ApplyRuntimePresets();

    // Builds the canonical metadata type name. Allocation-free; safe under
    // GC_NOTRIGGER and inside CodeVersionManager locks.
    static bool GetCanonicalTypeName(MethodDesc* pMethodDesc, char* buffer, size_t bufferSize);
    static bool GetCanonicalMethodName(MethodDesc* pMethodDesc, char* buffer, size_t bufferSize);
    static bool GetCanonicalMethodSignature(MethodDesc* pMethodDesc, char* buffer, size_t bufferSize);

    static void Trace(const char* format, ...);
};

#endif // NCPROFILECONFIG_H
