// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"
#include "method.hpp"
#include "hostinformation.h"
#include "ncprofileconfig.h"
#include "ncruntimeconfig_qcall.h"
#include "gcheaputilities.h"
#include "utilcode.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// minipal/types.h defines these format macros; RapidJSON's <inttypes.h> defines them again on Windows.
#ifdef PRIu64
#undef PRIu64
#endif
#ifdef PRIx64
#undef PRIx64
#endif
#ifdef PRIX64
#undef PRIX64
#endif

#define RAPIDJSON_48BITPOINTER_OPTIMIZATION 0
#include <rapidjson/document.h>
#ifdef GetObject
#undef GetObject
#endif

namespace
{
    const size_t kMaxConfigFileSize = 4 * 1024 * 1024;
    const int kDefaultWeightMilli = 1000;
    const int kTierMinMilli = 10;      // 0.01x
    const int kTierMaxMilli = 100000;  // 100.0x
    const int kPgoMinMilli = 50;       // 0.05x
    const int kPgoMaxMilli = 16000;    // 16.0x
    const int kInlineBoostMinMilli = 250;    // 0.25x
    const int kInlineBoostMaxMilli = 16000;  // 16.0x
    const size_t kMaxTypeNameLength = 1024;
    const size_t kMaxTypeHints = 16384;
    const size_t kMaxMethodHints = 32768;
    const size_t kMaxBlockHintsPerMethod = 512;
    const size_t kMaxDevirtHintsPerMethod = 32;
    const size_t kMaxDevirtTypeNameLength = 512;
    const size_t kMaxMethodSignatureLength = 2048;
    const size_t kMaxGcBoolOverrides = 32;
    const size_t kMaxGcIntOverrides = 32;
    const int kMaxThreadPoolThreadCount = 32767;

    struct GcBoolKeyEntry
    {
        const char* jsonName;
        const char* privateKey;
    };

    struct GcIntKeyEntry
    {
        const char* jsonName;
        const char* privateKey;
    };

    struct GcBoolOverride
    {
        const char* privateKey;
        bool value;
    };

    struct GcIntOverride
    {
        const char* privateKey;
        int64_t value;
    };

    const GcBoolKeyEntry kGcBoolKeyMap[] = {
        { "server", "gcServer" },
        { "concurrent", "gcConcurrent" },
        { "retainVM", "GCRetainVM" },
        { "noAffinitize", "GCNoAffinitize" },
        { "cpuGroup", "GCCpuGroup" },
        { "largePages", "GCLargePages" },
        { "conservativeGC", "gcConservative" },
        { "forceCompact", "gcForceCompact" },
        { "numaAware", "GCNumaAware" },
    };

    const GcIntKeyEntry kGcIntKeyMap[] = {
        { "gen0Size", "GCgen0size" },
        { "lohThreshold", "GCLOHThreshold" },
        { "heapCount", "GCHeapCount" },
        { "maxHeapCount", "GCMaxHeapCount" },
        { "heapAffinitizeMask", "GCHeapAffinitizeMask" },
        { "dynamicAdaptationMode", "GCDynamicAdaptationMode" },
        { "conserveMemory", "GCConserveMemory" },
        { "highMemoryPercent", "GCHighMemPercent" },
        { "gen0MaxBudget", "GCGen0MaxBudget" },
        { "gen1MaxBudget", "GCGen1MaxBudget" },
        { "heapHardLimit", "GCHeapHardLimit" },
        { "heapHardLimitPercent", "GCHeapHardLimitPercent" },
        { "regionSize", "GCRegionSize" },
        { "segmentSize", "GCSegmentSize" },
        { "latencyMode", "GCLatencyMode" },
        { "latencyLevel", "GCLatencyLevel" },
        { "compactRatio", "GCCompactRatio" },
    };

    // Parsed config key:
    //   TypePattern [":" MethodPattern ["(" ParamTypes ")"]] ["," AssemblyName]
    // TypePattern/MethodPattern may contain '*' and '?' wildcards.
    struct KeySpec
    {
        char* raw;
        char* typePattern;
        char* methodPattern;
        char* signature;
        char* assembly;
        int specificity;
        bool typeWildcard;
        bool methodWildcard;
        uint64_t typePatternHash;
        uint64_t methodPatternHash;
    };

    struct WeightEntry
    {
        KeySpec key;
        int weightMilli;
        int order;
    };

    struct WeightTable
    {
        WeightEntry* entries = nullptr;
        size_t count = 0;
        bool advanced = false;
        bool hasSignatureKeys = false;
        bool hasMethodKeys = false;
        bool hasAssemblyKeys = false;
    };

    struct JitTypeHintEntry
    {
        KeySpec key;
        bool hasTier1;
        bool tier1;
        bool hasInlineBoost;
        int inlineBoostMilli;
        int order;
    };

    struct JitMethodHintEntry
    {
        KeySpec key;
        bool hasTier1;
        bool tier1;
        bool precompile;
        bool hasInlineBoost;
        int inlineBoostMilli;
        NCBlockHint* blocks;
        size_t blockCount;
        NCDevirtHint* devirt;
        size_t devirtCount;
        int order;
    };

    struct JitTypeHintTable
    {
        JitTypeHintEntry* entries = nullptr;
        size_t count = 0;
        bool advanced = false;
        bool hasAssemblyKeys = false;
        bool hasTier1Hint = false;
        bool hasInlineBoostHint = false;
    };

    struct JitMethodHintTable
    {
        JitMethodHintEntry* entries = nullptr;
        size_t count = 0;
        bool advanced = false;
        bool hasSignatureKeys = false;
        bool hasAssemblyKeys = false;
        bool hasTier1Hint = false;
        bool hasInlineBoostHint = false;
        bool hasStaticProfileHint = false;
    };

    WeightTable s_tieringTable;
    WeightTable s_pgoTable;
    JitTypeHintTable s_jitTypeHints;
    JitMethodHintTable s_jitMethodHints;
    const char** s_precompileMethodKeys = nullptr;
    size_t s_precompileMethodKeyCount = 0;
    GcBoolOverride s_gcBoolOverrides[kMaxGcBoolOverrides];
    size_t s_gcBoolOverrideCount = 0;
    GcIntOverride s_gcIntOverrides[kMaxGcIntOverrides];
    size_t s_gcIntOverrideCount = 0;
    int s_threadPoolMinThreads = 0;
    int s_threadPoolMaxThreads = 0;
    bool s_initialized = false;
    bool s_traceEnabled = false;
    bool s_staticOptEnabled = true;
    bool s_runtimeOptEnabled = true;

    thread_local MethodDesc* t_currentJitMethod = nullptr;

    // Per-thread cache of method-independent, type-level config results. The key is
    // MethodTable* and only non-collectible type definitions are cached, so entries
    // remain valid for the process lifetime.
    const size_t kNcCachedTypeNameLength = 256;
    const size_t kNcTypeHintCacheSize = 128;

    struct NcTypeHintCacheEntry
    {
        MethodTable* methodTable;
        uint64_t typeHash;
        char typeName[kNcCachedTypeNameLength];
        int tieringTypeWeightMilli;
        int pgoTypeWeightMilli;
        int jitTypeInlineBoostMilli;
    };

    thread_local NcTypeHintCacheEntry t_typeHintCache[kNcTypeHintCacheSize];

    struct NcResolvedMethodHints
    {
        int tieringWeightMilli;
        int pgoWeightMilli;
        int inlineBoostMilli;
    };

    struct NcCurrentJitHintState
    {
        NcResolvedMethodHints hints;
        bool valid;
    };

    thread_local NcCurrentJitHintState t_currentJitHints;
    void EnsureCurrentJitHints();

    bool IsAsciiSpace(char c);
    char* DuplicateString(const char* text, size_t length);
    bool ParseKeySpec(const char* text, KeySpec* pKey);
    void FreeKeySpec(KeySpec* pKey);
    bool IsSimpleTypeKey(const KeySpec& key);

    int CompareWeightEntries(const void* a, const void* b)
    {
        const WeightEntry* ea = static_cast<const WeightEntry*>(a);
        const WeightEntry* eb = static_cast<const WeightEntry*>(b);
        int cmp = strcmp(ea->key.raw, eb->key.raw);
        if (cmp != 0)
            return cmp;
        return (ea->order < eb->order) ? -1 : (ea->order > eb->order) ? 1 : 0;
    }

    int CompareJitTypeEntries(const void* a, const void* b)
    {
        const JitTypeHintEntry* ea = static_cast<const JitTypeHintEntry*>(a);
        const JitTypeHintEntry* eb = static_cast<const JitTypeHintEntry*>(b);
        int cmp = strcmp(ea->key.raw, eb->key.raw);
        if (cmp != 0)
            return cmp;
        return (ea->order < eb->order) ? -1 : (ea->order > eb->order) ? 1 : 0;
    }

    int CompareJitMethodEntries(const void* a, const void* b)
    {
        const JitMethodHintEntry* ea = static_cast<const JitMethodHintEntry*>(a);
        const JitMethodHintEntry* eb = static_cast<const JitMethodHintEntry*>(b);
        int cmp = strcmp(ea->key.raw, eb->key.raw);
        if (cmp != 0)
            return cmp;
        return (ea->order < eb->order) ? -1 : (ea->order > eb->order) ? 1 : 0;
    }

    int CompareBlockHints(const void* a, const void* b)
    {
        const NCBlockHint* ha = static_cast<const NCBlockHint*>(a);
        const NCBlockHint* hb = static_cast<const NCBlockHint*>(b);
        return (ha->ilOffset < hb->ilOffset) ? -1 : (ha->ilOffset > hb->ilOffset) ? 1 : 0;
    }

    char* ReadConfigFile(const SString& path, size_t* pSize)
    {
        *pSize = 0;

        FILE* file = _wfopen(path.GetUnicode(), W("rb"));
        if (file == nullptr)
            return nullptr;

        if (fseek(file, 0, SEEK_END) != 0)
        {
            fclose(file);
            return nullptr;
        }

        long length = ftell(file);
        if (length < 0 || static_cast<size_t>(length) > kMaxConfigFileSize)
        {
            fclose(file);
            return nullptr;
        }

        if (fseek(file, 0, SEEK_SET) != 0)
        {
            fclose(file);
            return nullptr;
        }

        char* data = static_cast<char*>(malloc(static_cast<size_t>(length) + 1));
        if (data == nullptr)
        {
            fclose(file);
            return nullptr;
        }

        size_t read = 0;
        if (length > 0)
            read = fread(data, 1, static_cast<size_t>(length), file);
        fclose(file);

        if (read != static_cast<size_t>(length))
        {
            free(data);
            return nullptr;
        }

        data[length] = '\0';
        *pSize = static_cast<size_t>(length);
        return data;
    }

    void ParseWeightsFile(const SString& path,
                          const char* fileLabel,
                          int minMilli,
                          int maxMilli,
                          WeightTable* pTable)
    {
        size_t fileSize = 0;
        char* data = ReadConfigFile(path, &fileSize);
        if (data == nullptr)
        {
            NCProfileConfig::Trace("%s absent or unreadable; using defaults\n", fileLabel);
            return;
        }

        const char* parseData = data;
        size_t parseSize = fileSize;
        if (parseSize >= 3 &&
            static_cast<unsigned char>(parseData[0]) == 0xEF &&
            static_cast<unsigned char>(parseData[1]) == 0xBB &&
            static_cast<unsigned char>(parseData[2]) == 0xBF)
        {
            parseData += 3;
            parseSize -= 3;
        }

        rapidjson::Document doc;
        doc.Parse<rapidjson::kParseCommentsFlag>(parseData, parseSize);
        if (doc.HasParseError() || !doc.IsObject())
        {
            fprintf(stderr,
                    "NacreCraft.Runtime: ignoring malformed %s (JSON error %u at offset %u)\n",
                    fileLabel,
                    static_cast<unsigned>(doc.GetParseError()),
                    static_cast<unsigned>(doc.GetErrorOffset()));
            free(data);
            return;
        }

        const double minWeight = static_cast<double>(minMilli) / 1000.0;
        const double maxWeight = static_cast<double>(maxMilli) / 1000.0;
        size_t capacity = doc.MemberCount();
        if (capacity != 0)
        {
            WeightEntry* entries = static_cast<WeightEntry*>(malloc(sizeof(WeightEntry) * capacity));
            if (entries == nullptr)
            {
                free(data);
                return;
            }
            memset(entries, 0, sizeof(WeightEntry) * capacity);

            size_t count = 0;
            int order = 0;
            for (auto it = doc.MemberBegin(); it != doc.MemberEnd(); ++it)
            {
                const rapidjson::Value& value = it->value;
                const char* key = it->name.GetString();
                if (key == nullptr || key[0] == '\0')
                    continue;

                if (!value.IsNumber())
                {
                    fprintf(stderr,
                            "NacreCraft.Runtime: %s: ignoring non-numeric weight for entry '%s'\n",
                            fileLabel,
                            key);
                    continue;
                }

                double weight = value.GetDouble();
                if (!(weight > 0.0))
                {
                    fprintf(stderr,
                            "NacreCraft.Runtime: %s: ignoring non-positive weight for entry '%s'\n",
                            fileLabel,
                            key);
                    continue;
                }

                if (weight < minWeight)
                    weight = minWeight;
                if (weight > maxWeight)
                    weight = maxWeight;

                int weightMilli = static_cast<int>(weight * 1000.0 + 0.5);
                if (weightMilli < minMilli)
                    weightMilli = minMilli;
                if (weightMilli > maxMilli)
                    weightMilli = maxMilli;

                KeySpec parsedKey;
                if (!ParseKeySpec(key, &parsedKey))
                {
                    fprintf(stderr,
                            "NacreCraft.Runtime: %s: ignoring invalid key '%s'\n",
                            fileLabel,
                            key);
                    continue;
                }

                entries[count].key = parsedKey;
                entries[count].weightMilli = weightMilli;
                entries[count].order = order++;
                ++count;
            }

            if (count > 1)
            {
                qsort(entries, count, sizeof(WeightEntry), CompareWeightEntries);

                // Collapse duplicate key strings, keeping the last entry in the file.
                size_t unique = 0;
                for (size_t i = 0; i < count; ++i)
                {
                    if (unique > 0 && strcmp(entries[unique - 1].key.raw, entries[i].key.raw) == 0)
                    {
                        FreeKeySpec(&entries[unique - 1].key);
                        entries[unique - 1] = entries[i];
                    }
                    else
                    {
                        entries[unique++] = entries[i];
                    }
                }
                count = unique;
            }

            pTable->entries = entries;
            pTable->count = count;
            for (size_t i = 0; i < count; ++i)
            {
                if (!IsSimpleTypeKey(entries[i].key))
                    pTable->advanced = true;
                if (entries[i].key.signature != nullptr)
                    pTable->hasSignatureKeys = true;
                if (entries[i].key.methodPattern != nullptr)
                    pTable->hasMethodKeys = true;
                if (entries[i].key.assembly != nullptr)
                    pTable->hasAssemblyKeys = true;
            }
        }

        free(data);
    }

