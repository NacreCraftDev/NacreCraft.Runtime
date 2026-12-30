// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System.Collections.Generic;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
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

        private sealed class PrecompileKey
        {
            public string TypePattern = string.Empty;
            public string? MethodPattern;
            public string? Signature;
            public string? AssemblyName;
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
                foreach (string rawKey in keys)
                {
                    PrecompileKey key;
                    if (!TryParsePrecompileKey(rawKey, out key))
                        continue;

                    try
                    {
                        PrecompileKeyOnAssemblies(key, ref prepared);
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

        private static bool ContainsWildcard(string text)
        {
            for (int i = 0; i < text.Length; i++)
            {
                if (text[i] == '*' || text[i] == '?')
                    return true;
            }
            return false;
        }

        private static bool WildcardMatch(string pattern, string text)
        {
            int p = 0;
            int t = 0;
            int star = -1;
            int match = 0;
            while (t < text.Length)
            {
                if (p < pattern.Length && (pattern[p] == '?' || pattern[p] == text[t]))
                {
                    p++;
                    t++;
                }
                else if (p < pattern.Length && pattern[p] == '*')
                {
                    star = p++;
                    match = t;
                }
                else if (star >= 0)
                {
                    p = star + 1;
                    t = ++match;
                }
                else
                {
                    return false;
                }
            }
            while (p < pattern.Length && pattern[p] == '*')
                p++;
            return p == pattern.Length;
        }

        private static string[] SplitTopLevelCommas(string text)
        {
            List<string> parts = new List<string>();
            int start = 0;
            int angleDepth = 0;
            int parenDepth = 0;
            for (int i = 0; i < text.Length; i++)
            {
                char c = text[i];
                if (c == '<')
                    angleDepth++;
                else if (c == '>')
                    angleDepth--;
                else if (c == '(')
                    parenDepth++;
                else if (c == ')')
                    parenDepth--;
                else if (c == ',' && angleDepth == 0 && parenDepth == 0)
                {
                    parts.Add(text.Substring(start, i - start).Trim());
                    start = i + 1;
                }
            }
            parts.Add(text.Substring(start).Trim());
            return parts.ToArray();
        }

        private static bool TrySplitGenericSpec(string spec, out string baseName, out string[]? argSpecs)
        {
            baseName = spec.Trim();
            argSpecs = null;
            if (baseName.Length == 0)
                return false;
            if (baseName[baseName.Length - 1] != '>')
                return baseName.IndexOf('<') < 0 && baseName.IndexOf('>') < 0;
            int depth = 0;
            int open = -1;
            for (int i = baseName.Length - 1; i >= 0; i--)
            {
                char c = baseName[i];
                if (c == '>')
                {
                    depth++;
                }
                else if (c == '<')
                {
                    depth--;
                    if (depth == 0)
                    {
                        open = i;
                        break;
                    }
                    if (depth < 0)
                        return false;
                }
            }
            if (open <= 0 || open >= baseName.Length - 1)
                return false;
            string name = baseName.Substring(0, open).Trim();
            string inner = baseName.Substring(open + 1, baseName.Length - open - 2).Trim();
            if (name.Length == 0 || inner.Length == 0)
                return false;
            string[] parts = SplitTopLevelCommas(inner);
            if (parts.Length == 0)
                return false;
            for (int i = 0; i < parts.Length; i++)
            {
                if (parts[i].Length == 0)
                    return false;
            }
            baseName = name;
            argSpecs = parts;
            return true;
        }

        private static bool TryParsePrecompileKey(string raw, out PrecompileKey key)
        {
            key = new PrecompileKey();
            string text = raw.Trim();
            if (text.Length == 0)
                return false;

            int parenDepth = 0;
            int angleDepth = 0;
            int comma = -1;
            for (int i = 0; i < text.Length; i++)
            {
                char c = text[i];
                if (c == '(')
                {
                    parenDepth++;
                }
                else if (c == ')')
                {
                    if (parenDepth == 0)
                        return false;
                    parenDepth--;
                }
                else if (c == '<')
                {
                    angleDepth++;
                }
                else if (c == '>')
                {
                    if (angleDepth == 0)
                        return false;
                    angleDepth--;
                }
                else if (c == ',' && parenDepth == 0 && angleDepth == 0)
                {
                    if (comma >= 0)
                        return false;
                    comma = i;
                }
            }
            if (parenDepth != 0 || angleDepth != 0)
                return false;

            string target = text;
            if (comma >= 0)
            {
                target = text.Substring(0, comma).Trim();
                string assembly = text.Substring(comma + 1).Trim();
                if (assembly.Length == 0)
                    return false;
                if (assembly.EndsWith(".dll", StringComparison.OrdinalIgnoreCase))
                    assembly = assembly.Substring(0, assembly.Length - 4);
                if (assembly.Length == 0)
                    return false;
                key.AssemblyName = assembly;
            }

            int openParen = target.IndexOf('(');
            string methodPart = target;
            if (openParen >= 0)
            {
                if (!target.EndsWith(')') || openParen >= target.Length - 1)
                    return false;
                string content = target.Substring(openParen + 1, target.Length - openParen - 2);
                StringBuilder signature = new StringBuilder(content.Length + 2);
                signature.Append('(');
                for (int i = 0; i < content.Length; i++)
                {
                    char c = content[i];
                    if (c == '(' || c == ')')
                        return false;
                    if (!char.IsWhiteSpace(c))
                        signature.Append(c);
                }
                signature.Append(')');
                key.Signature = signature.ToString();
                methodPart = target.Substring(0, openParen).TrimEnd();
            }

            int colon = -1;
            angleDepth = 0;
            for (int i = 0; i < methodPart.Length; i++)
            {
                char c = methodPart[i];
                if (c == '<')
                    angleDepth++;
                else if (c == '>')
                    angleDepth--;
                else if (c == ':' && angleDepth == 0)
                {
                    if (colon >= 0)
                        return false;
                    colon = i;
                }
            }
            if (angleDepth != 0)
                return false;

            string typePart = methodPart;
            if (colon >= 0)
            {
                typePart = methodPart.Substring(0, colon).Trim();
                string methodName = methodPart.Substring(colon + 1).Trim();
                if (typePart.Length == 0 || methodName.Length == 0)
                    return false;
                key.MethodPattern = methodName;
            }
            else if (key.Signature != null)
            {
                return false;
            }
            if (typePart.Length == 0)
                return false;
            key.TypePattern = typePart;
            return true;
        }

        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2026",
            Justification = "NacreCraft startup hints resolve configured type and method names dynamically.")]
        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2075",
            Justification = "NacreCraft startup hints resolve configured type and method names dynamically.")]
        private static void PrecompileKeyOnAssemblies(PrecompileKey key, ref int prepared)
        {
            if (key.MethodPattern == null)
                return;
            Assembly[] searchAssemblies;
            if (key.AssemblyName != null)
            {
                Assembly? assembly = FindOrLoadAssembly(key.AssemblyName);
                if (assembly == null)
                    return;
                searchAssemblies = new[] { assembly };
            }
            else
            {
                searchAssemblies = AppDomain.CurrentDomain.GetAssemblies();
            }
            List<Type> candidates = ResolveCandidateTypes(key.TypePattern, searchAssemblies);
            foreach (Type type in candidates)
                PrecompileMethodsOnType(type, key.MethodPattern, key.Signature, ref prepared);
        }

        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2026",
            Justification = "NacreCraft startup hints resolve configured type and method names dynamically.")]
        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2075",
            Justification = "NacreCraft startup hints resolve configured type and method names dynamically.")]
        private static Assembly? FindOrLoadAssembly(string assemblyName)
        {
            foreach (Assembly assembly in AppDomain.CurrentDomain.GetAssemblies())
            {
                try
                {
                    AssemblyName name = assembly.GetName();
                    if (string.Equals(name.Name, assemblyName, StringComparison.OrdinalIgnoreCase))
                        return assembly;
                }
                catch
                {
                }
            }
            try
            {
                return Assembly.Load(new AssemblyName(assemblyName));
            }
            catch
            {
                return null;
            }
        }

        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2026",
            Justification = "NacreCraft startup hints resolve configured type and method names dynamically.")]
        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2075",
            Justification = "NacreCraft startup hints resolve configured type and method names dynamically.")]
        private static List<Type> ResolveCandidateTypes(string typeSpec, Assembly[] searchAssemblies)
        {
            List<Type> result = new List<Type>();
            if (ContainsWildcard(typeSpec))
            {
                if (typeSpec.Contains('<'))
                    return result;
                foreach (Assembly assembly in searchAssemblies)
                {
                    Type[] types;
                    try
                    {
                        types = assembly.GetTypes();
                    }
                    catch (ReflectionTypeLoadException ex)
                    {
                        List<Type> partial = new List<Type>();
                        foreach (Type? type in ex.Types)
                        {
                            if (type != null)
                                partial.Add(type);
                        }
                        types = partial.ToArray();
                    }
                    catch
                    {
                        continue;
                    }
                    foreach (Type type in types)
                    {
                        string? fullName = type.FullName;
                        if (fullName != null && WildcardMatch(typeSpec, fullName))
                            result.Add(type);
                    }
                }
                return result;
            }

            Assembly[] allAssemblies = CombineAssemblies(searchAssemblies, AppDomain.CurrentDomain.GetAssemblies());
            Type? resolved = ResolveTypeSpec(typeSpec, searchAssemblies, allAssemblies);
            if (resolved != null)
                result.Add(resolved);
            return result;
        }

        private static Assembly[] CombineAssemblies(Assembly[] first, Assembly[] second)
        {
            List<Assembly> combined = new List<Assembly>(first.Length + second.Length);
            foreach (Assembly assembly in first)
                combined.Add(assembly);
            foreach (Assembly assembly in second)
            {
                if (!combined.Contains(assembly))
                    combined.Add(assembly);
            }
            return combined.ToArray();
        }

        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2026",
            Justification = "NacreCraft startup hints resolve configured type and method names dynamically.")]
        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2075",
            Justification = "NacreCraft startup hints resolve configured type and method names dynamically.")]
        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2055",
            Justification = "NacreCraft startup hints resolve configured generic type and method arguments dynamically.")]
        private static Type? ResolveTypeSpec(string spec, Assembly[] baseAssemblies, Assembly[] allAssemblies)
        {
            string baseName;
            string[]? argSpecs;
            if (!TrySplitGenericSpec(spec, out baseName, out argSpecs))
                return null;
            if (ContainsWildcard(baseName))
                return null;
            Type? baseType = FindType(baseName, baseAssemblies);
            if (baseType == null)
                return null;
            if (argSpecs == null)
                return baseType;
            if (!baseType.IsGenericTypeDefinition)
                return null;
            if (baseType.GetGenericArguments().Length != argSpecs.Length)
                return null;
            Type[] resolvedArgs = new Type[argSpecs.Length];
            for (int i = 0; i < argSpecs.Length; i++)
            {
                Type? argument = ResolveTypeSpec(argSpecs[i], allAssemblies, allAssemblies);
                if (argument == null)
                    return null;
                resolvedArgs[i] = argument;
            }
            try
            {
                return baseType.MakeGenericType(resolvedArgs);
            }
            catch
            {
                return null;
            }
        }

        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2026",
            Justification = "NacreCraft startup hints resolve configured type and method names dynamically.")]
        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2075",
            Justification = "NacreCraft startup hints resolve configured type and method names dynamically.")]
        private static Type? FindType(string fullName, Assembly[] assemblies)
        {
            foreach (Assembly assembly in assemblies)
            {
                try
                {
                    Type? type = assembly.GetType(fullName, throwOnError: false, ignoreCase: false);
                    if (type != null)
                        return type;
                }
                catch
                {
                }
            }
            return null;
        }

        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2026",
            Justification = "NacreCraft startup hints resolve configured type and method names dynamically.")]
        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2070",
            Justification = "NacreCraft startup hints resolve configured type and method names dynamically.")]
        [System.Diagnostics.CodeAnalysis.UnconditionalSuppressMessage("Trimming", "IL2060",
            Justification = "NacreCraft startup hints resolve configured generic type and method arguments dynamically.")]
        private static void PrecompileMethodsOnType(Type type, string methodSpec, string? signature, ref int prepared)
        {
            string methodNamePattern;
            string[]? methodArgSpecs;
            if (!TrySplitGenericSpec(methodSpec, out methodNamePattern, out methodArgSpecs))
                return;
            if (methodNamePattern.Length == 0)
                return;

            Type[]? methodGenericArgs = null;
            if (methodArgSpecs != null)
            {
                Assembly[] allAssemblies = CombineAssemblies(new[] { type.Assembly }, AppDomain.CurrentDomain.GetAssemblies());
                methodGenericArgs = new Type[methodArgSpecs.Length];
                for (int i = 0; i < methodArgSpecs.Length; i++)
                {
                    Type? argument = ResolveTypeSpec(methodArgSpecs[i], allAssemblies, allAssemblies);
                    if (argument == null)
                        return;
                    methodGenericArgs[i] = argument;
                }
            }

            MethodInfo[] methods;
            try
            {
                const BindingFlags flags = BindingFlags.Public | BindingFlags.NonPublic |
                                           BindingFlags.Static | BindingFlags.Instance | BindingFlags.DeclaredOnly;
                methods = type.GetMethods(flags);
            }
            catch
            {
                return;
            }

            foreach (MethodInfo candidate in methods)
            {
                if (!WildcardMatch(methodNamePattern, candidate.Name))
                    continue;
                try
                {
                    MethodInfo method = candidate;
                    if (method.IsGenericMethodDefinition)
                    {
                        if (methodGenericArgs == null || methodGenericArgs.Length != method.GetGenericArguments().Length)
                            continue;
                        method = method.MakeGenericMethod(methodGenericArgs);
                    }
                    else if (methodArgSpecs != null)
                    {
                        continue;
                    }
                    if (method.ContainsGenericParameters)
                        continue;
                    if (signature != null && !MethodSignatureMatches(method, signature))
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
                catch
                {
                }
            }
        }

        private static bool MethodSignatureMatches(MethodInfo method, string canonicalSignature)
        {
            ParameterInfo[] parameters = method.GetParameters();
            StringBuilder actual = new StringBuilder();
            actual.Append('(');
            for (int i = 0; i < parameters.Length; i++)
            {
                if (i > 0)
                    actual.Append(',');
                actual.Append(FormatTypeName(parameters[i].ParameterType));
            }
            actual.Append(')');
            return string.Equals(actual.ToString(), canonicalSignature, StringComparison.Ordinal);
        }

        private static string FormatTypeName(Type type)
        {
            if (type.IsByRef)
                return FormatTypeName(type.GetElementType()!) + "&";
            if (type.IsPointer)
                return FormatTypeName(type.GetElementType()!) + "*";
            if (type.IsArray)
            {
                Type elementType = type.GetElementType()!;
                string elementName = FormatTypeName(elementType);
                int rank = type.GetArrayRank();
                if (rank <= 1)
                    return elementName + "[]";
                StringBuilder array = new StringBuilder(elementName);
                array.Append('[');
                array.Append(',', rank - 1);
                array.Append(']');
                return array.ToString();
            }
            if (type.IsGenericParameter)
                return (type.DeclaringMethod != null ? "!!" : "!") + type.GenericParameterPosition.ToString();
            if (type.IsGenericType && !type.IsGenericTypeDefinition)
            {
                Type definition = type.GetGenericTypeDefinition();
                string definitionName = definition.FullName ?? definition.Name;
                Type[] arguments = type.GetGenericArguments();
                StringBuilder generic = new StringBuilder(definitionName);
                generic.Append('<');
                for (int i = 0; i < arguments.Length; i++)
                {
                    if (i > 0)
                        generic.Append(',');
                    generic.Append(FormatTypeName(arguments[i]));
                }
                generic.Append('>');
                return generic.ToString();
            }
            return type.FullName ?? type.Name;
        }
    }
}
