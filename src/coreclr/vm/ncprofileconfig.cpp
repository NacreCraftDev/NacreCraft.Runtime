// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"
#include "method.hpp"
#include "hostinformation.h"
#include "ncprofileconfig.h"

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
    const size_t kMaxTypeNameLength = 1024;

    struct WeightEntry
    {
        char* name;
        int weightMilli;
        int order;
    };

    struct WeightTable
    {
        WeightEntry* entries = nullptr;
        size_t count = 0;
    };

    WeightTable s_tieringTable;
    WeightTable s_pgoTable;
    bool s_initialized = false;
    bool s_traceEnabled = false;
    bool s_disableTieringDelay = false;

    int CompareWeightEntries(const void* a, const void* b)
    {
        const WeightEntry* ea = static_cast<const WeightEntry*>(a);
        const WeightEntry* eb = static_cast<const WeightEntry*>(b);
        int cmp = strcmp(ea->name, eb->name);
        if (cmp != 0)
            return cmp;
        return (ea->order < eb->order) ? -1 : (ea->order > eb->order) ? 1 : 0;
    }

    int LookupTable(const WeightTable& table, const char* typeName)
    {
        if (table.count == 0 || typeName == nullptr)
            return 0;

        size_t lo = 0;
        size_t hi = table.count;
        while (lo < hi)
        {
            size_t mid = lo + (hi - lo) / 2;
            int cmp = strcmp(typeName, table.entries[mid].name);
            if (cmp == 0)
                return table.entries[mid].weightMilli;
            if (cmp < 0)
                hi = mid;
            else
                lo = mid + 1;
        }
        return 0;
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
                          WeightTable* pTable,
                          bool* pHasFastEntry)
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
                            "NacreCraft.Runtime: %s: ignoring non-numeric weight for type '%s'\n",
                            fileLabel,
                            key);
                    continue;
                }

                double weight = value.GetDouble();
                if (!(weight > 0.0))
                {
                    fprintf(stderr,
                            "NacreCraft.Runtime: %s: ignoring non-positive weight for type '%s'\n",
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

                size_t keyLength = it->name.GetStringLength();
                char* nameCopy = static_cast<char*>(malloc(keyLength + 1));
                if (nameCopy == nullptr)
                    continue;
                memcpy(nameCopy, key, keyLength);
                nameCopy[keyLength] = '\0';

                entries[count].name = nameCopy;
                entries[count].weightMilli = weightMilli;
                entries[count].order = order++;
                ++count;

                if (pHasFastEntry != nullptr && weightMilli > kDefaultWeightMilli)
                    *pHasFastEntry = true;
            }

            if (count > 1)
            {
                qsort(entries, count, sizeof(WeightEntry), CompareWeightEntries);

                // Collapse duplicate type names, keeping the last entry in the file.
                size_t unique = 0;
                for (size_t i = 0; i < count; ++i)
                {
                    if (unique > 0 && strcmp(entries[unique - 1].name, entries[i].name) == 0)
                    {
                        free(entries[unique - 1].name);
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

    SString appBase;
    if (!HostInformation::GetProperty("APP_CONTEXT_BASE_DIRECTORY", appBase))
    {
        Trace("APP_CONTEXT_BASE_DIRECTORY unavailable; profile config disabled\n");
        return;
    }

    StackSString basePath;
    basePath.Set(appBase.GetUnicode());
    if (basePath.GetCount() == 0)
        return;

    WCHAR lastChar = basePath.GetUnicode()[basePath.GetCount() - 1];
    if (lastChar != static_cast<WCHAR>('/') && lastChar != static_cast<WCHAR>('\\'))
        basePath.Append(W("/"));

    StackSString path;
    path.Set(basePath.GetUnicode());
    path.Append(W("nacre-tiering.json"));
    ParseWeightsFile(path, "nacre-tiering.json", kTierMinMilli, kTierMaxMilli, &s_tieringTable, &s_disableTieringDelay);

    path.Set(basePath.GetUnicode());
    path.Append(W("nacre-pgo.json"));
    ParseWeightsFile(path, "nacre-pgo.json", kPgoMinMilli, kPgoMaxMilli, &s_pgoTable, nullptr);

    Trace("loaded tiering=%u entries pgo=%u entries disableTieringDelay=%d\n",
          static_cast<unsigned>(s_tieringTable.count),
          static_cast<unsigned>(s_pgoTable.count),
          s_disableTieringDelay ? 1 : 0);
}

bool NCProfileConfig::HasTieringWeights()
{
    return s_tieringTable.count != 0;
}

bool NCProfileConfig::HasPgoWeights()
{
    return s_pgoTable.count != 0;
}

bool NCProfileConfig::ShouldDisableTieringDelay()
{
    return s_disableTieringDelay;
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

int NCProfileConfig::LookupTieringWeightMilli(const char* typeName)
{
    return LookupTable(s_tieringTable, typeName);
}

int NCProfileConfig::LookupPgoWeightMilli(const char* typeName)
{
    return LookupTable(s_pgoTable, typeName);
}

int NCProfileConfig::GetTieringWeightMilli(MethodDesc* pMethodDesc)
{
    if (s_tieringTable.count == 0 || pMethodDesc == nullptr)
        return kDefaultWeightMilli;

    char typeName[kMaxTypeNameLength];
    if (!GetCanonicalTypeName(pMethodDesc, typeName, sizeof(typeName)))
        return kDefaultWeightMilli;

    int weightMilli = LookupTable(s_tieringTable, typeName);
    return (weightMilli > 0) ? weightMilli : kDefaultWeightMilli;
}

int NCProfileConfig::GetPgoWeightMilli(MethodDesc* pMethodDesc)
{
    if (s_pgoTable.count == 0 || pMethodDesc == nullptr)
        return kDefaultWeightMilli;

    char typeName[kMaxTypeNameLength];
    if (!GetCanonicalTypeName(pMethodDesc, typeName, sizeof(typeName)))
        return kDefaultWeightMilli;

    int weightMilli = LookupTable(s_pgoTable, typeName);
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