    bool IsAsciiSpace(char c)
    {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
    }

    char* DuplicateString(const char* text, size_t length)
    {
        char* copy = static_cast<char*>(malloc(length + 1));
        if (copy != nullptr)
        {
            memcpy(copy, text, length);
            copy[length] = '\0';
        }
        return copy;
    }

    char* DuplicateTrimmedString(const char* start, const char* end)
    {
        while (start < end && IsAsciiSpace(*start))
            ++start;
        while (end > start && IsAsciiSpace(end[-1]))
            --end;
        if (start == end)
            return nullptr;
        return DuplicateString(start, static_cast<size_t>(end - start));
    }

    bool ContainsWildcard(const char* text)
    {
        if (text == nullptr)
            return false;
        for (const char* p = text; *p != '\0'; ++p)
        {
            if (*p == '*' || *p == '?')
                return true;
        }
        return false;
    }

    uint64_t HashName(const char* text)
    {
        if (text == nullptr || text[0] == '\0')
            return 0;
        uint64_t hash = 1469598103934665603ULL;
        for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p != '\0'; ++p)
        {
            hash ^= *p;
            hash *= 1099511628211ULL;
        }
        return hash;
    }

    bool IsSimpleTypeKey(const KeySpec& key)
    {
        return key.methodPattern == nullptr &&
               key.signature == nullptr &&
               key.assembly == nullptr &&
               !key.typeWildcard &&
               !key.methodWildcard;
    }

    void FreeKeySpec(KeySpec* pKey)
    {
        if (pKey == nullptr)
            return;
        free(pKey->raw);
        free(pKey->typePattern);
        free(pKey->methodPattern);
        free(pKey->signature);
        free(pKey->assembly);
        memset(pKey, 0, sizeof(*pKey));
    }

    bool ParseKeySpec(const char* text, KeySpec* pKey)
    {
        if (text == nullptr || pKey == nullptr)
            return false;
        memset(pKey, 0, sizeof(*pKey));

        const char* start = text;
        const char* end = text + strlen(text);
        while (start < end && IsAsciiSpace(*start))
            ++start;
        while (end > start && IsAsciiSpace(end[-1]))
            --end;
        if (start == end)
            return false;

        pKey->raw = DuplicateString(start, static_cast<size_t>(end - start));
        if (pKey->raw == nullptr)
            return false;

        // Find a top-level comma (outside parentheses and generic argument brackets).
        // It separates an optional assembly simple name qualifier at the end.
        int parenDepth = 0;
        int angleDepth = 0;
        const char* comma = nullptr;
        for (const char* p = start; p < end; ++p)
        {
            char c = *p;
            if (c == '(')
            {
                ++parenDepth;
            }
            else if (c == ')')
            {
                if (parenDepth == 0)
                {
                    FreeKeySpec(pKey);
                    return false;
                }
                --parenDepth;
            }
            else if (c == '<')
            {
                ++angleDepth;
            }
            else if (c == '>')
            {
                if (angleDepth == 0)
                {
                    FreeKeySpec(pKey);
                    return false;
                }
                --angleDepth;
            }
            else if (c == ',' && parenDepth == 0 && angleDepth == 0)
            {
                if (comma != nullptr)
                {
                    FreeKeySpec(pKey);
                    return false;
                }
                comma = p;
            }
        }
        if (parenDepth != 0 || angleDepth != 0)
        {
            FreeKeySpec(pKey);
            return false;
        }

        const char* targetEnd = end;
        if (comma != nullptr)
        {
            const char* assemblyStart = comma + 1;
            const char* assemblyEnd = end;
            while (assemblyStart < assemblyEnd && IsAsciiSpace(*assemblyStart))
                ++assemblyStart;
            while (assemblyEnd > assemblyStart && IsAsciiSpace(assemblyEnd[-1]))
                --assemblyEnd;
            // Accept an optional .dll suffix and compare against simple assembly names.
            if (assemblyEnd - assemblyStart > 4)
            {
                const char* suffix = assemblyEnd - 4;
                if (suffix[0] == '.' &&
                    (suffix[1] == 'd' || suffix[1] == 'D') &&
                    (suffix[2] == 'l' || suffix[2] == 'L') &&
                    (suffix[3] == 'l' || suffix[3] == 'L'))
                {
                    assemblyEnd = suffix;
                }
            }
            if (assemblyStart == assemblyEnd)
            {
                FreeKeySpec(pKey);
                return false;
            }
            pKey->assembly = DuplicateString(assemblyStart, static_cast<size_t>(assemblyEnd - assemblyStart));
            if (pKey->assembly == nullptr)
            {
                FreeKeySpec(pKey);
                return false;
            }
            targetEnd = comma;
        }

        // Extract an optional parameter list: Method(Type1,Type2).
        const char* openParen = nullptr;
        for (const char* p = start; p < targetEnd; ++p)
        {
            if (*p == '(')
            {
                openParen = p;
                break;
            }
        }

        const char* methodEnd = targetEnd;
        if (openParen != nullptr)
        {
            if (targetEnd - openParen < 2 || targetEnd[-1] != ')')
            {
                FreeKeySpec(pKey);
                return false;
            }

            const char* contentStart = openParen + 1;
            const char* contentEnd = targetEnd - 1;
            char* signature = static_cast<char*>(malloc(static_cast<size_t>(contentEnd - contentStart) + 3));
            if (signature == nullptr)
            {
                FreeKeySpec(pKey);
                return false;
            }
            size_t signatureLength = 0;
            signature[signatureLength++] = '(';
            for (const char* p = contentStart; p < contentEnd; ++p)
            {
                char c = *p;
                if (c == '(' || c == ')')
                {
                    free(signature);
                    FreeKeySpec(pKey);
                    return false;
                }
                if (IsAsciiSpace(c))
                    continue;
                signature[signatureLength++] = c;
            }
            signature[signatureLength++] = ')';
            signature[signatureLength] = '\0';
            pKey->signature = signature;
            methodEnd = openParen;
        }

        // Split an optional Type:Method separator (outside generic argument brackets).
        const char* colon = nullptr;
        angleDepth = 0;
        for (const char* p = start; p < methodEnd; ++p)
        {
            char c = *p;
            if (c == '<')
                ++angleDepth;
            else if (c == '>')
            {
                if (angleDepth == 0)
                {
                    FreeKeySpec(pKey);
                    return false;
                }
                --angleDepth;
            }
            else if (c == ':' && angleDepth == 0)
            {
                if (colon != nullptr)
                {
                    FreeKeySpec(pKey);
                    return false;
                }
                colon = p;
            }
        }
        if (angleDepth != 0)
        {
            FreeKeySpec(pKey);
            return false;
        }

        const char* typeStart = start;
        const char* typeEnd = methodEnd;
        const char* methodStart = nullptr;
        const char* methodStop = nullptr;
        if (colon != nullptr)
        {
            typeEnd = colon;
            methodStart = colon + 1;
            methodStop = methodEnd;
            while (methodStart < methodStop && IsAsciiSpace(*methodStart))
                ++methodStart;
            while (methodStop > methodStart && IsAsciiSpace(methodStop[-1]))
                --methodStop;
            if (methodStart == methodStop)
            {
                FreeKeySpec(pKey);
                return false;
            }
        }

        pKey->typePattern = DuplicateTrimmedString(typeStart, typeEnd);
        if (pKey->typePattern == nullptr)
        {
            FreeKeySpec(pKey);
            return false;
        }
        if (colon != nullptr)
        {
            pKey->methodPattern = DuplicateTrimmedString(methodStart, methodStop);
            if (pKey->methodPattern == nullptr)
            {
                FreeKeySpec(pKey);
                return false;
            }
        }
        if (pKey->signature != nullptr && colon == nullptr)
        {
            FreeKeySpec(pKey);
            return false;
        }

        pKey->typeWildcard = ContainsWildcard(pKey->typePattern);
        pKey->methodWildcard = ContainsWildcard(pKey->methodPattern);
        pKey->typePatternHash = pKey->typeWildcard ? 0 : HashName(pKey->typePattern);
        pKey->methodPatternHash = (pKey->methodPattern != nullptr && !pKey->methodWildcard)
                                      ? HashName(pKey->methodPattern)
                                      : 0;
        int specificity = 0;
        if (pKey->methodPattern != nullptr)
            specificity += 16;
        if (pKey->signature != nullptr)
            specificity += 4;
        if (pKey->assembly != nullptr)
            specificity += 2;
        if (!pKey->typeWildcard && !pKey->methodWildcard)
            specificity += 1;
        pKey->specificity = specificity;
        return true;
    }

    bool EqualsIgnoreCaseAscii(const char* a, const char* b)
    {
        if (a == nullptr || b == nullptr)
            return false;
        while (*a != '\0' && *b != '\0')
        {
            char ca = *a++;
            char cb = *b++;
            if (ca >= 'A' && ca <= 'Z')
                ca = static_cast<char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z')
                cb = static_cast<char>(cb - 'A' + 'a');
            if (ca != cb)
                return false;
        }
        return *a == *b;
    }

    bool WildcardMatch(const char* pattern, const char* text)
    {
        if (pattern == nullptr || text == nullptr)
            return false;
        const char* p = pattern;
        const char* t = text;
        const char* star = nullptr;
        const char* match = nullptr;
        while (*t != '\0')
        {
            if (*p == '?' || *p == *t)
            {
                ++p;
                ++t;
            }
            else if (*p == '*')
            {
                star = p++;
                match = t;
            }
            else if (star != nullptr)
            {
                p = star + 1;
                t = ++match;
            }
            else
            {
                return false;
            }
        }
        while (*p == '*')
            ++p;
        return *p == '\0';
    }

    const rapidjson::Value* FindMemberValue(const rapidjson::Value& obj, const char* name)
    {
        auto it = obj.FindMember(name);
        return (it != obj.MemberEnd()) ? &it->value : nullptr;
    }

    bool ParseNonNegativeInt(const char* text, int* pValue)
    {
        if (text == nullptr || text[0] == '\0' || pValue == nullptr)
            return false;
        char* end = nullptr;
        long parsed = strtol(text, &end, 10);
        if (end == text || *end != '\0' || parsed < 0 || parsed > 0x7fffffffL)
            return false;
        *pValue = static_cast<int>(parsed);
        return true;
    }

    void ParseJitCommonFields(const rapidjson::Value& value,
                              const char* fileLabel,
                              const char* keyName,
                              bool* pHasTier1,
                              bool* pTier1,
                              bool* pHasInlineBoost,
                              int* pInlineBoostMilli)
    {
        *pHasTier1 = false;
        *pTier1 = false;
        *pHasInlineBoost = false;
        *pInlineBoostMilli = kDefaultWeightMilli;

        if (!value.IsObject())
        {
            fprintf(stderr, "NacreCraft.Runtime: %s: entry '%s' must be an object\n", fileLabel, keyName);
            return;
        }

        const rapidjson::Value* tier1Value = FindMemberValue(value, "tier1");
        if (tier1Value != nullptr)
        {
            if (tier1Value->IsBool())
            {
                *pHasTier1 = true;
                *pTier1 = tier1Value->GetBool();
            }
            else
            {
                fprintf(stderr, "NacreCraft.Runtime: %s: '%s'.tier1 must be a boolean\n", fileLabel, keyName);
            }
        }

        const rapidjson::Value* boostValue = FindMemberValue(value, "inlineBoost");
        if (boostValue != nullptr)
        {
            if (boostValue->IsNumber())
            {
                double boost = boostValue->GetDouble();
                if (boost > 0.0)
                {
                    const double minBoost = static_cast<double>(kInlineBoostMinMilli) / 1000.0;
                    const double maxBoost = static_cast<double>(kInlineBoostMaxMilli) / 1000.0;
                    if (boost < minBoost)
                        boost = minBoost;
                    if (boost > maxBoost)
                        boost = maxBoost;
                    int milli = static_cast<int>(boost * 1000.0 + 0.5);
                    if (milli < kInlineBoostMinMilli)
                        milli = kInlineBoostMinMilli;
                    if (milli > kInlineBoostMaxMilli)
                        milli = kInlineBoostMaxMilli;
                    *pHasInlineBoost = true;
                    *pInlineBoostMilli = milli;
                }
                else
                {
                    fprintf(stderr,
                            "NacreCraft.Runtime: %s: ignoring non-positive '%s'.inlineBoost\n",
                            fileLabel,
                            keyName);
                }
            }
            else
            {
                fprintf(stderr, "NacreCraft.Runtime: %s: '%s'.inlineBoost must be a number\n", fileLabel, keyName);
            }
        }
    }

    void FreeMethodHintContents(JitMethodHintEntry* entry)
    {
        if (entry == nullptr)
            return;
        FreeKeySpec(&entry->key);
        free(entry->blocks);
        if (entry->devirt != nullptr)
        {
            for (size_t i = 0; i < entry->devirtCount; ++i)
                free(const_cast<char*>(entry->devirt[i].typeName));
            free(entry->devirt);
        }
    }

    void SortAndDedupTypeHints(JitTypeHintEntry* entries, size_t* pCount)
    {
        size_t count = *pCount;
        if (count > 1)
        {
            qsort(entries, count, sizeof(JitTypeHintEntry), CompareJitTypeEntries);
            size_t unique = 0;
            for (size_t i = 0; i < count; ++i)
            {
                if (unique > 0 && strcmp(entries[unique - 1].key.raw, entries[i].key.raw) == 0)
                {
                    FreeKeySpec(&entries[unique - 1].key);
                    entries[unique - 1] = entries[i];
                }
                else
                {
                    entries[unique++] = entries[i];
                }
            }
            count = unique;
        }
        *pCount = count;
    }

    void SortAndDedupMethodHints(JitMethodHintEntry* entries, size_t* pCount)
    {
        size_t count = *pCount;
        if (count > 1)
        {
            qsort(entries, count, sizeof(JitMethodHintEntry), CompareJitMethodEntries);
            size_t unique = 0;
            for (size_t i = 0; i < count; ++i)
            {
                if (unique > 0 && strcmp(entries[unique - 1].key.raw, entries[i].key.raw) == 0)
                {
                    FreeMethodHintContents(&entries[unique - 1]);
                    entries[unique - 1] = entries[i];
                }
                else
                {
                    entries[unique++] = entries[i];
                }
            }
            count = unique;
        }
        *pCount = count;
    }

    void ParseJitTypeHints(const rapidjson::Value& typesObject, const char* fileLabel)
    {
        if (!typesObject.IsObject())
        {
            fprintf(stderr, "NacreCraft.Runtime: %s: 'types' must be an object\n", fileLabel);
            return;
        }

        size_t capacity = typesObject.MemberCount();
        if (capacity == 0)
            return;
        if (capacity > kMaxTypeHints)
        {
            fprintf(stderr, "NacreCraft.Runtime: %s: too many type entries (%u)\n", fileLabel, static_cast<unsigned>(capacity));
            return;
        }

        JitTypeHintEntry* entries = static_cast<JitTypeHintEntry*>(malloc(sizeof(JitTypeHintEntry) * capacity));
        if (entries == nullptr)
            return;

        size_t count = 0;
        int order = 0;
        for (auto it = typesObject.MemberBegin(); it != typesObject.MemberEnd(); ++it)
        {
            const char* key = it->name.GetString();
            if (key == nullptr || key[0] == '\0')
                continue;

            bool hasTier1 = false;
            bool tier1 = false;
            bool hasInlineBoost = false;
            int inlineBoostMilli = kDefaultWeightMilli;
            ParseJitCommonFields(it->value, fileLabel, key, &hasTier1, &tier1, &hasInlineBoost, &inlineBoostMilli);
            if (!hasTier1 && !hasInlineBoost)
                continue;

            KeySpec parsedKey;
            if (!ParseKeySpec(key, &parsedKey))
            {
                fprintf(stderr, "NacreCraft.Runtime: %s: ignoring invalid type key '%s'\n", fileLabel, key);
                continue;
            }
            if (parsedKey.methodPattern != nullptr || parsedKey.signature != nullptr)
            {
                fprintf(stderr,
                        "NacreCraft.Runtime: %s: type entry '%s' must not name a method; use 'methods'\n",
                        fileLabel,
                        key);
                FreeKeySpec(&parsedKey);
                continue;
            }

            JitTypeHintEntry& entry = entries[count];
            entry.key = parsedKey;
            entry.hasTier1 = hasTier1;
            entry.tier1 = tier1;
            entry.hasInlineBoost = hasInlineBoost;
            entry.inlineBoostMilli = inlineBoostMilli;
            entry.order = order++;
            ++count;
        }

        SortAndDedupTypeHints(entries, &count);
        s_jitTypeHints.entries = entries;
        s_jitTypeHints.count = count;
        s_jitTypeHints.advanced = false;
        s_jitTypeHints.hasAssemblyKeys = false;
        s_jitTypeHints.hasTier1Hint = false;
        s_jitTypeHints.hasInlineBoostHint = false;
        for (size_t i = 0; i < count; ++i)
        {
            if (entries[i].key.assembly != nullptr || entries[i].key.typeWildcard)
                s_jitTypeHints.advanced = true;
            if (entries[i].key.assembly != nullptr)
                s_jitTypeHints.hasAssemblyKeys = true;
            if (entries[i].hasTier1)
                s_jitTypeHints.hasTier1Hint = true;
            if (entries[i].hasInlineBoost)
                s_jitTypeHints.hasInlineBoostHint = true;
        }
    }

    void ParseJitMethodHints(const rapidjson::Value& methodsObject, const char* fileLabel)
    {
        if (!methodsObject.IsObject())
        {
            fprintf(stderr, "NacreCraft.Runtime: %s: 'methods' must be an object\n", fileLabel);
            return;
        }

        size_t capacity = methodsObject.MemberCount();
        if (capacity == 0)
            return;
        if (capacity > kMaxMethodHints)
        {
            fprintf(stderr,
                    "NacreCraft.Runtime: %s: too many method entries (%u)\n",
                    fileLabel,
                    static_cast<unsigned>(capacity));
            return;
        }

        JitMethodHintEntry* entries = static_cast<JitMethodHintEntry*>(malloc(sizeof(JitMethodHintEntry) * capacity));
        if (entries == nullptr)
            return;
        memset(entries, 0, sizeof(JitMethodHintEntry) * capacity);

        size_t count = 0;
        int order = 0;
        for (auto it = methodsObject.MemberBegin(); it != methodsObject.MemberEnd(); ++it)
        {
            const char* key = it->name.GetString();
            if (key == nullptr || key[0] == '\0')
                continue;

            bool hasTier1 = false;
            bool tier1 = false;
            bool hasInlineBoost = false;
            int inlineBoostMilli = kDefaultWeightMilli;
            ParseJitCommonFields(it->value, fileLabel, key, &hasTier1, &tier1, &hasInlineBoost, &inlineBoostMilli);

            bool precompile = false;
            const rapidjson::Value* precompileValue = it->value.IsObject() ? FindMemberValue(it->value, "precompile") : nullptr;
            if (precompileValue != nullptr)
            {
                if (precompileValue->IsBool())
                {
                    precompile = precompileValue->GetBool();
                }
                else
                {
                    fprintf(stderr, "NacreCraft.Runtime: %s: '%s'.precompile must be a boolean\n", fileLabel, key);
                }
            }

            NCBlockHint* blocks = nullptr;
            size_t blockCount = 0;
            NCDevirtHint* devirt = nullptr;
            size_t devirtCount = 0;

            if (it->value.IsObject())
            {
                const rapidjson::Value* blocksValue = FindMemberValue(it->value, "blocks");
                if (blocksValue != nullptr)
                {
                    if (!blocksValue->IsObject())
                    {
                        fprintf(stderr,
                                "NacreCraft.Runtime: %s: '%s'.blocks must be an object\n",
                                fileLabel,
                                key);
                    }
                    else if (blocksValue->MemberCount() > 0)
                    {
                        blocks = static_cast<NCBlockHint*>(malloc(sizeof(NCBlockHint) * blocksValue->MemberCount()));
                        if (blocks != nullptr)
                        {
                            for (auto bit = blocksValue->MemberBegin(); bit != blocksValue->MemberEnd(); ++bit)
                            {
                                int ilOffset = 0;
                                const char* offsetText = bit->name.GetString();
                                if (!ParseNonNegativeInt(offsetText, &ilOffset))
                                {
                                    fprintf(stderr,
                                            "NacreCraft.Runtime: %s: '%s'.blocks has invalid IL offset '%s'\n",
                                            fileLabel,
                                            key,
                                            offsetText);
                                    continue;
                                }

                                if (!bit->value.IsNumber())
                                {
                                    fprintf(stderr,
                                            "NacreCraft.Runtime: %s: '%s'.blocks['%s'] must be a number\n",
                                            fileLabel,
                                            key,
                                            offsetText);
                                    continue;
                                }

                                double weight = bit->value.GetDouble();
                                if (!(weight > 0.0))
                                {
                                    fprintf(stderr,
                                            "NacreCraft.Runtime: %s: '%s'.blocks['%s'] must be positive\n",
                                            fileLabel,
                                            key,
                                            offsetText);
                                    continue;
                                }

                                const double maxWeight = 4294967295.0;
                                if (weight > maxWeight)
                                    weight = maxWeight;
                                unsigned int weightValue = static_cast<unsigned int>(weight + 0.5);
                                if (weightValue == 0)
                                    weightValue = 1;

                                if (blockCount >= kMaxBlockHintsPerMethod)
                                {
                                    fprintf(stderr,
                                            "NacreCraft.Runtime: %s: '%s'.blocks exceeds %u entries; remaining entries ignored\n",
                                            fileLabel,
                                            key,
                                            static_cast<unsigned>(kMaxBlockHintsPerMethod));
                                    break;
                                }

                                blocks[blockCount].ilOffset = ilOffset;
                                blocks[blockCount].weight = weightValue;
                                ++blockCount;
                            }

                            if (blockCount > 1)
                                qsort(blocks, blockCount, sizeof(NCBlockHint), CompareBlockHints);
                            if (blockCount == 0)
                            {
                                free(blocks);
                                blocks = nullptr;
                            }
                        }
                    }
                }

                const rapidjson::Value* devirtValue = FindMemberValue(it->value, "devirt");
                if (devirtValue != nullptr)
                {
                    if (!devirtValue->IsObject())
                    {
                        fprintf(stderr,
                                "NacreCraft.Runtime: %s: '%s'.devirt must be an object\n",
                                fileLabel,
                                key);
                    }
                    else if (devirtValue->MemberCount() > 0)
                    {
                        devirt = static_cast<NCDevirtHint*>(malloc(sizeof(NCDevirtHint) * devirtValue->MemberCount()));
                        if (devirt != nullptr)
                        {
                            for (auto dit = devirtValue->MemberBegin(); dit != devirtValue->MemberEnd(); ++dit)
                            {
                                int ilOffset = 0;
                                const char* offsetText = dit->name.GetString();
                                if (!ParseNonNegativeInt(offsetText, &ilOffset))
                                {
                                    fprintf(stderr,
                                            "NacreCraft.Runtime: %s: '%s'.devirt has invalid IL offset '%s'\n",
                                            fileLabel,
                                            key,
                                            offsetText);
                                    continue;
                                }

                                if (!dit->value.IsString())
                                {
                                    fprintf(stderr,
                                            "NacreCraft.Runtime: %s: '%s'.devirt['%s'] must be an assembly-qualified type name string\n",
                                            fileLabel,
                                            key,
                                            offsetText);
                                    continue;
                                }

                                if (dit->value.GetStringLength() == 0 ||
                                    dit->value.GetStringLength() > kMaxDevirtTypeNameLength)
                                {
                                    fprintf(stderr,
                                            "NacreCraft.Runtime: %s: '%s'.devirt['%s'] type name length is invalid\n",
                                            fileLabel,
                                            key,
                                            offsetText);
                                    continue;
                                }

                                if (devirtCount >= kMaxDevirtHintsPerMethod)
                                {
                                    fprintf(stderr,
                                            "NacreCraft.Runtime: %s: '%s'.devirt exceeds %u entries; remaining entries ignored\n",
                                            fileLabel,
                                            key,
                                            static_cast<unsigned>(kMaxDevirtHintsPerMethod));
                                    break;
                                }

                                char* typeNameCopy = DuplicateString(dit->value.GetString(), dit->value.GetStringLength());
                                if (typeNameCopy == nullptr)
                                    continue;

                                devirt[devirtCount].ilOffset = ilOffset;
                                devirt[devirtCount].likelihood = 100;
                                devirt[devirtCount].typeName = typeNameCopy;
                                ++devirtCount;
                            }

                            if (devirtCount == 0)
                            {
                                free(devirt);
                                devirt = nullptr;
                            }
                        }
                    }
                }
            }

            if (!hasTier1 && !hasInlineBoost && !precompile && blockCount == 0 && devirtCount == 0)
                continue;

            KeySpec parsedKey;
            if (!ParseKeySpec(key, &parsedKey))
            {
                fprintf(stderr, "NacreCraft.Runtime: %s: ignoring invalid method key '%s'\n", fileLabel, key);
                for (size_t i = 0; i < devirtCount; ++i)
                    free(const_cast<char*>(devirt[i].typeName));
                free(devirt);
                free(blocks);
                continue;
            }
            if (parsedKey.methodPattern == nullptr)
            {
                fprintf(stderr,
                        "NacreCraft.Runtime: %s: method entry '%s' must use 'Type:Method'\n",
                        fileLabel,
                        key);
                FreeKeySpec(&parsedKey);
                for (size_t i = 0; i < devirtCount; ++i)
                    free(const_cast<char*>(devirt[i].typeName));
                free(devirt);
                free(blocks);
                continue;
            }

            JitMethodHintEntry& entry = entries[count];
            entry.key = parsedKey;
            entry.hasTier1 = hasTier1;
            entry.tier1 = tier1;
            entry.precompile = precompile;
            entry.hasInlineBoost = hasInlineBoost;
            entry.inlineBoostMilli = inlineBoostMilli;
            entry.blocks = blocks;
            entry.blockCount = blockCount;
            entry.devirt = devirt;
            entry.devirtCount = devirtCount;
            entry.order = order++;
            ++count;
        }

        SortAndDedupMethodHints(entries, &count);
        s_jitMethodHints.entries = entries;
        s_jitMethodHints.count = count;
        s_jitMethodHints.advanced = false;
        s_jitMethodHints.hasSignatureKeys = false;
        s_jitMethodHints.hasAssemblyKeys = false;
        s_jitMethodHints.hasTier1Hint = false;
        s_jitMethodHints.hasInlineBoostHint = false;
        s_jitMethodHints.hasStaticProfileHint = false;
        for (size_t i = 0; i < count; ++i)
        {
            const KeySpec& key = entries[i].key;
            if (key.assembly != nullptr || key.typeWildcard || key.methodWildcard || key.signature != nullptr)
                s_jitMethodHints.advanced = true;
            if (key.signature != nullptr)
                s_jitMethodHints.hasSignatureKeys = true;
            if (key.assembly != nullptr)
                s_jitMethodHints.hasAssemblyKeys = true;
            if (entries[i].hasTier1)
                s_jitMethodHints.hasTier1Hint = true;
            if (entries[i].hasInlineBoost)
                s_jitMethodHints.hasInlineBoostHint = true;
            if (entries[i].blockCount != 0 || entries[i].devirtCount != 0)
                s_jitMethodHints.hasStaticProfileHint = true;
        }

        size_t precompileCount = 0;
        for (size_t i = 0; i < count; ++i)
        {
            if (entries[i].precompile && entries[i].key.raw != nullptr)
                ++precompileCount;
        }
        if (precompileCount > 0)
        {
            const char** keys = static_cast<const char**>(malloc(sizeof(const char*) * precompileCount));
            if (keys != nullptr)
            {
                size_t keyIndex = 0;
                for (size_t i = 0; i < count; ++i)
                {
                    if (entries[i].precompile && entries[i].key.raw != nullptr)
                        keys[keyIndex++] = entries[i].key.raw;
                }
                s_precompileMethodKeys = keys;
                s_precompileMethodKeyCount = keyIndex;
            }
        }
    }

    void ParseJitHintsFile(const SString& path)
    {
        const char* fileLabel = "nacre-jit.json";
        size_t fileSize = 0;
        char* data = ReadConfigFile(path, &fileSize);
        if (data == nullptr)
        {
            NCProfileConfig::Trace("%s absent or unreadable; using defaults\n", fileLabel);
            return;
        }

        const char* parseData = data;
        size_t parseSize = fileSize;
        if (parseSize >= 3 &&
            static_cast<unsigned char>(parseData[0]) == 0xEF &&
            static_cast<unsigned char>(parseData[1]) == 0xBB &&
            static_cast<unsigned char>(parseData[2]) == 0xBF)
        {
            parseData += 3;
            parseSize -= 3;
        }

        rapidjson::Document doc;
        doc.Parse<rapidjson::kParseCommentsFlag>(parseData, parseSize);
        if (doc.HasParseError() || !doc.IsObject())
        {
            fprintf(stderr,
                    "NacreCraft.Runtime: ignoring malformed %s (JSON error %u at offset %u)\n",
                    fileLabel,
                    static_cast<unsigned>(doc.GetParseError()),
                    static_cast<unsigned>(doc.GetErrorOffset()));
            free(data);
            return;
        }

        const rapidjson::Value* typesValue = FindMemberValue(doc, "types");
        if (typesValue != nullptr)
            ParseJitTypeHints(*typesValue, fileLabel);

        const rapidjson::Value* methodsValue = FindMemberValue(doc, "methods");
        if (methodsValue != nullptr)
            ParseJitMethodHints(*methodsValue, fileLabel);

        free(data);
    }

    bool IsEnvDisabled(const char* value)
    {
        return value != nullptr &&
               (strcmp(value, "0") == 0 || strcmp(value, "false") == 0 ||
                strcmp(value, "FALSE") == 0 || strcmp(value, "off") == 0);
    }

    const char* LookupGcBoolPrivateKey(const char* jsonName)
    {
        if (jsonName == nullptr)
            return nullptr;
        for (size_t i = 0; i < sizeof(kGcBoolKeyMap) / sizeof(kGcBoolKeyMap[0]); ++i)
        {
            if (strcmp(kGcBoolKeyMap[i].jsonName, jsonName) == 0)
                return kGcBoolKeyMap[i].privateKey;
        }
        return nullptr;
    }

    const char* LookupGcIntPrivateKey(const char* jsonName)
    {
        if (jsonName == nullptr)
            return nullptr;
        for (size_t i = 0; i < sizeof(kGcIntKeyMap) / sizeof(kGcIntKeyMap[0]); ++i)
        {
            if (strcmp(kGcIntKeyMap[i].jsonName, jsonName) == 0)
                return kGcIntKeyMap[i].privateKey;
        }
        return nullptr;
    }

    void StoreGcBoolOverride(const char* privateKey, bool value)
    {
        for (size_t i = 0; i < s_gcBoolOverrideCount; ++i)
        {
            if (strcmp(s_gcBoolOverrides[i].privateKey, privateKey) == 0)
            {
                s_gcBoolOverrides[i].value = value;
                return;
            }
        }
        if (s_gcBoolOverrideCount < kMaxGcBoolOverrides)
        {
            s_gcBoolOverrides[s_gcBoolOverrideCount].privateKey = privateKey;
            s_gcBoolOverrides[s_gcBoolOverrideCount].value = value;
            ++s_gcBoolOverrideCount;
        }
    }

    void StoreGcIntOverride(const char* privateKey, int64_t value)
    {
        for (size_t i = 0; i < s_gcIntOverrideCount; ++i)
        {
            if (strcmp(s_gcIntOverrides[i].privateKey, privateKey) == 0)
            {
                s_gcIntOverrides[i].value = value;
                return;
            }
        }
        if (s_gcIntOverrideCount < kMaxGcIntOverrides)
        {
            s_gcIntOverrides[s_gcIntOverrideCount].privateKey = privateKey;
            s_gcIntOverrides[s_gcIntOverrideCount].value = value;
            ++s_gcIntOverrideCount;
        }
    }

    bool TryGetJsonInt64(const rapidjson::Value& value, int64_t* result)
    {
        if (value.IsInt64())
        {
            *result = value.GetInt64();
            return true;
        }
        if (value.IsUint64())
        {
            uint64_t raw = value.GetUint64();
            if (raw <= static_cast<uint64_t>(INT64_MAX))
            {
                *result = static_cast<int64_t>(raw);
                return true;
            }
        }
        return false;
    }

    void ParseRuntimePresetFile(const SString& path)
    {
        const char* fileLabel = "nacre-runtime.json";
        size_t fileSize = 0;
        char* data = ReadConfigFile(path, &fileSize);
        if (data == nullptr)
        {
            NCProfileConfig::Trace("%s absent or unreadable; using defaults\n", fileLabel);
            return;
        }

        const char* parseData = data;
        size_t parseSize = fileSize;
        if (parseSize >= 3 &&
            static_cast<unsigned char>(parseData[0]) == 0xEF &&
            static_cast<unsigned char>(parseData[1]) == 0xBB &&
            static_cast<unsigned char>(parseData[2]) == 0xBF)
        {
            parseData += 3;
            parseSize -= 3;
        }

        rapidjson::Document doc;
        doc.Parse<rapidjson::kParseCommentsFlag>(parseData, parseSize);
        if (doc.HasParseError() || !doc.IsObject())
        {
            fprintf(stderr,
                    "NacreCraft.Runtime: ignoring malformed %s (JSON error %u at offset %u)\n",
                    fileLabel,
                    static_cast<unsigned>(doc.GetParseError()),
                    static_cast<unsigned>(doc.GetErrorOffset()));
            free(data);
            return;
        }

        const rapidjson::Value* gcValue = FindMemberValue(doc, "gc");
        if (gcValue != nullptr)
        {
            if (!gcValue->IsObject())
            {
                fprintf(stderr, "NacreCraft.Runtime: %s: 'gc' must be an object\n", fileLabel);
            }
            else
            {
                for (auto it = gcValue->MemberBegin(); it != gcValue->MemberEnd(); ++it)
                {
                    const char* key = it->name.GetString();
                    if (key == nullptr || key[0] == '\0')
                        continue;

                    const char* privateKey = LookupGcBoolPrivateKey(key);
                    if (privateKey != nullptr)
                    {
                        if (!it->value.IsBool())
                        {
                            fprintf(stderr, "NacreCraft.Runtime: %s: gc.%s must be a boolean\n", fileLabel, key);
                            continue;
                        }
                        StoreGcBoolOverride(privateKey, it->value.GetBool());
                        continue;
                    }

                    privateKey = LookupGcIntPrivateKey(key);
                    if (privateKey != nullptr)
                    {
                        int64_t intValue = 0;
                        if (!TryGetJsonInt64(it->value, &intValue))
                        {
                            fprintf(stderr, "NacreCraft.Runtime: %s: gc.%s must be an integer\n", fileLabel, key);
                            continue;
                        }
                        StoreGcIntOverride(privateKey, intValue);
                        continue;
                    }

                    fprintf(stderr, "NacreCraft.Runtime: %s: ignoring unknown gc field '%s'\n", fileLabel, key);
                }
            }
        }

        const rapidjson::Value* threadPoolValue = FindMemberValue(doc, "threadPool");
        if (threadPoolValue != nullptr)
        {
            if (!threadPoolValue->IsObject())
            {
                fprintf(stderr, "NacreCraft.Runtime: %s: 'threadPool' must be an object\n", fileLabel);
            }
            else
            {
                for (auto it = threadPoolValue->MemberBegin(); it != threadPoolValue->MemberEnd(); ++it)
                {
                    const char* key = it->name.GetString();
                    if (key == nullptr || key[0] == '\0')
                        continue;

                    bool isMin;
                    if (strcmp(key, "minThreads") == 0)
                        isMin = true;
                    else if (strcmp(key, "maxThreads") == 0)
                        isMin = false;
                    else
                    {
                        fprintf(stderr, "NacreCraft.Runtime: %s: ignoring unknown threadPool field '%s'\n", fileLabel, key);
                        continue;
                    }

                    int64_t intValue = 0;
                    if (!TryGetJsonInt64(it->value, &intValue))
                    {
                        fprintf(stderr, "NacreCraft.Runtime: %s: threadPool.%s must be an integer\n", fileLabel, key);
                        continue;
                    }
                    if (intValue != 0 && (intValue < 1 || intValue > kMaxThreadPoolThreadCount))
                    {
                        fprintf(stderr, "NacreCraft.Runtime: %s: threadPool.%s must be in [1, %d] or 0 to disable\n",
                                fileLabel, key, kMaxThreadPoolThreadCount);
                        continue;
                    }
                    if (isMin)
                        s_threadPoolMinThreads = static_cast<int>(intValue);
                    else
                        s_threadPoolMaxThreads = static_cast<int>(intValue);
                }
            }
        }

        if (s_threadPoolMinThreads > 0 && s_threadPoolMaxThreads > 0 &&
            s_threadPoolMaxThreads < s_threadPoolMinThreads)
        {
            fprintf(stderr,
                    "NacreCraft.Runtime: %s: threadPool.maxThreads (%d) is less than minThreads (%d); ignoring maxThreads\n",
                    fileLabel, s_threadPoolMaxThreads, s_threadPoolMinThreads);
            s_threadPoolMaxThreads = 0;
        }

        free(data);
    }
} // namespace

