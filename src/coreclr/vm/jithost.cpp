// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "common.h"

#include "utilcode.h"
#include "corjit.h"
#include "jithost.h"
#include "ncprofileconfig.h"
#include "minipal/time.h"

namespace
{
    char* LookupNcJitWeight(const char* name)
    {
        static const char kPgoPrefix[] = "NcPgoWeight:";
        static const char kTierPrefix[] = "NcTierWeight:";
        static const char kInlineBoostPrefix[] = "NcInlineBoost:";
        bool isPgo = (strncmp(name, kPgoPrefix, sizeof(kPgoPrefix) - 1) == 0);
        bool isTier = !isPgo && (strncmp(name, kTierPrefix, sizeof(kTierPrefix) - 1) == 0);
        bool isInlineBoost = !isPgo && !isTier && (strncmp(name, kInlineBoostPrefix, sizeof(kInlineBoostPrefix) - 1) == 0);
        if (!isPgo && !isTier && !isInlineBoost)
            return nullptr;

        int weightMilli = 0;
        MethodDesc* currentJitMethod = NCProfileConfig::GetCurrentJitMethod();
        if (isPgo)
        {
            if (currentJitMethod != nullptr)
                weightMilli = NCProfileConfig::LookupPgoWeightMilliForMethod(currentJitMethod);
            else
                weightMilli = NCProfileConfig::LookupPgoWeightMilli(name + sizeof(kPgoPrefix) - 1);
        }
        else if (isTier)
        {
            if (currentJitMethod != nullptr)
                weightMilli = NCProfileConfig::LookupTieringWeightMilliForMethod(currentJitMethod);
            else
                weightMilli = NCProfileConfig::LookupTieringWeightMilli(name + sizeof(kTierPrefix) - 1);
        }
        else
        {
            if (currentJitMethod != nullptr)
                weightMilli = NCProfileConfig::LookupInlineBoostMilliForMethod(currentJitMethod);
            else
                weightMilli = NCProfileConfig::LookupInlineBoostMilliForKey(name + sizeof(kInlineBoostPrefix) - 1);
        }

        if (weightMilli <= 0)
            return nullptr;

        char* value = new char[16];
        snprintf(value, 16, "%d", weightMilli);
        NCProfileConfig::Trace("jit weight lookup key=%s milli=%d\\n", name, weightMilli);
        return value;
    }
} // namespace

void* JitHost::allocateMemory(size_t size)
{
    WRAPPER_NO_CONTRACT;

    return new BYTE[size];
}

void JitHost::freeMemory(void* block)
{
    WRAPPER_NO_CONTRACT;

    delete [] (BYTE*)block;
}

int JitHost::getIntConfigValue(const char* name, int defaultValue)
{
    WRAPPER_NO_CONTRACT;

    if (strcmp(name, "NcPgoWeightsEnabled") == 0)
        return NCProfileConfig::HasPgoWeights() ? 1 : 0;
    if (strcmp(name, "NcTierWeightsEnabled") == 0)
        return NCProfileConfig::HasTieringWeights() ? 1 : 0;
    if (strcmp(name, "NcProfileTrace") == 0)
        return NCProfileConfig::TraceEnabled() ? 1 : 0;
    if (strcmp(name, "NcJitHintsEnabled") == 0)
        return NCProfileConfig::HasStaticJitHints() ? 1 : 0;
    if (strcmp(name, "NcCurrentTierWeightMilli") == 0)
        return NCProfileConfig::GetCurrentJitTierWeightMilli();
    if (strcmp(name, "NcCurrentPgoWeightMilli") == 0)
        return NCProfileConfig::GetCurrentJitPgoWeightMilli();
    if (strcmp(name, "NcCurrentInlineBoostMilli") == 0)
        return NCProfileConfig::GetCurrentJitInlineBoostMilli();

    if (!strcmp(name, "EnableHWIntrinsic"))
    {
        return g_pConfig->EnableHWIntrinsic() ? 1 : 0;
    }

    StackSString str;
    SString(SString::Utf8Literal, name).ConvertToUnicode(str);

    // Translate JIT call into runtime configuration query
    CLRConfig::ConfigDWORDInfo info{ str.GetUnicode(), (DWORD)defaultValue, CLRConfig::LookupOptions::Default };

    // Perform a CLRConfig look up on behalf of the JIT.
    return CLRConfig::GetConfigValue(info);
}

