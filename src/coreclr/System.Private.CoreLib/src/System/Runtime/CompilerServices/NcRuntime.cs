// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System.Reflection;
using System.Runtime.InteropServices;
using System.Threading;

namespace System.Runtime.CompilerServices
{
    public static partial class NcRuntime
    {
        private static volatile bool s_precompileInProgress;
        private static volatile bool s_precompileCompleted;

        [LibraryImport(RuntimeHelpers.QCall, EntryPoint = "NcRuntimeConfig_GetPrecompileMethodCount")]
        private static partial int GetPrecompileMethodCount();

        [LibraryImport(RuntimeHelpers.QCall, EntryPoint = "NcRuntimeConfig_GetPrecompileMethodKey")]
        private static partial void GetPrecompileMethodKey(int index, StringHandleOnStack retKey);

        [LibraryImport(RuntimeHelpers.QCall, EntryPoint = "NcRuntimeConfig_TracePrecompile")]
        private static partial void TracePrecompile(int prepared, int total);

        [LibraryImport(RuntimeHelpers.QCall, EntryPoint = "NcRuntimeConfig_GetThreadPoolMinThreads")]
        private static partial int GetThreadPoolMinThreadsInternal();

        [LibraryImport(RuntimeHelpers.QCall, EntryPoint = "NcRuntimeConfig_GetThreadPoolMaxThreads")]
        private static partial int GetThreadPoolMaxThreadsInternal();

        internal static int GetThreadPoolMinThreads() => GetThreadPoolMinThreadsInternal();

        internal static int GetThreadPoolMaxThreads() => GetThreadPoolMaxThreadsInternal();

        public static void NotifyLoaderReady()
        {
            if (s_precompileInProgress)
                return;

            int count = GetPrecompileMethodCount();
            if (count <= 0)
            {
                s_precompileCompleted = true;
                return;
            }

            string[] keys = new string[count];
            int keyCount = 0;
            for (int i = 0; i < count; i++)
            {
                string? key = null;
                GetPrecompileMethodKey(i, new StringHandleOnStack(ref key));
                if (!string.IsNullOrEmpty(key))
                {
                    keys[keyCount++] = key!;
                }
            }

            if (keyCount == 0)
            {
                s_precompileCompleted = true;
                return;
            }

            if (keyCount != keys.Length)
                Array.Resize(ref keys, keyCount);

            s_precompileInProgress = true;
            s_precompileCompleted = false;
            Thread worker = new Thread(() => PrecompileWorker(keys));
            worker.IsBackground = true;
            worker.Name = "NacreCraft Precompile";
            worker.Start();
        }

        public static bool WaitForPrecompile(int millisecondsTimeout)
        {
            long deadline = Environment.TickCount64 + millisecondsTimeout;
            while (!s_precompileCompleted && Environment.TickCount64 < deadline)
            {
                Thread.Sleep(10);
            }
            return s_precompileCompleted;
        }

        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2026",
            Justification = "NacreCraft startup hints resolve configured type and method names dynamically.")]
        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2075",
            Justification = "NacreCraft startup hints resolve configured type and method names dynamically.")]
        private static void PrecompileWorker(string[] keys)
        {
            int prepared = 0;
            try
            {
                foreach (string key in keys)
                {
                    int separator = key.LastIndexOf(':');
                    if (separator <= 0 || separator == key.Length - 1)
                        continue;

                    string typeName = key.Substring(0, separator);
                    string methodName = key.Substring(separator + 1);
                    try
                    {
                        Type? type = null;
                        foreach (Assembly assembly in AppDomain.CurrentDomain.GetAssemblies())
                        {
                            Type? candidate = assembly.GetType(typeName, throwOnError: false, ignoreCase: false);
                            if (candidate != null)
                            {
                                type = candidate;
                                break;
                            }
                        }

                        if (type == null)
                            continue;

                        const BindingFlags flags = BindingFlags.Public | BindingFlags.NonPublic |
                                                   BindingFlags.Static | BindingFlags.Instance | BindingFlags.DeclaredOnly;
                        foreach (MethodInfo method in type.GetMethods(flags))
                        {
                            if (method.Name != methodName || method.ContainsGenericParameters)
                                continue;

                            try
                            {
                                RuntimeHelpers.PrepareMethod(method.MethodHandle);
                                prepared++;
                            }
                            catch
                            {
                            }
                        }
                    }
                    catch
                    {
                    }
                }
            }
            finally
            {
                TracePrecompile(prepared, keys.Length);
                s_precompileInProgress = false;
                s_precompileCompleted = true;
            }
        }
    }
}
