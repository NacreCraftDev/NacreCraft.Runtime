# NacreCraft.Runtime

A customized CLR (CoreCLR) repository for the environment required by NacreCraft.

This repository is a fork of [dotnet/runtime](https://github.com/dotnet/runtime.git). It is not
affiliated with or endorsed by the .NET Foundation or Microsoft.

## Building

On Windows, from the repository root:

```bat
build.cmd -subset clr -configuration Release
```

The CLR output is placed in `artifacts/bin/coreclr/<os>.<arch>.<configuration>` (for example
`artifacts/bin/coreclr/windows.x64.Release`).

If the repository path contains characters that the native build cannot handle (such as `#`), the
build script automatically creates a junction under `%TEMP%\nc-runtime` and builds through it.

See [CONTRIBUTING.md](CONTRIBUTING.md) for the contribution workflow, and
[CODE-OF-CONDUCT.md](CODE-OF-CONDUCT.md) for community expectations.

## License

The runtime sources are licensed under the [MIT](LICENSE.TXT) license. Third-party components and
their licenses are listed in [THIRD-PARTY-NOTICES.TXT](THIRD-PARTY-NOTICES.TXT).