void NCProfileConfig::Initialize()
{
    if (s_initialized)
        return;
    s_initialized = true;

    const char* traceEnv = getenv("NC_PROFILE_TRACE");
    s_traceEnabled = (traceEnv != nullptr && traceEnv[0] != '\0' && strcmp(traceEnv, "0") != 0);

    const char* staticOptEnv = getenv("NC_STATIC_OPT");
    if (IsEnvDisabled(staticOptEnv))
    {
        s_staticOptEnabled = false;
    }

    const char* runtimeOptEnv = getenv("NC_RUNTIME_OPT");
    if (IsEnvDisabled(runtimeOptEnv))
    {
        s_runtimeOptEnabled = false;
    }

    StackSString basePath;
    bool haveBase = false;

    const char* configDirEnv = getenv("NC_CONFIG_DIR");
    if (configDirEnv != nullptr && configDirEnv[0] != '\0')
    {
        basePath.SetUTF8(configDirEnv);
        haveBase = basePath.GetCount() != 0;
        if (haveBase)
            Trace("using config directory from NC_CONFIG_DIR\n");
    }

    if (!haveBase)
    {
        SString appBase;
        if (HostInformation::GetProperty("APP_CONTEXT_BASE_DIRECTORY", appBase) && appBase.GetCount() != 0)
        {
            basePath.Set(appBase.GetUnicode());
            haveBase = basePath.GetCount() != 0;
        }
    }

    if (!haveBase)
    {
        PathString exePath;
        if (WszGetModuleFileName(NULL, exePath) != 0 && exePath.GetCount() != 0)
        {
            SString::Iterator lastSep = exePath.End();
            bool foundSeparator = false;
            for (SString::Iterator it = exePath.Begin(); it != exePath.End(); ++it)
            {
                WCHAR c = *it;
                if (c == static_cast<WCHAR>('/') || c == static_cast<WCHAR>('\\'))
                {
                    lastSep = it;
                    foundSeparator = true;
                }
            }
            if (foundSeparator)
                exePath.Truncate(lastSep);
            if (exePath.GetCount() != 0)
            {
                basePath.Set(exePath.GetUnicode());
                haveBase = true;
                Trace("APP_CONTEXT_BASE_DIRECTORY unavailable; using executable directory for profile config\n");
            }
        }
    }

    if (!haveBase)
    {
        Trace("config directory unavailable; profile config disabled\n");
        return;
    }

    WCHAR lastChar = basePath.GetUnicode()[basePath.GetCount() - 1];
    if (lastChar != static_cast<WCHAR>('/') && lastChar != static_cast<WCHAR>('\\'))
        basePath.Append(W("/"));

    StackSString path;
    path.Set(basePath.GetUnicode());
    path.Append(W("nacre-tiering.json"));
    ParseWeightsFile(path, "nacre-tiering.json", kTierMinMilli, kTierMaxMilli, &s_tieringTable);

    path.Set(basePath.GetUnicode());
    path.Append(W("nacre-pgo.json"));
    ParseWeightsFile(path, "nacre-pgo.json", kPgoMinMilli, kPgoMaxMilli, &s_pgoTable);

    if (s_staticOptEnabled)
    {
        path.Set(basePath.GetUnicode());
        path.Append(W("nacre-jit.json"));
        ParseJitHintsFile(path);
    }
    else
    {
        Trace("static JIT optimizations disabled (NC_STATIC_OPT=0)\n");
    }

    if (s_runtimeOptEnabled)
    {
        path.Set(basePath.GetUnicode());
        path.Append(W("nacre-runtime.json"));
        ParseRuntimePresetFile(path);
    }
    else
    {
        Trace("runtime presets disabled (NC_RUNTIME_OPT=0)\n");
    }

    size_t tieringFastCount = 0;
    for (size_t i = 0; i < s_tieringTable.count; ++i)
    {
        if (s_tieringTable.entries[i].weightMilli > kDefaultWeightMilli)
            ++tieringFastCount;
    }

    Trace("loaded tiering=%u entries pgo=%u entries jitTypes=%u jitMethods=%u precompile=%u tieringFast=%u staticOpt=%d gcBool=%u gcInt=%u tpMin=%d tpMax=%d runtimeOpt=%d\n",
          static_cast<unsigned>(s_tieringTable.count),
          static_cast<unsigned>(s_pgoTable.count),
          static_cast<unsigned>(s_jitTypeHints.count),
          static_cast<unsigned>(s_jitMethodHints.count),
          static_cast<unsigned>(s_precompileMethodKeyCount),
          static_cast<unsigned>(tieringFastCount),
          s_staticOptEnabled ? 1 : 0,
          static_cast<unsigned>(s_gcBoolOverrideCount),
          static_cast<unsigned>(s_gcIntOverrideCount),
          s_threadPoolMinThreads,
          s_threadPoolMaxThreads,
          s_runtimeOptEnabled ? 1 : 0);
}

