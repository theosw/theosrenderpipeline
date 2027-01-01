# Code quality checks

Use PowerShell 7.2 or newer on Windows x64 with Python 3.10+ and Git. The first
command installs the pinned formatters and PSScriptAnalyzer in a per-user cache
under `%LOCALAPPDATA%/TheoCodeQuality/v1`. Worktrees share the tools.

```powershell
./tools/Check-CodeQuality.ps1 -Setup
./tools/Check-CodeQuality.ps1 -Fix
git diff
./tools/Check-CodeQuality.ps1 -Base (git merge-base HEAD origin/main)
```

The default compares the working tree with HEAD and includes untracked source
files. Use the same `-Base` for checks and fixes to cover earlier commits.
Clang-format and Ruff format changed ranges and may expand to complete statements.
Ruff checks the whole changed Python file and applies safe lint fixes with `-Fix`.
PSScriptAnalyzer checks changed PowerShell files. New C++ literals pointing into
a local Users or Games folder fail the check. Vendor and build directories are excluded.

## Pre-commit hook

The optional hook checks the index and leaves files untouched. If a staged file
also has unstaged edits, review and separate them before committing. To install
in a clone using the default hooks directory, run this at the repository root.
This affects all worktrees of that clone. Branches without the checker skip it.

```powershell
$hook = git rev-parse --path-format=absolute --git-path hooks/pre-commit
[IO.File]::Copy((Resolve-Path tools/quality/pre-commit).Path, $hook, $false)
```

## Windows compiler checks

```powershell
./tools/Check-CodeQuality.ps1 -Setup -Native
./tools/Check-CodeQuality.ps1 -Native
```

Install Visual Studio 2022 C++ tools, the Windows SDK and 7-Zip on PATH.
Setup extracts Clang 19.1.7 into the tool cache after checking the download hash.
`-Native` runs the checker tests and compiles the [listed files](native.txt)
separately with MSVC and clang-cl at `/W4 /WX`, then runs clang-tidy. Add a
source file here when it can compile with the Windows SDK and repository headers
alone. Objects go under `out/quality`. These checks don't link or run the plugin.

The Visual Studio renderer target also treats warnings as errors in both editions.
Clang allows the SDK function pointer casts in the two units that use
`GetProcAddress`. Other units keep that diagnostic.

GitHub Actions runs the checks on pull requests and pushes to main. Requiring the
job for merges is a separate repository setting.
