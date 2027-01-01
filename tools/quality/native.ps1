# Compile SDK-only sources without SKSE, game files or vendor dependencies.
$ErrorActionPreference = 'Stop'
if (-not $env:VSCMD_VER) {
    $installer = Join-Path (Get-Item 'Env:ProgramFiles(x86)').Value 'Microsoft Visual Studio\Installer'
    $env:PATH = "$installer;$env:PATH"
    $vs = & "$installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vs) { throw 'Install Visual Studio C++ x64 tools and the Windows SDK.' }
    Import-Module "$vs\Common7\Tools\Microsoft.VisualStudio.DevShell.dll"
    Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64'
}
if ($env:VSCMD_ARG_TGT_ARCH -ne 'x64') { throw 'Use the x64 developer shell.' }

$flags = @('/std:c++latest', '/EHsc', '/utf-8', '/W4', '/WX', '/Isrc',
    '/DNOMINMAX', '/DWIN32_LEAN_AND_MEAN', '/DUNICODE', '/D_UNICODE')
$sources = Get-Content "$PSScriptRoot/native.txt"
if (-not $sources) { throw 'Empty native source list.' }
$output = 'out/quality'
New-Item -ItemType Directory -Force "$output/msvc", "$output/clang" | Out-Null
Write-Host "Compiling $($sources.Count) files with MSVC"
& cl.exe /nologo @flags /permissive- /Zc:__cplusplus /c "/Fo$output/msvc/" @sources
if ($LASTEXITCODE) { throw 'MSVC failed.' }

# These two files load non-void exports through the SDK's generic FARPROC.
$dynamic = @('src/PhotoFileMatch.cpp', 'src/FrameGen/AnrAsyncStats.cpp')
foreach ($source in $sources) {
    Write-Host "Clang and clang-tidy on $source"
    $options = @()
    if ($source -in $dynamic) { $options += '/clang:-Wno-cast-function-type-mismatch' }
    & clang-cl.exe /nologo @flags @options /c "/Fo$output/clang/" $source
    if ($LASTEXITCODE) { throw "Clang failed on $source." }
    & clang-tidy.exe --quiet $source -- --driver-mode=cl @flags @options 2> "$output/tidy.log"
    if ($LASTEXITCODE) {
        Get-Content "$output/tidy.log"
        throw "clang-tidy failed on $source."
    }
}