bool NCProfileConfig::HasTieringWeights()
{
    return s_tieringTable.count != 0;
}

bool NCProfileConfig::HasPgoWeights()
{
    return s_pgoTable.count != 0;
}

MethodDesc* NCProfileConfig::SetCurrentJitMethod(MethodDesc* pMethodDesc)
{
    MethodDesc* previous = t_currentJitMethod;
    t_currentJitMethod = pMethodDesc;
    t_currentJitHints.valid = false;
    return previous;
}

MethodDesc* NCProfileConfig::GetCurrentJitMethod()
{
    return t_currentJitMethod;
}

int NCProfileConfig::GetCurrentJitTierWeightMilli()
{
    EnsureCurrentJitHints();
    int weightMilli = t_currentJitHints.hints.tieringWeightMilli;
    return (weightMilli > 0) ? weightMilli : kDefaultWeightMilli;
}

int NCProfileConfig::GetCurrentJitPgoWeightMilli()
{
    EnsureCurrentJitHints();
    int weightMilli = t_currentJitHints.hints.pgoWeightMilli;
    return (weightMilli > 0) ? weightMilli : kDefaultWeightMilli;
}

int NCProfileConfig::GetCurrentJitInlineBoostMilli()
{
    EnsureCurrentJitHints();
    return t_currentJitHints.hints.inlineBoostMilli;
}

