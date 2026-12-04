$ErrorActionPreference = "Stop"

$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")

function Import-VcVars64 {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vcVars = $null
    if (Test-Path $vswhere) {
        $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
        if ($vsPath) {
            $candidate = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
            if (Test-Path $candidate) { $vcVars = $candidate }
        }
    }
    if (-not $vcVars) {
        $fallbacks = @(
            "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
            "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat",
            "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat",
            "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
            "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
        )
        foreach ($f in $fallbacks) {
            if (Test-Path $f) { $vcVars = $f; break }
        }
    }
    if (-not $vcVars) {
        Write-Warning "[MISS] VS 2022 vcvars64.bat not found."
        return $false
    }

    Write-Host "[OK]   Loading MSVC environment from $vcVars"
    $envLines = cmd.exe /c "`"$vcVars`" >nul 2>&1 && set"
    foreach ($line in $envLines) {
        if ($line -match "^([^=]+)=(.*)$") {
            [System.Environment]::SetEnvironmentVariable($matches[1], $matches[2], "Process")
        }
    }
    return $true
}

function Find-QtMsvcKit {
    if ($env:CMAKE_PREFIX_PATH -and (Test-Path $env:CMAKE_PREFIX_PATH)) {
        Write-Host "[OK]   Using CMAKE_PREFIX_PATH=$($env:CMAKE_PREFIX_PATH)"
        return $env:CMAKE_PREFIX_PATH
    }
    $qtRoots = @("C:\Qt")
    foreach ($root in $qtRoots) {
        if (-not (Test-Path $root)) { continue }
        $kits = Get-ChildItem $root -Directory -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -match "^6\.(7|8|9|1\d)" } |
            Sort-Object Name -Descending
        foreach ($verDir in $kits) {
            $msvcKit = Get-ChildItem $verDir.FullName -Directory -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -match "msvc.*_64" } |
                Sort-Object Name -Descending |
                Select-Object -First 1
            if ($msvcKit) {
                $env:CMAKE_PREFIX_PATH = $msvcKit.FullName
                Write-Host "[OK]   Found Qt MSVC kit: $($msvcKit.FullName)"
                return $msvcKit.FullName
            }
        }
    }
    Write-Warning "[MISS] No Qt 6.7+ MSVC 64-bit kit found under C:\Qt"
    return $null
}

# Ensure CMake & Ninja from Qt Tools are discoverable if not already on PATH
foreach ($toolBin in @("C:\Qt\Tools\CMake_64\bin", "C:\Qt\Tools\Ninja")) {
    if ((Test-Path $toolBin) -and ($env:PATH -notlike "*$toolBin*")) {
        $env:PATH = "$toolBin;$env:PATH"
    }
}

$null = Import-VcVars64
$null = Find-QtMsvcKit

function Find-OnnxRuntime {
    if ($env:ONNXRUNTIME_ROOT -and (Test-Path (Join-Path $env:ONNXRUNTIME_ROOT "include\onnxruntime_cxx_api.h"))) {
        Write-Host "[OK]   Using ONNXRUNTIME_ROOT=$($env:ONNXRUNTIME_ROOT)"
        return $env:ONNXRUNTIME_ROOT
    }
    $candidates = @(
        (Join-Path $RepoRoot "third_party\onnxruntime"),
        "C:\onnxruntime"
    )
    foreach ($c in $candidates) {
        if (Test-Path (Join-Path $c "include\onnxruntime_cxx_api.h")) {
            $env:ONNXRUNTIME_ROOT = $c
            Write-Host "[OK]   Found ONNX Runtime: $c"
            return $c
        }
    }
    Write-Host "[INFO] ONNX Runtime not found; VadWakeword will build in degraded energy-gate mode (set ONNXRUNTIME_ROOT or pass -DJARVIS_FETCH_ONNXRUNTIME=ON)."
    return $null
}
$null = Find-OnnxRuntime

# Setup brain/.venv with pytest
$VenvDir = Join-Path $RepoRoot "brain\.venv"
$VenvPython = Join-Path $VenvDir "Scripts\python.exe"
if (-not (Test-Path $VenvPython)) {
    Write-Host "[INFO] Creating Python virtual environment at $VenvDir..."
    python -m venv $VenvDir
}
if (Test-Path $VenvPython) {
    & $VenvPython -m pip install --upgrade pip pytest pytest-asyncio httpx numpy -q
    Write-Host "[OK]   brain/.venv ready ($VenvPython)"
}
