# Contributing to NacreCraft.Runtime

NacreCraft.Runtime is a customized fork of the [.NET runtime](https://github.com/dotnet/runtime.git).
Contributions should be made against this repository, not upstream.

## Before You Start

- Open an issue describing the change you want to make, especially for changes to the CLR, JIT,
  GC, or runtime behavior.
- Keep changes focused. Do not mix unrelated refactors with behavior changes.
- Do not add new third-party dependencies without prior discussion. If a dependency is added,
  `THIRD-PARTY-NOTICES.TXT` must be updated in the same pull request.
- Do not commit build output, local test artifacts, or files under `artifacts/`.

## Building

The repository builds with the in-tree scripts. On Windows, from the repository root:

```bat
build.cmd -subset clr -configuration Release
```

The CLR output is placed in `artifacts/bin/coreclr/<os>.<arch>.<configuration>`
(for example `artifacts/bin/coreclr/windows.x64.Release`).

If the repository path contains characters the native build cannot handle (such as `#`), the
build script automatically creates a junction under `%TEMP%\nc-runtime` and builds through it.

## Pull Requests

- Describe the problem and the approach in the pull request description.
- Include test results (commands and outcomes) for runtime changes.
- Keep the commit history readable; squash fixup commits before merging.
- By submitting a pull request you agree that your contribution is licensed under the MIT
  license (see [LICENSE.TXT](LICENSE.TXT)).

## Code of Conduct

Participation in this project is governed by [CODE-OF-CONDUCT.md](CODE-OF-CONDUCT.md).
