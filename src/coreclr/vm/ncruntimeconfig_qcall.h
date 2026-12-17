// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#ifndef NCRUNTIMECONFIG_QCALL_H
#define NCRUNTIMECONFIG_QCALL_H

#include "qcall.h"

extern "C" INT32 QCALLTYPE NcRuntimeConfig_GetPrecompileMethodCount();
extern "C" void QCALLTYPE NcRuntimeConfig_GetPrecompileMethodKey(INT32 index, QCall::StringHandleOnStack retKey);
extern "C" void QCALLTYPE NcRuntimeConfig_TracePrecompile(INT32 prepared, INT32 total);
extern "C" INT32 QCALLTYPE NcRuntimeConfig_GetThreadPoolMinThreads();
extern "C" INT32 QCALLTYPE NcRuntimeConfig_GetThreadPoolMaxThreads();

#endif // NCRUNTIMECONFIG_QCALL_H
