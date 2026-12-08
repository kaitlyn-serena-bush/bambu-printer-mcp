# Build the optional adapter that calls Bambu's networking plug-in at runtime,
# for x64 Windows. The plug-in itself is not bundled here.
#
# The plug-in is built with Microsoft's compiler and its API passes std::string
# and std::function by value, so the helper must use the same C++ runtime:
# MSVC (cl.exe) with the release DLL runtime (/MD). MinGW, or clang with
# libc++/libstdc++, produces a helper that corrupts memory.
#
# Usage: build-bambu-native.ps1 [-Output PATH]
param([string]$Output)

$ErrorActionPreference = "Stop"
$projectRoot = Split-Path -Parent $PSScriptRoot
$source = Join-Path $projectRoot "native\bambu-native-print.cpp"
if (-not $Output) { $Output = Join-Path $projectRoot "native\bambu-native-print.exe" }
$Output = [System.IO.Path]::GetFullPath($Output)

function Find-VcVars {
    $roots = @(${env:ProgramFiles(x86)}, $env:ProgramFiles) | Where-Object { $_ }
    foreach ($root in $roots) {
        $vswhere = Join-Path $root "Microsoft Visual Studio\Installer\vswhere.exe"
        if (Test-Path $vswhere) {
            $install = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
            if ($install) {
                $candidate = Join-Path $install "VC\Auxiliary\Build\vcvars64.bat"
                if (Test-Path $candidate) { return $candidate }
            }
        }
    }
    return $null
}

$buildDir = Join-Path ([System.IO.Path]::GetTempPath()) ("bambu-native-build-" + [System.Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $buildDir | Out-Null
try {
    # Compile beside the target and rename so a running server never executes a
    # partially written helper.
    $temporary = "$Output.tmp.$PID.exe"
    # A batch file avoids cmd.exe's quote stripping for paths with spaces, and
    # compiling inside the build folder keeps the object file out of the package.
    $lines = @("@echo off")
    if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
        $vcvars = Find-VcVars
        if (-not $vcvars) {
            throw "Microsoft's C++ compiler (cl.exe) was not found. Install the Visual Studio Build Tools with the 'Desktop development with C++' workload, then run this again."
        }
        $lines += "call `"$vcvars`" >nul || exit /b 1"
    }
    $lines += "cd /d `"$buildDir`" || exit /b 1"
    $lines += "cl.exe /nologo /std:c++17 /O2 /MD /EHsc /W3 /utf-8 /DNDEBUG `"/Fe$temporary`" `"$source`""
    $batch = Join-Path $buildDir "build.cmd"
    Set-Content -Path $batch -Value $lines -Encoding Ascii
    & cmd.exe /d /c "`"$batch`""
    if ($LASTEXITCODE -ne 0) { throw "cl.exe failed with exit code $LASTEXITCODE." }
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Output) | Out-Null
    Move-Item -Force $temporary $Output
    Write-Output "Built $Output"
} finally {
    Remove-Item -Recurse -Force $buildDir -ErrorAction SilentlyContinue
    Remove-Item -Force "$Output.tmp.$PID.exe" -ErrorAction SilentlyContinue
}
