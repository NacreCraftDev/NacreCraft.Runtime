// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef NCPROFILECONFIG_H
#define NCPROFILECONFIG_H

#include <stddef.h>

class MethodDesc;

// NacreCraft startup profile configuration.
//
// Reads optional <app base>/nacre-tiering.json and <app base>/nacre-pgo.json
// once during EE startup, before any managed code runs. Each file maps a
// canonical metadata type name ("Namespace.Outer+Inner", generic definitions
// keep the `N arity suffix) to a numeric weight. All methods declared on a
// matching type definition share its weight.
class NCProfileConfig
{
public:
    static void Initialize();

    static bool HasTieringWeights();
    static bool HasPgoWeights();
    static bool ShouldDisableTieringDelay();
    static bool TraceEnabled();

    // Returns weight in thousandths (1000 = 1.0). Unconfigured types return 1000.
    static int GetTieringWeightMilli(MethodDesc* pMethodDesc);
    static int GetPgoWeightMilli(MethodDesc* pMethodDesc);

    // Lookup by canonical metadata type name. Returns 0 when not configured.
    static int LookupTieringWeightMilli(const char* typeName);
    static int LookupPgoWeightMilli(const char* typeName);

    // Builds the canonical metadata type name. Allocation-free; safe under
    // GC_NOTRIGGER and inside CodeVersionManager locks.
    static bool GetCanonicalTypeName(MethodDesc* pMethodDesc, char* buffer, size_t bufferSize);

    static void Trace(const char* format, ...);
};

#endif // NCPROFILECONFIG_H