const char* JitHost::getStringConfigValue(const char* name)
{
    WRAPPER_NO_CONTRACT;

    char* ncValue = LookupNcJitWeight(name);
    if (ncValue != nullptr)
        return ncValue;

    StackSString str;
    SString(SString::Utf8Literal, name).ConvertToUnicode(str);

    // Translate JIT call into runtime configuration query
    CLRConfig::ConfigStringInfo info{ str.GetUnicode(), CLRConfig::LookupOptions::Default };

    // Perform a CLRConfig look up on behalf of the JIT.
    LPWSTR allocatedStr = CLRConfig::GetConfigValue(info);

    if (allocatedStr == nullptr)
    {
        return nullptr;
    }

    bool allAscii;
    DWORD length;
    HRESULT hr = FString::Unicode_Utf8_Length(allocatedStr, &allAscii, &length);
    if (FAILED(hr))
    {
        CLRConfig::FreeConfigString(allocatedStr);
        return nullptr;
    }

    NewArrayHolder<char> utf8Result = new char[length + 1];
    hr = FString::Unicode_Utf8(allocatedStr, allAscii, utf8Result, length);
    utf8Result[length] = '\0';

    CLRConfig::FreeConfigString(allocatedStr);

    if (FAILED(hr))
    {
        return nullptr;
    }

    return utf8Result.Extract();
}

void JitHost::freeStringConfigValue(const char* value)
{
    WRAPPER_NO_CONTRACT;

    delete[] value;
}

//
// Pool memory blocks for JIT to avoid frequent commit/decommit. The frequent commit/decommit has been
// shown to slow down the JIT significantly (10% or more). The memory blocks used by the JIT tend to be too big
// to be covered by pooling done by the default malloc.
//
// - Keep up to some limit worth of memory, with loose affinization of memory blocks to threads.
// - On finalizer thread, release the extra memory that was not used recently.
//

void* JitHost::allocateSlab(size_t size, size_t* pActualSize)
{
    size = max(size, sizeof(Slab));

    Thread* pCurrentThread = GetThreadNULLOk();
    if (m_pCurrentCachedList != NULL || m_pPreviousCachedList != NULL)
    {
        CrstHolder lock(&m_jitSlabAllocatorCrst);
        Slab** ppCandidate = NULL;

        for (Slab ** ppList = &m_pCurrentCachedList; *ppList != NULL; ppList = &(*ppList)->pNext)
        {
            Slab* p = *ppList;
            if (p->size >= size && p->size <= 4 * size) // Avoid wasting more than 4x memory
            {
                ppCandidate = ppList;
                if (p->affinity == pCurrentThread)
                    break;
            }
        }

        if (ppCandidate == NULL)
        {
            for (Slab ** ppList = &m_pPreviousCachedList; *ppList != NULL; ppList = &(*ppList)->pNext)
            {
                Slab* p = *ppList;
                if (p->size == size) // Allocation from previous list requires exact match
                {
                    ppCandidate = ppList;
                    if (p->affinity == pCurrentThread)
                        break;
                }
            }
        }

        if (ppCandidate != NULL)
        {
            Slab* p = *ppCandidate;
            *ppCandidate = p->pNext;

            m_totalCached -= p->size;
            *pActualSize = p->size;

            return p;
        }
    }

    *pActualSize = size;
    return new BYTE[size];
}

void JitHost::freeSlab(void* slab, size_t actualSize)
{
    _ASSERTE(actualSize >= sizeof(Slab));

    if (actualSize < 0x100000) // Do not cache blocks that are more than 1MB
    {
        CrstHolder lock(&m_jitSlabAllocatorCrst);

        if (m_totalCached < g_pConfig->JitHostMaxSlabCache()) // Do not cache more than maximum allowed value
        {
            m_totalCached += actualSize;

            Slab* pSlab = (Slab*)slab;
            pSlab->size = actualSize;
            pSlab->affinity = GetThreadNULLOk();
            pSlab->pNext = m_pCurrentCachedList;
            m_pCurrentCachedList = pSlab;
            return;
        }
    }

    delete [] (BYTE*)slab;
}

void JitHost::init()
{
    m_jitSlabAllocatorCrst.Init(CrstLeafLock);
}

void JitHost::reclaim()
{
    if (m_pCurrentCachedList != NULL || m_pPreviousCachedList != NULL)
    {
        DWORD ticks = (DWORD)minipal_lowres_ticks();

        if (m_lastFlush == 0) // Just update m_lastFlush first time around
        {
            m_lastFlush = ticks;
            return;
        }

        if ((DWORD)(ticks - m_lastFlush) < 2000) // Flush the free lists every 2 seconds
            return;
        m_lastFlush = ticks;

        // Flush all slabs in m_pPreviousCachedList
        for (;;)
        {
            Slab* slabToDelete = NULL;

            {
                CrstHolder lock(&m_jitSlabAllocatorCrst);
                slabToDelete = m_pPreviousCachedList;
                if (slabToDelete == NULL)
                {
                    m_pPreviousCachedList = m_pCurrentCachedList;
                    m_pCurrentCachedList = NULL;
                    break;
                }
                m_totalCached -= slabToDelete->size;
                m_pPreviousCachedList = slabToDelete->pNext;
            }

            delete [] (BYTE*)slabToDelete;
        }
    }
}

JitHost JitHost::s_theJitHost;
