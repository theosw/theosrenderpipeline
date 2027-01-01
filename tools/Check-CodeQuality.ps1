#Requires -Version 7.2
[CmdletBinding()]
param(
    [switch]$Fix,
    [switch]$Staged,
    [switch]$Native,
    [switch]$Setup,
    [string]$Base = 'HEAD'
)
$ErrorActionPreference = 'Stop'
$cache = Join-Path $env:LOCALAPPDATA 'TheoCodeQuality/v1'
$python = "$cache/env/Scripts/python.exe"
$oldPath = $env:PATH
$oldModules = $env:PSModulePath
Push-Location "$PSScriptRoot/.."
try {
    if ($Setup) {
        if (-not (Test-Path $python)) {
            python -m venv "$cache/env"
            if ($LASTEXITCODE) { throw 'Python 3.10+ is required.' }
        }
        & $python -m pip install --disable-pip-version-check clang-format==19.1.5 ruff==0.11.12
        if ($LASTEXITCODE) { throw 'Formatter setup failed.' }
        if (-not (Test-Path "$cache/modules/PSScriptAnalyzer/1.24.0")) {
            New-Item -ItemType Directory -Force "$cache/modules" | Out-Null
            Save-Module PSScriptAnalyzer -Path "$cache/modules" -RequiredVersion 1.24.0 -Repository PSGallery -Force
        }
    }
    if ($Setup -and $Native -and -not (Test-Path "$cache/llvm/bin/clang-cl.exe")) {
        # Extract just the front ends and resource headers. No machine-wide install.
        $archive = "$cache/LLVM-19.1.7-win64.exe"
        Invoke-WebRequest 'https://github.com/llvm/llvm-project/releases/download/llvmorg-19.1.7/LLVM-19.1.7-win64.exe' -OutFile $archive
        if ((Get-FileHash $archive).Hash -ne 'F19AE5BC4823AC69EC01DC2DED503EC80A04AD2208DDA1595D1F0413C148EF90') {
            throw 'LLVM archive checksum mismatch.'
        }
        & 7z.exe x -y "-o$cache/llvm" $archive 'bin/clang-cl.exe' 'bin/clang-tidy.exe' 'lib/clang/19/include/*'
        if ($LASTEXITCODE) { throw 'LLVM extraction failed.' }
    }
    if (-not (Test-Path $python)) { throw 'Run ./tools/Check-CodeQuality.ps1 -Setup first.' }
    $env:PATH = "$cache/env/Scripts;$cache/llvm/bin;$oldPath"
    $env:PSModulePath = "$cache/modules;$oldModules"
    $options = @("--base=$Base")
    if ($Staged) { $options += '--staged' }
    if ($Fix) { $options += '--fix' }
    & $python tools/quality/check.py @options
    if ($LASTEXITCODE) { throw 'Source checks failed.' }
    if ($Native) {
        & $python -m unittest discover -s tools/quality -p test_check.py
        if ($LASTEXITCODE) { throw 'Quality regression tests failed.' }
        & pwsh -NoProfile -File "$PSScriptRoot/quality/native.ps1"
        if ($LASTEXITCODE) { throw 'Native checks failed.' }
    }
}
finally {
    $env:PATH = $oldPath
    $env:PSModulePath = $oldModules
    Pop-Location
}