bool NCProfileConfig::TraceEnabled()
{
    return s_traceEnabled;
}

bool NCProfileConfig::GetCanonicalTypeName(MethodDesc* pMethodDesc, char* buffer, size_t bufferSize)
{
    WRAPPER_NO_CONTRACT;

    if (pMethodDesc == nullptr || buffer == nullptr || bufferSize == 0)
        return false;
    buffer[0] = '\0';

    if (pMethodDesc->IsDynamicMethod())
        return false;

    MethodTable* pMethodTable = pMethodDesc->GetMethodTable();
    if (pMethodTable == nullptr || pMethodTable->GetModule() == nullptr)
        return false;

    mdTypeDef typeDef = pMethodTable->GetCl();
    if (TypeFromToken(typeDef) != mdtTypeDef || RidFromToken(typeDef) == 0)
        return false;

    IMDInternalImport* pImport = pMethodTable->GetMDImport();
    if (pImport == nullptr)
        return false;

    mdTypeDef chain[32];
    size_t depth = 0;
    mdTypeDef current = typeDef;
    while (true)
    {
        if (depth >= (sizeof(chain) / sizeof(chain[0])))
            return false;
        chain[depth++] = current;

        DWORD attributes = 0;
        if (FAILED(pImport->GetTypeDefProps(current, &attributes, NULL)))
            return false;
        if (!IsTdNested(attributes))
            break;

        mdTypeDef enclosing = 0;
        if (FAILED(pImport->GetNestedClassProps(current, &enclosing)))
            return false;
        current = enclosing;
    }

    size_t pos = 0;
    auto appendPart = [&](const char* text) -> bool
    {
        if (text == nullptr || text[0] == '\0')
            return true;
        size_t length = strlen(text);
        if (pos + length >= bufferSize)
            return false;
        memcpy(buffer + pos, text, length);
        pos += length;
        buffer[pos] = '\0';
        return true;
    };
    auto appendChar = [&](char c) -> bool
    {
        if (pos + 1 >= bufferSize)
            return false;
        buffer[pos++] = c;
        buffer[pos] = '\0';
        return true;
    };

    // chain[0] is the innermost type, chain[depth - 1] is the outermost type.
    for (size_t i = depth; i > 0; --i)
    {
        mdTypeDef td = chain[i - 1];
        LPCUTF8 name = nullptr;
        LPCUTF8 nameSpace = nullptr;
        if (FAILED(pImport->GetNameOfTypeDef(td, &name, &nameSpace)) || name == nullptr || name[0] == '\0')
            return false;

        if (i == depth)
        {
            if (nameSpace != nullptr && nameSpace[0] != '\0')
            {
                if (!appendPart(nameSpace) || !appendChar('.'))
                    return false;
            }
        }
        else
        {
            if (!appendChar('+'))
                return false;
        }

        if (!appendPart(name))
            return false;
    }

    return pos != 0;
}

bool NCProfileConfig::GetCanonicalMethodName(MethodDesc* pMethodDesc, char* buffer, size_t bufferSize)
{
    WRAPPER_NO_CONTRACT;

    if (pMethodDesc == nullptr || buffer == nullptr || bufferSize == 0)
        return false;
    buffer[0] = '\0';

    if (!GetCanonicalTypeName(pMethodDesc, buffer, bufferSize))
        return false;

    size_t typeLength = strlen(buffer);
    const char* methodName = pMethodDesc->GetName();
    if (methodName == nullptr || methodName[0] == '\0')
        return false;

    size_t methodLength = strlen(methodName);
    if (typeLength + 1 + methodLength >= bufferSize)
        return false;

    buffer[typeLength] = ':';
    memcpy(buffer + typeLength + 1, methodName, methodLength);
    buffer[typeLength + 1 + methodLength] = '\0';
    return true;
}

namespace
{
    struct SigNameWriter
    {
        char* buffer;
        size_t bufferSize;
        size_t pos;
    };

    bool SigAppend(SigNameWriter& writer, const char* text)
    {
        if (text == nullptr)
            return true;
        size_t length = strlen(text);
        if (writer.pos + length >= writer.bufferSize)
            return false;
        memcpy(writer.buffer + writer.pos, text, length);
        writer.pos += length;
        writer.buffer[writer.pos] = '\0';
        return true;
    }

    bool SigAppendChar(SigNameWriter& writer, char c)
    {
        if (writer.pos + 1 >= writer.bufferSize)
            return false;
        writer.buffer[writer.pos++] = c;
        writer.buffer[writer.pos] = '\0';
        return true;
    }

    bool SigAppendUInt(SigNameWriter& writer, unsigned int value)
    {
        char tmp[16];
        int length = snprintf(tmp, sizeof(tmp), "%u", value);
        if (length <= 0 || static_cast<size_t>(length) >= sizeof(tmp))
            return false;
        return SigAppend(writer, tmp);
    }

    bool AppendSigTypeDefOrRefName(IMDInternalImport* pImport, mdToken token, SigNameWriter& writer)
    {
        if (pImport == nullptr)
            return false;
        if (TypeFromToken(token) == mdtTypeDef)
        {
            mdTypeDef chain[32];
            size_t depth = 0;
            mdTypeDef current = token;
            while (true)
            {
                if (depth >= sizeof(chain) / sizeof(chain[0]))
                    return false;
                chain[depth++] = current;
                DWORD attributes = 0;
                if (FAILED(pImport->GetTypeDefProps(current, &attributes, NULL)))
                    return false;
                if (!IsTdNested(attributes))
                    break;
                mdTypeDef enclosing = 0;
                if (FAILED(pImport->GetNestedClassProps(current, &enclosing)))
                    return false;
                current = enclosing;
            }
            for (size_t i = depth; i > 0; --i)
            {
                LPCUTF8 name = nullptr;
                LPCUTF8 nameSpace = nullptr;
                if (FAILED(pImport->GetNameOfTypeDef(chain[i - 1], &name, &nameSpace)) ||
                    name == nullptr || name[0] == '\0')
                {
                    return false;
                }
                if (i == depth)
                {
                    if (nameSpace != nullptr && nameSpace[0] != '\0')
                    {
                        if (!SigAppend(writer, nameSpace) || !SigAppendChar(writer, '.'))
                            return false;
                    }
                }
                else if (!SigAppendChar(writer, '+'))
                {
                    return false;
                }
                if (!SigAppend(writer, name))
                    return false;
            }
            return true;
        }
        if (TypeFromToken(token) == mdtTypeRef)
        {
            mdTypeRef chain[32];
            size_t depth = 1;
            chain[0] = token;
            mdTypeRef current = token;
            while (depth < sizeof(chain) / sizeof(chain[0]))
            {
                mdToken scope = mdTokenNil;
                if (FAILED(pImport->GetResolutionScopeOfTypeRef(current, &scope)))
                    break;
                if (TypeFromToken(scope) != mdtTypeRef)
                    break;
                current = scope;
                chain[depth++] = current;
            }
            for (size_t i = depth; i > 0; --i)
            {
                LPCUTF8 name = nullptr;
                LPCUTF8 nameSpace = nullptr;
                if (FAILED(pImport->GetNameOfTypeRef(chain[i - 1], &nameSpace, &name)) ||
                    name == nullptr || name[0] == '\0')
                {
                    return false;
                }
                if (i == depth)
                {
                    if (nameSpace != nullptr && nameSpace[0] != '\0')
                    {
                        if (!SigAppend(writer, nameSpace) || !SigAppendChar(writer, '.'))
                            return false;
                    }
                }
                else if (!SigAppendChar(writer, '+'))
                {
                    return false;
                }
                if (!SigAppend(writer, name))
                    return false;
            }
            return true;
        }
        return false;
    }

    bool AppendSigType(IMDInternalImport* pImport, SigParser& parser, SigNameWriter& writer, int depth)
    {
        if (depth > 16)
            return false;
        CorElementType elementType;
        if (FAILED(parser.GetElemType(&elementType)))
            return false;
        switch (elementType)
        {
        case ELEMENT_TYPE_VOID: return SigAppend(writer, "System.Void");
        case ELEMENT_TYPE_BOOLEAN: return SigAppend(writer, "System.Boolean");
        case ELEMENT_TYPE_CHAR: return SigAppend(writer, "System.Char");
        case ELEMENT_TYPE_I1: return SigAppend(writer, "System.SByte");
        case ELEMENT_TYPE_U1: return SigAppend(writer, "System.Byte");
        case ELEMENT_TYPE_I2: return SigAppend(writer, "System.Int16");
        case ELEMENT_TYPE_U2: return SigAppend(writer, "System.UInt16");
        case ELEMENT_TYPE_I4: return SigAppend(writer, "System.Int32");
        case ELEMENT_TYPE_U4: return SigAppend(writer, "System.UInt32");
        case ELEMENT_TYPE_I8: return SigAppend(writer, "System.Int64");
        case ELEMENT_TYPE_U8: return SigAppend(writer, "System.UInt64");
        case ELEMENT_TYPE_R4: return SigAppend(writer, "System.Single");
        case ELEMENT_TYPE_R8: return SigAppend(writer, "System.Double");
        case ELEMENT_TYPE_I: return SigAppend(writer, "System.IntPtr");
        case ELEMENT_TYPE_U: return SigAppend(writer, "System.UIntPtr");
        case ELEMENT_TYPE_STRING: return SigAppend(writer, "System.String");
        case ELEMENT_TYPE_OBJECT: return SigAppend(writer, "System.Object");
        case ELEMENT_TYPE_TYPEDBYREF: return SigAppend(writer, "System.TypedReference");
        case ELEMENT_TYPE_CLASS:
        case ELEMENT_TYPE_VALUETYPE:
        {
            mdToken token = mdTokenNil;
            if (FAILED(parser.GetToken(&token)))
                return false;
            return AppendSigTypeDefOrRefName(pImport, token, writer);
        }
        case ELEMENT_TYPE_GENERICINST:
        {
            CorElementType inner;
            if (FAILED(parser.GetElemType(&inner)) ||
                (inner != ELEMENT_TYPE_CLASS && inner != ELEMENT_TYPE_VALUETYPE))
            {
                return false;
            }
            mdToken token = mdTokenNil;
            if (FAILED(parser.GetToken(&token)))
                return false;
            if (!AppendSigTypeDefOrRefName(pImport, token, writer))
                return false;
            uint32_t argCount = 0;
            if (FAILED(parser.GetData(&argCount)) || argCount == 0 || argCount > 64)
                return false;
            if (!SigAppendChar(writer, '<'))
                return false;
            for (uint32_t i = 0; i < argCount; ++i)
            {
                if (i != 0 && !SigAppendChar(writer, ','))
                    return false;
                if (!AppendSigType(pImport, parser, writer, depth + 1))
                    return false;
            }
            return SigAppendChar(writer, '>');
        }
        case ELEMENT_TYPE_SZARRAY:
        {
            if (!AppendSigType(pImport, parser, writer, depth + 1))
                return false;
            return SigAppend(writer, "[]");
        }
        case ELEMENT_TYPE_ARRAY:
        {
            if (!AppendSigType(pImport, parser, writer, depth + 1))
                return false;
            uint32_t rank = 0;
            if (FAILED(parser.GetData(&rank)) || rank == 0 || rank > 64)
                return false;
            uint32_t numSizes = 0;
            if (FAILED(parser.GetData(&numSizes)))
                return false;
            for (uint32_t i = 0; i < numSizes; ++i)
            {
                uint32_t size = 0;
                if (FAILED(parser.GetData(&size)))
                    return false;
            }
            uint32_t numLoBounds = 0;
            if (FAILED(parser.GetData(&numLoBounds)))
                return false;
            for (uint32_t i = 0; i < numLoBounds; ++i)
            {
                uint32_t loBound = 0;
                if (FAILED(parser.GetData(&loBound)))
                    return false;
            }
            if (!SigAppendChar(writer, '['))
                return false;
            for (uint32_t i = 1; i < rank; ++i)
            {
                if (!SigAppendChar(writer, ','))
                    return false;
            }
            return SigAppendChar(writer, ']');
        }
        case ELEMENT_TYPE_BYREF:
        {
            if (!AppendSigType(pImport, parser, writer, depth + 1))
                return false;
            return SigAppendChar(writer, '&');
        }
        case ELEMENT_TYPE_PTR:
        {
            if (!AppendSigType(pImport, parser, writer, depth + 1))
                return false;
            return SigAppendChar(writer, '*');
        }
        case ELEMENT_TYPE_VAR:
        case ELEMENT_TYPE_MVAR:
        {
            uint32_t index = 0;
            if (FAILED(parser.GetData(&index)))
                return false;
            return SigAppend(writer, elementType == ELEMENT_TYPE_VAR ? "!" : "!!") &&
                   SigAppendUInt(writer, index);
        }
        default:
            return false;
        }
    }
}

bool NCProfileConfig::GetCanonicalMethodSignature(MethodDesc* pMethodDesc, char* buffer, size_t bufferSize)
{
    WRAPPER_NO_CONTRACT;

    if (pMethodDesc == nullptr || buffer == nullptr || bufferSize == 0)
        return false;
    buffer[0] = '\0';

    if (pMethodDesc->IsDynamicMethod())
        return false;

    Module* pModule = pMethodDesc->GetModule();
    if (pModule == nullptr)
        return false;
    IMDInternalImport* pImport = pModule->GetMDImport();
    if (pImport == nullptr)
        return false;

    PCCOR_SIGNATURE pSig = nullptr;
    DWORD cSig = 0;
    pMethodDesc->GetSig(&pSig, &cSig);
    if (pSig == nullptr || cSig == 0)
        return false;

    SigParser parser(pSig, cSig);
    uint32_t callConvInfo = 0;
    if (FAILED(parser.GetCallingConvInfo(&callConvInfo)))
        return false;
    if ((callConvInfo & IMAGE_CEE_CS_CALLCONV_GENERIC) != 0)
    {
        uint32_t genericParamCount = 0;
        if (FAILED(parser.GetData(&genericParamCount)))
            return false;
    }
    uint32_t argCount = 0;
    if (FAILED(parser.GetData(&argCount)) || argCount > 1024)
        return false;

    SigNameWriter writer{buffer, bufferSize, 0};
    // Format and discard the return type; configured signatures contain parameter types only.
    if (!AppendSigType(pImport, parser, writer, 0))
        return false;
    writer.pos = 0;
    buffer[0] = '\0';
    if (!SigAppendChar(writer, '('))
        return false;
    for (uint32_t i = 0; i < argCount; ++i)
    {
        if (i != 0 && !SigAppendChar(writer, ','))
            return false;
        if (!AppendSigType(pImport, parser, writer, 0))
            return false;
    }
    return SigAppendChar(writer, ')');
}

namespace
{
    const int kNcHintTier1 = 1;
    const int kNcHintInlineBoost = 2;
    const int kNcHintStaticProfile = 4;

    struct RuntimeNameInfo
    {
        const char* typeName;
        const char* methodName;
        const char* signature;
        const char* assemblyName;
        uint64_t typeHash;
        uint64_t methodHash;
    };

    bool KeyMatchesNames(const KeySpec& key, const RuntimeNameInfo& info)
    {
        if (key.assembly != nullptr)
        {
            if (info.assemblyName == nullptr || !EqualsIgnoreCaseAscii(key.assembly, info.assemblyName))
                return false;
        }
        if (info.typeName == nullptr)
            return false;
        if (key.typeWildcard)
        {
            if (!WildcardMatch(key.typePattern, info.typeName))
                return false;
        }
        else
        {
            if (info.typeHash != 0 && key.typePatternHash != info.typeHash)
                return false;
            if (strcmp(key.typePattern, info.typeName) != 0)
                return false;
        }
        if (key.methodPattern != nullptr)
        {
            if (info.methodName == nullptr)
                return false;
            if (key.methodWildcard)
            {
                if (!WildcardMatch(key.methodPattern, info.methodName))
                    return false;
            }
            else
            {
                if (info.methodHash != 0 && key.methodPatternHash != info.methodHash)
                    return false;
                if (strcmp(key.methodPattern, info.methodName) != 0)
                    return false;
            }
            if (key.signature != nullptr)
            {
                if (info.signature == nullptr || strcmp(key.signature, info.signature) != 0)
                    return false;
            }
        }
        return true;
    }

    bool BuildRuntimeNameInfo(MethodDesc* pMethodDesc,
                              bool needMethod,
                              bool needSignature,
                              char* typeBuffer,
                              size_t typeBufferSize,
                              char* signatureBuffer,
                              size_t signatureBufferSize,
                              RuntimeNameInfo* pInfo)
    {
        if (pMethodDesc == nullptr || pInfo == nullptr)
            return false;
        if (!NCProfileConfig::GetCanonicalTypeName(pMethodDesc, typeBuffer, typeBufferSize))
            return false;
        pInfo->typeName = typeBuffer;
        pInfo->typeHash = HashName(typeBuffer);
        pInfo->methodName = needMethod ? pMethodDesc->GetName() : nullptr;
        pInfo->methodHash = HashName(pInfo->methodName);
        pInfo->signature = nullptr;
        if (needSignature && signatureBuffer != nullptr && signatureBufferSize != 0 &&
            NCProfileConfig::GetCanonicalMethodSignature(pMethodDesc, signatureBuffer, signatureBufferSize))
        {
            pInfo->signature = signatureBuffer;
        }
        Assembly* pAssembly = pMethodDesc->GetAssembly();
        pInfo->assemblyName = (pAssembly != nullptr) ? pAssembly->GetSimpleName() : nullptr;
        return true;
    }

    int LookupLegacyWeightTable(const WeightTable& table, const char* typeName)
    {
        if (table.count == 0 || typeName == nullptr)
            return 0;
        size_t lo = 0;
        size_t hi = table.count;
        while (lo < hi)
        {
            size_t mid = lo + (hi - lo) / 2;
            int cmp = strcmp(typeName, table.entries[mid].key.raw);
            if (cmp == 0)
                return table.entries[mid].weightMilli;
            if (cmp < 0)
                hi = mid;
            else
                lo = mid + 1;
        }
        return 0;
    }

    int LookupWeightTableForInfo(const WeightTable& table, const RuntimeNameInfo& info)
    {
        if (table.count == 0)
            return 0;
        const WeightEntry* best = nullptr;
        for (size_t i = 0; i < table.count; ++i)
        {
            const WeightEntry& entry = table.entries[i];
            if (!KeyMatchesNames(entry.key, info))
                continue;
            if (best == nullptr ||
                entry.key.specificity > best->key.specificity ||
                (entry.key.specificity == best->key.specificity && entry.order > best->order))
            {
                best = &entry;
            }
        }
        return (best != nullptr) ? best->weightMilli : 0;
    }

    int LookupWeightForMethod(const WeightTable& table, MethodDesc* pMethodDesc)
    {
        if (table.count == 0 || pMethodDesc == nullptr)
            return 0;

        char typeBuffer[kMaxTypeNameLength];
        if (!table.advanced)
        {
            if (!NCProfileConfig::GetCanonicalTypeName(pMethodDesc, typeBuffer, sizeof(typeBuffer)))
                return 0;
            return LookupLegacyWeightTable(table, typeBuffer);
        }

        char signatureBuffer[kMaxMethodSignatureLength];
        RuntimeNameInfo info = {};
        if (!BuildRuntimeNameInfo(pMethodDesc, true, table.hasSignatureKeys,
                                  typeBuffer, sizeof(typeBuffer),
                                  signatureBuffer, sizeof(signatureBuffer),
                                  &info))
        {
            return 0;
        }
        return LookupWeightTableForInfo(table, info);
    }

    int LookupWeightForTypeName(const WeightTable& table, const char* typeName)
    {
        if (table.count == 0 || typeName == nullptr)
            return 0;
        if (!table.advanced)
            return LookupLegacyWeightTable(table, typeName);
        RuntimeNameInfo info = {};
        info.typeName = typeName;
        info.typeHash = HashName(typeName);
        return LookupWeightTableForInfo(table, info);
    }

    bool MethodHintHasField(const JitMethodHintEntry& entry, int fieldMask)
    {
        if ((fieldMask & kNcHintTier1) != 0 && entry.hasTier1)
            return true;
        if ((fieldMask & kNcHintInlineBoost) != 0 && entry.hasInlineBoost)
            return true;
        if ((fieldMask & kNcHintStaticProfile) != 0 && (entry.blockCount != 0 || entry.devirtCount != 0))
            return true;
        return false;
    }

    bool TypeHintHasField(const JitTypeHintEntry& entry, int fieldMask)
    {
        if ((fieldMask & kNcHintTier1) != 0 && entry.hasTier1)
            return true;
        if ((fieldMask & kNcHintInlineBoost) != 0 && entry.hasInlineBoost)
            return true;
        return false;
    }

    const JitMethodHintEntry* LookupLegacyMethodHint(const char* methodName, int fieldMask)
    {
        if (s_jitMethodHints.count == 0 || methodName == nullptr)
            return nullptr;
        if (fieldMask == kNcHintTier1 && !s_jitMethodHints.hasTier1Hint)
            return nullptr;
        if (fieldMask == kNcHintInlineBoost && !s_jitMethodHints.hasInlineBoostHint)
            return nullptr;
        if (fieldMask == kNcHintStaticProfile && !s_jitMethodHints.hasStaticProfileHint)
            return nullptr;
        size_t lo = 0;
        size_t hi = s_jitMethodHints.count;
        while (lo < hi)
        {
            size_t mid = lo + (hi - lo) / 2;
            int cmp = strcmp(methodName, s_jitMethodHints.entries[mid].key.raw);
            if (cmp == 0)
            {
                const JitMethodHintEntry* entry = &s_jitMethodHints.entries[mid];
                return MethodHintHasField(*entry, fieldMask) ? entry : nullptr;
            }
            if (cmp < 0)
                hi = mid;
            else
                lo = mid + 1;
        }
        return nullptr;
    }

    const JitTypeHintEntry* LookupLegacyTypeHint(const char* typeName, int fieldMask)
    {
        if (s_jitTypeHints.count == 0 || typeName == nullptr)
            return nullptr;
        if (fieldMask == kNcHintTier1 && !s_jitTypeHints.hasTier1Hint)
            return nullptr;
        if (fieldMask == kNcHintInlineBoost && !s_jitTypeHints.hasInlineBoostHint)
            return nullptr;
        size_t lo = 0;
        size_t hi = s_jitTypeHints.count;
        while (lo < hi)
        {
            size_t mid = lo + (hi - lo) / 2;
            int cmp = strcmp(typeName, s_jitTypeHints.entries[mid].key.raw);
            if (cmp == 0)
            {
                const JitTypeHintEntry* entry = &s_jitTypeHints.entries[mid];
                return TypeHintHasField(*entry, fieldMask) ? entry : nullptr;
            }
            if (cmp < 0)
                hi = mid;
            else
                lo = mid + 1;
        }
        return nullptr;
    }

    const JitMethodHintEntry* FindBestMethodHintForInfo(const RuntimeNameInfo& info, int fieldMask)
    {
        if (fieldMask == kNcHintTier1 && !s_jitMethodHints.hasTier1Hint)
            return nullptr;
        if (fieldMask == kNcHintInlineBoost && !s_jitMethodHints.hasInlineBoostHint)
            return nullptr;
        if (fieldMask == kNcHintStaticProfile && !s_jitMethodHints.hasStaticProfileHint)
            return nullptr;
        const JitMethodHintEntry* best = nullptr;
        for (size_t i = 0; i < s_jitMethodHints.count; ++i)
        {
            const JitMethodHintEntry& entry = s_jitMethodHints.entries[i];
            if (entry.key.methodPattern == nullptr || !MethodHintHasField(entry, fieldMask))
                continue;
            if (!KeyMatchesNames(entry.key, info))
                continue;
            if (best == nullptr ||
                entry.key.specificity > best->key.specificity ||
                (entry.key.specificity == best->key.specificity && entry.order > best->order))
            {
                best = &entry;
            }
        }
        return best;
    }

    const JitTypeHintEntry* FindBestTypeHintForInfo(const RuntimeNameInfo& info, int fieldMask)
    {
        if (fieldMask == kNcHintTier1 && !s_jitTypeHints.hasTier1Hint)
            return nullptr;
        if (fieldMask == kNcHintInlineBoost && !s_jitTypeHints.hasInlineBoostHint)
            return nullptr;
        const JitTypeHintEntry* best = nullptr;
        for (size_t i = 0; i < s_jitTypeHints.count; ++i)
        {
            const JitTypeHintEntry& entry = s_jitTypeHints.entries[i];
            if (entry.key.methodPattern != nullptr || !TypeHintHasField(entry, fieldMask))
                continue;
            if (!KeyMatchesNames(entry.key, info))
                continue;
            if (best == nullptr ||
                entry.key.specificity > best->key.specificity ||
                (entry.key.specificity == best->key.specificity && entry.order > best->order))
            {
                best = &entry;
            }
        }
        return best;
    }

    const JitMethodHintEntry* FindBestMethodHintForMethod(MethodDesc* pMethodDesc, int fieldMask)
    {
        if (!NCProfileConfig::StaticOptimizationsEnabled() || pMethodDesc == nullptr || s_jitMethodHints.count == 0)
            return nullptr;
        if (fieldMask == kNcHintTier1 && !s_jitMethodHints.hasTier1Hint)
            return nullptr;
        if (fieldMask == kNcHintInlineBoost && !s_jitMethodHints.hasInlineBoostHint)
            return nullptr;
        if (fieldMask == kNcHintStaticProfile && !s_jitMethodHints.hasStaticProfileHint)
            return nullptr;

        char typeBuffer[kMaxTypeNameLength];
        char signatureBuffer[kMaxMethodSignatureLength];
        RuntimeNameInfo info = {};
        if (!BuildRuntimeNameInfo(pMethodDesc, true, s_jitMethodHints.hasSignatureKeys,
                                  typeBuffer, sizeof(typeBuffer),
                                  signatureBuffer, sizeof(signatureBuffer),
                                  &info))
        {
            return nullptr;
        }

        if (!s_jitMethodHints.advanced)
        {
            const char* methodName = pMethodDesc->GetName();
            if (methodName == nullptr || methodName[0] == '\0')
                return nullptr;
            char combined[kMaxTypeNameLength + 256];
            int written = snprintf(combined, sizeof(combined), "%s:%s", typeBuffer, methodName);
            if (written <= 0 || static_cast<size_t>(written) >= sizeof(combined))
                return nullptr;
            return LookupLegacyMethodHint(combined, fieldMask);
        }
        return FindBestMethodHintForInfo(info, fieldMask);
    }

    const JitTypeHintEntry* FindBestTypeHintForMethod(MethodDesc* pMethodDesc, int fieldMask)
    {
        if (!NCProfileConfig::StaticOptimizationsEnabled() || pMethodDesc == nullptr || s_jitTypeHints.count == 0)
            return nullptr;
        if (fieldMask == kNcHintTier1 && !s_jitTypeHints.hasTier1Hint)
            return nullptr;
        if (fieldMask == kNcHintInlineBoost && !s_jitTypeHints.hasInlineBoostHint)
            return nullptr;

        char typeBuffer[kMaxTypeNameLength];
        RuntimeNameInfo info = {};
        if (!BuildRuntimeNameInfo(pMethodDesc, false, false,
                                  typeBuffer, sizeof(typeBuffer),
                                  nullptr, 0,
                                  &info))
        {
            return nullptr;
        }

        if (!s_jitTypeHints.advanced)
            return LookupLegacyTypeHint(typeBuffer, fieldMask);
        return FindBestTypeHintForInfo(info, fieldMask);
    }
}

namespace
{
    const int kNcWantTiering = 0x1;
    const int kNcWantPgo = 0x2;
    const int kNcWantInlineBoost = 0x4;

    bool IsCacheableType(MethodDesc* pMethodDesc)
    {
        if (pMethodDesc == nullptr || pMethodDesc->IsDynamicMethod())
            return false;
        Module* pModule = pMethodDesc->GetModule();
        return pModule != nullptr && !pModule->IsCollectible();
    }

    size_t TypeHintCacheSlot(MethodTable* pMethodTable)
    {
        uintptr_t value = reinterpret_cast<uintptr_t>(pMethodTable);
        value ^= value >> 17;
        value *= static_cast<uintptr_t>(0x9E3779B97F4A7C15ULL);
        return static_cast<size_t>(value) & (kNcTypeHintCacheSize - 1);
    }

    void ResolveMethodHints(MethodDesc* pMethodDesc, int wantedMask, NcResolvedMethodHints* pResult)
    {
        pResult->tieringWeightMilli = 0;
        pResult->pgoWeightMilli = 0;
        pResult->inlineBoostMilli = 0;
        if (!s_initialized || pMethodDesc == nullptr)
            return;

        const bool wantTiering = (wantedMask & kNcWantTiering) != 0 && s_tieringTable.count != 0;
        const bool wantPgo = (wantedMask & kNcWantPgo) != 0 && s_pgoTable.count != 0;
        const bool wantInlineBoost = (wantedMask & kNcWantInlineBoost) != 0 &&
                                     s_staticOptEnabled &&
                                     (s_jitTypeHints.count != 0 || s_jitMethodHints.count != 0);
        if (!wantTiering && !wantPgo && !wantInlineBoost)
            return;

        MethodTable* pMethodTable = pMethodDesc->GetMethodTable();
        const bool cacheable = pMethodTable != nullptr && IsCacheableType(pMethodDesc);
        NcTypeHintCacheEntry* pCache = nullptr;
        int tieringTypeWeightMilli = 0;
        int pgoTypeWeightMilli = 0;
        int jitTypeInlineBoostMilli = 0;
        uint64_t typeHash = 0;
        char localTypeName[kMaxTypeNameLength];
        const char* typeName = nullptr;

        if (cacheable)
        {
            pCache = &t_typeHintCache[TypeHintCacheSlot(pMethodTable)];
            if (pCache->methodTable == pMethodTable)
            {
                typeName = pCache->typeName;
                typeHash = pCache->typeHash;
                tieringTypeWeightMilli = pCache->tieringTypeWeightMilli;
                pgoTypeWeightMilli = pCache->pgoTypeWeightMilli;
                jitTypeInlineBoostMilli = pCache->jitTypeInlineBoostMilli;
            }
        }

        if (typeName == nullptr)
        {
            if (!NCProfileConfig::GetCanonicalTypeName(pMethodDesc, localTypeName, sizeof(localTypeName)))
                return;
            typeName = localTypeName;
            typeHash = HashName(typeName);

            const bool needAssembly = s_tieringTable.hasAssemblyKeys ||
                                      s_pgoTable.hasAssemblyKeys ||
                                      s_jitTypeHints.hasAssemblyKeys ||
                                      s_jitMethodHints.hasAssemblyKeys;
            RuntimeNameInfo typeInfo = {};
            typeInfo.typeName = typeName;
            typeInfo.typeHash = typeHash;
            if (needAssembly)
            {
                Assembly* pAssembly = pMethodDesc->GetAssembly();
                typeInfo.assemblyName = (pAssembly != nullptr) ? pAssembly->GetSimpleName() : nullptr;
            }

            if (s_tieringTable.count != 0 && !s_tieringTable.hasMethodKeys)
                tieringTypeWeightMilli = LookupWeightTableForInfo(s_tieringTable, typeInfo);
            if (s_pgoTable.count != 0 && !s_pgoTable.hasMethodKeys)
                pgoTypeWeightMilli = LookupWeightTableForInfo(s_pgoTable, typeInfo);
            if (s_staticOptEnabled && s_jitTypeHints.count != 0 && s_jitTypeHints.hasInlineBoostHint)
            {
                const JitTypeHintEntry* pTypeHint = FindBestTypeHintForInfo(typeInfo, kNcHintInlineBoost);
                if (pTypeHint != nullptr)
                    jitTypeInlineBoostMilli = pTypeHint->inlineBoostMilli;
            }

            if (pCache != nullptr)
            {
                const size_t typeNameLength = strlen(typeName);
                if (typeNameLength < sizeof(pCache->typeName))
                {
                    memcpy(pCache->typeName, typeName, typeNameLength + 1);
                    pCache->typeHash = typeHash;
                    pCache->tieringTypeWeightMilli = tieringTypeWeightMilli;
                    pCache->pgoTypeWeightMilli = pgoTypeWeightMilli;
                    pCache->jitTypeInlineBoostMilli = jitTypeInlineBoostMilli;
                    pCache->methodTable = pMethodTable;
                }
                else
                {
                    pCache = nullptr;
                }
            }
        }

        const bool needMethodInfo = (wantTiering && s_tieringTable.hasMethodKeys) ||
                                    (wantPgo && s_pgoTable.hasMethodKeys) ||
                                    (wantInlineBoost && s_jitMethodHints.count != 0 &&
                                     s_jitMethodHints.hasInlineBoostHint);
        RuntimeNameInfo methodInfo = {};
        if (needMethodInfo)
        {
            const bool needAssembly = s_tieringTable.hasAssemblyKeys ||
                                      s_pgoTable.hasAssemblyKeys ||
                                      s_jitTypeHints.hasAssemblyKeys ||
                                      s_jitMethodHints.hasAssemblyKeys;
            const bool needSignature = (wantTiering && s_tieringTable.hasMethodKeys && s_tieringTable.hasSignatureKeys) ||
                                       (wantPgo && s_pgoTable.hasMethodKeys && s_pgoTable.hasSignatureKeys) ||
                                       (wantInlineBoost && s_jitMethodHints.hasSignatureKeys);
            methodInfo.typeName = typeName;
            methodInfo.typeHash = typeHash;
            methodInfo.methodName = pMethodDesc->GetName();
            methodInfo.methodHash = HashName(methodInfo.methodName);
            if (needAssembly)
            {
                Assembly* pAssembly = pMethodDesc->GetAssembly();
                methodInfo.assemblyName = (pAssembly != nullptr) ? pAssembly->GetSimpleName() : nullptr;
            }
            char signatureBuffer[kMaxMethodSignatureLength];
            if (needSignature && NCProfileConfig::GetCanonicalMethodSignature(pMethodDesc, signatureBuffer, sizeof(signatureBuffer)))
                methodInfo.signature = signatureBuffer;

            if (wantTiering && s_tieringTable.hasMethodKeys)
                pResult->tieringWeightMilli = LookupWeightTableForInfo(s_tieringTable, methodInfo);
            if (wantPgo && s_pgoTable.hasMethodKeys)
                pResult->pgoWeightMilli = LookupWeightTableForInfo(s_pgoTable, methodInfo);

            if (wantInlineBoost && s_jitMethodHints.count != 0 && s_jitMethodHints.hasInlineBoostHint &&
                methodInfo.methodName != nullptr)
            {
                const JitMethodHintEntry* pMethodHint = FindBestMethodHintForInfo(methodInfo, kNcHintInlineBoost);
                if (pMethodHint != nullptr)
                    pResult->inlineBoostMilli = pMethodHint->inlineBoostMilli;
            }
        }

        if (wantTiering && !s_tieringTable.hasMethodKeys)
            pResult->tieringWeightMilli = tieringTypeWeightMilli;
        if (wantPgo && !s_pgoTable.hasMethodKeys)
            pResult->pgoWeightMilli = pgoTypeWeightMilli;
        if (wantInlineBoost && pResult->inlineBoostMilli == 0)
            pResult->inlineBoostMilli = jitTypeInlineBoostMilli;
    }

    void EnsureCurrentJitHints()
    {
        if (t_currentJitHints.valid)
            return;
        t_currentJitHints.valid = true;
        t_currentJitHints.hints.tieringWeightMilli = 0;
        t_currentJitHints.hints.pgoWeightMilli = 0;
        t_currentJitHints.hints.inlineBoostMilli = 0;

        MethodDesc* pMethodDesc = t_currentJitMethod;
        if (pMethodDesc == nullptr)
            return;

        ResolveMethodHints(pMethodDesc,
                           kNcWantTiering | kNcWantPgo | kNcWantInlineBoost,
                           &t_currentJitHints.hints);
        if (!s_traceEnabled)
            return;

        char typeBuffer[kMaxTypeNameLength];
        if (!NCProfileConfig::GetCanonicalTypeName(pMethodDesc, typeBuffer, sizeof(typeBuffer)))
            return;
        const char* methodName = pMethodDesc->GetName();
        if (methodName == nullptr || methodName[0] == '\0')
            return;
        char keyBuffer[kMaxTypeNameLength + 256];
        int written = snprintf(keyBuffer, sizeof(keyBuffer), "%s:%s", typeBuffer, methodName);
        if (written <= 0 || static_cast<size_t>(written) >= sizeof(keyBuffer))
            return;
        if (t_currentJitHints.hints.tieringWeightMilli > 0)
            NCProfileConfig::Trace("jit weight lookup key=NcTierWeight:%s milli=%d\n",
                                   keyBuffer, t_currentJitHints.hints.tieringWeightMilli);
        if (t_currentJitHints.hints.pgoWeightMilli > 0)
            NCProfileConfig::Trace("jit weight lookup key=NcPgoWeight:%s milli=%d\n",
                                   keyBuffer, t_currentJitHints.hints.pgoWeightMilli);
        if (t_currentJitHints.hints.inlineBoostMilli > 0)
            NCProfileConfig::Trace("jit weight lookup key=NcInlineBoost:%s milli=%d\n",
                                   keyBuffer, t_currentJitHints.hints.inlineBoostMilli);
    }
} // namespace

int NCProfileConfig::LookupTieringWeightMilli(const char* typeName)
{
    return LookupWeightForTypeName(s_tieringTable, typeName);
}

int NCProfileConfig::LookupPgoWeightMilli(const char* typeName)
{
    return LookupWeightForTypeName(s_pgoTable, typeName);
}

bool NCProfileConfig::StaticOptimizationsEnabled()
{
    return s_staticOptEnabled;
}

bool NCProfileConfig::HasStaticJitHints()
{
    return s_staticOptEnabled && (s_jitTypeHints.count != 0 || s_jitMethodHints.count != 0);
}

bool NCProfileConfig::IsTier1First(MethodDesc* pMethodDesc)
{
    if (pMethodDesc == nullptr || !StaticOptimizationsEnabled())
        return false;
    if (!s_jitMethodHints.hasTier1Hint && !s_jitTypeHints.hasTier1Hint)
        return false;

    const JitMethodHintEntry* methodHint = FindBestMethodHintForMethod(pMethodDesc, kNcHintTier1);
    if (methodHint != nullptr)
        return methodHint->tier1;

    const JitTypeHintEntry* typeHint = FindBestTypeHintForMethod(pMethodDesc, kNcHintTier1);
    return (typeHint != nullptr) ? typeHint->tier1 : false;
}

int NCProfileConfig::LookupInlineBoostMilliForMethod(MethodDesc* pMethodDesc)
{
    NcResolvedMethodHints resolved;
    ResolveMethodHints(pMethodDesc, kNcWantInlineBoost, &resolved);
    return resolved.inlineBoostMilli;
}

int NCProfileConfig::GetInlineBoostMilli(MethodDesc* pMethodDesc)
{
    int boost = LookupInlineBoostMilliForMethod(pMethodDesc);
    return (boost > 0) ? boost : kDefaultWeightMilli;
}

int NCProfileConfig::LookupInlineBoostMilliForKey(const char* methodOrTypeKey)
{
    if (!HasStaticJitHints() || methodOrTypeKey == nullptr || methodOrTypeKey[0] == '\0')
        return 0;

    char typeBuffer[kMaxTypeNameLength];
    const char* colon = strrchr(methodOrTypeKey, ':');
    RuntimeNameInfo info = {};
    if (colon != nullptr)
    {
        size_t typeLength = static_cast<size_t>(colon - methodOrTypeKey);
        if (typeLength == 0 || typeLength >= sizeof(typeBuffer))
            return 0;
        memcpy(typeBuffer, methodOrTypeKey, typeLength);
        typeBuffer[typeLength] = '\0';
        info.typeName = typeBuffer;
        info.typeHash = HashName(typeBuffer);
        info.methodName = colon + 1;
        info.methodHash = HashName(info.methodName);
        const JitMethodHintEntry* methodHint = FindBestMethodHintForInfo(info, kNcHintInlineBoost);
        if (methodHint != nullptr)
            return methodHint->inlineBoostMilli;
    }
    else
    {
        size_t length = strlen(methodOrTypeKey);
        if (length == 0 || length >= sizeof(typeBuffer))
            return 0;
        memcpy(typeBuffer, methodOrTypeKey, length + 1);
        info.typeName = typeBuffer;
        info.typeHash = HashName(typeBuffer);
    }

    const JitTypeHintEntry* typeHint = FindBestTypeHintForInfo(info, kNcHintInlineBoost);
    return (typeHint != nullptr) ? typeHint->inlineBoostMilli : 0;
}

int NCProfileConfig::LookupTieringWeightMilliForMethod(MethodDesc* pMethodDesc)
{
    NcResolvedMethodHints resolved;
    ResolveMethodHints(pMethodDesc, kNcWantTiering, &resolved);
    return resolved.tieringWeightMilli;
}

int NCProfileConfig::LookupPgoWeightMilliForMethod(MethodDesc* pMethodDesc)
{
    NcResolvedMethodHints resolved;
    ResolveMethodHints(pMethodDesc, kNcWantPgo, &resolved);
    return resolved.pgoWeightMilli;
}

bool NCProfileConfig::ShouldBypassTieringDelay(MethodDesc* pMethodDesc)
{
    if (s_tieringTable.count == 0 || pMethodDesc == nullptr)
        return false;

    NcResolvedMethodHints resolved;
    ResolveMethodHints(pMethodDesc, kNcWantTiering, &resolved);
    int weightMilli = resolved.tieringWeightMilli;
    if (weightMilli <= kDefaultWeightMilli)
        return false;

    if (s_traceEnabled)
    {
        char methodName[kMaxTypeNameLength + 256];
        if (!GetCanonicalMethodName(pMethodDesc, methodName, sizeof(methodName)))
            methodName[0] = '\0';
        Trace("tiering delay bypass method=%s weightMilli=%d\n", methodName, weightMilli);
    }
    return true;
}

size_t NCProfileConfig::GetPrecompileMethodCount()
{
    return s_staticOptEnabled ? s_precompileMethodKeyCount : 0;
}

const char* NCProfileConfig::GetPrecompileMethodKey(size_t index)
{
    if (!s_staticOptEnabled || index >= s_precompileMethodKeyCount || s_precompileMethodKeys == nullptr)
        return nullptr;
    return s_precompileMethodKeys[index];
}

bool NCProfileConfig::GetGcBoolOverride(const char* privateKey, bool* value)
{
    if (!s_runtimeOptEnabled || privateKey == nullptr || value == nullptr)
        return false;

    for (size_t i = 0; i < s_gcBoolOverrideCount; ++i)
    {
        if (strcmp(s_gcBoolOverrides[i].privateKey, privateKey) == 0)
        {
            *value = s_gcBoolOverrides[i].value;
            return true;
        }
    }
    return false;
}

bool NCProfileConfig::GetGcIntOverride(const char* privateKey, int64_t* value)
{
    if (!s_runtimeOptEnabled || privateKey == nullptr || value == nullptr)
        return false;

    for (size_t i = 0; i < s_gcIntOverrideCount; ++i)
    {
        if (strcmp(s_gcIntOverrides[i].privateKey, privateKey) == 0)
        {
            *value = s_gcIntOverrides[i].value;
            return true;
        }
    }
    return false;
}

int NCProfileConfig::GetThreadPoolMinThreads()
{
    return s_runtimeOptEnabled ? s_threadPoolMinThreads : 0;
}

int NCProfileConfig::GetThreadPoolMaxThreads()
{
    return s_runtimeOptEnabled ? s_threadPoolMaxThreads : 0;
}

void NCProfileConfig::ApplyRuntimePresets()
{
    WRAPPER_NO_CONTRACT;
    if (!s_runtimeOptEnabled)
        return;

    bool boolValue = false;
    if (GetGcBoolOverride("gcServer", &boolValue))
    {
        g_heap_type = (boolValue && GetCurrentProcessCpuCount() > 1) ? GC_HEAP_SVR : GC_HEAP_WKS;
        Trace("runtime preset gc.server=%d\n", boolValue ? 1 : 0);
    }
}

bool NCProfileConfig::GetStaticPgoHints(MethodDesc* pMethodDesc,
                                        const NCBlockHint** ppBlockHints,
                                        size_t* pBlockHintCount,
                                        const NCDevirtHint** ppDevirtHints,
                                        size_t* pDevirtHintCount)
{
    if (ppBlockHints != nullptr)
        *ppBlockHints = nullptr;
    if (pBlockHintCount != nullptr)
        *pBlockHintCount = 0;
    if (ppDevirtHints != nullptr)
        *ppDevirtHints = nullptr;
    if (pDevirtHintCount != nullptr)
        *pDevirtHintCount = 0;

    if (!HasStaticJitHints() || pMethodDesc == nullptr || !s_jitMethodHints.hasStaticProfileHint)
        return false;

    const JitMethodHintEntry* methodHint = FindBestMethodHintForMethod(pMethodDesc, kNcHintStaticProfile);
    if (methodHint == nullptr || (methodHint->blockCount == 0 && methodHint->devirtCount == 0))
        return false;

    if (ppBlockHints != nullptr)
        *ppBlockHints = methodHint->blocks;
    if (pBlockHintCount != nullptr)
        *pBlockHintCount = methodHint->blockCount;
    if (ppDevirtHints != nullptr)
        *ppDevirtHints = methodHint->devirt;
    if (pDevirtHintCount != nullptr)
        *pDevirtHintCount = methodHint->devirtCount;
    return true;
}

int NCProfileConfig::GetTieringWeightMilli(MethodDesc* pMethodDesc)
{
    NcResolvedMethodHints resolved;
    ResolveMethodHints(pMethodDesc, kNcWantTiering, &resolved);
    int weightMilli = resolved.tieringWeightMilli;
    return (weightMilli > 0) ? weightMilli : kDefaultWeightMilli;
}

int NCProfileConfig::GetPgoWeightMilli(MethodDesc* pMethodDesc)
{
    NcResolvedMethodHints resolved;
    ResolveMethodHints(pMethodDesc, kNcWantPgo, &resolved);
    int weightMilli = resolved.pgoWeightMilli;
    return (weightMilli > 0) ? weightMilli : kDefaultWeightMilli;
}

void NCProfileConfig::Trace(const char* format, ...)
{
    if (!s_traceEnabled || format == nullptr)
        return;

    va_list args;
    va_start(args, format);
    fprintf(stderr, "NCPROF: ");
    vfprintf(stderr, format, args);
    va_end(args);
    fflush(stderr);
}

extern "C" INT32 QCALLTYPE NcRuntimeConfig_GetPrecompileMethodCount()
{
    QCALL_CONTRACT;
    INT32 count = 0;
    BEGIN_QCALL;
    count = static_cast<INT32>(NCProfileConfig::GetPrecompileMethodCount());
    END_QCALL;
    return count;
}

extern "C" void QCALLTYPE NcRuntimeConfig_GetPrecompileMethodKey(INT32 index, QCall::StringHandleOnStack retKey)
{
    QCALL_CONTRACT;
    BEGIN_QCALL;
    const char* key = NCProfileConfig::GetPrecompileMethodKey(static_cast<size_t>(index));
    if (key != nullptr)
        retKey.Set(key);
    END_QCALL;
}

extern "C" void QCALLTYPE NcRuntimeConfig_TracePrecompile(INT32 prepared, INT32 total)
{
    QCALL_CONTRACT;
    const bool traceEnabled = NCProfileConfig::TraceEnabled();
    BEGIN_QCALL;
    END_QCALL;
    if (traceEnabled)
        NCProfileConfig::Trace("managed precompile complete prepared=%d/%d\n", prepared, total);
}

extern "C" INT32 QCALLTYPE NcRuntimeConfig_GetThreadPoolMinThreads()
{
    QCALL_CONTRACT;
    INT32 value = 0;
    BEGIN_QCALL;
    value = static_cast<INT32>(NCProfileConfig::GetThreadPoolMinThreads());
    END_QCALL;
    return value;
}

extern "C" INT32 QCALLTYPE NcRuntimeConfig_GetThreadPoolMaxThreads()
{
    QCALL_CONTRACT;
    INT32 value = 0;
    BEGIN_QCALL;
    value = static_cast<INT32>(NCProfileConfig::GetThreadPoolMaxThreads());
    END_QCALL;
    return value;
}
