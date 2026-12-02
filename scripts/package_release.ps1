param(
    [string]$Preset = "win-release",
    [string]$OutDir = "dist\jarvis-win64",
    [switch]$IncludeVenv,
    [switch]$Zip
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$StageDir = if ([System.IO.Path]::IsPathRooted($OutDir)) { $OutDir } else { Join-Path $RepoRoot $OutDir }
$SourceExe = Join-Path $RepoRoot "build\$Preset\native\jarvis_core.exe"

if (-not (Test-Path $SourceExe)) {
    throw "Missing build artifact: $SourceExe. Build preset '$Preset' first."
}

function Find-WinDeployQt {
    if ($env:CMAKE_PREFIX_PATH) {
        foreach ($name in @("windeployqt6.exe", "windeployqt.exe")) {
            $cand = Join-Path $env:CMAKE_PREFIX_PATH "bin\$name"
            if (Test-Path $cand) { return $cand }
        }
    }
    foreach ($name in @("windeployqt6.exe", "windeployqt.exe")) {
        $cmd = Get-Command $name -ErrorAction SilentlyContinue
        if ($cmd) { return $cmd.Source }
    }
    $qtRoot = "C:\Qt"
    if (Test-Path $qtRoot) {
        $kits = Get-ChildItem $qtRoot -Directory -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -match "^6\.(7|8|9|1\d)" } |
            Sort-Object Name -Descending
        foreach ($ver in $kits) {
            $msvc = Get-ChildItem $ver.FullName -Directory -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -match "msvc.*_64" } |
                Sort-Object Name -Descending |
                Select-Object -First 1
            if ($msvc) {
                foreach ($name in @("windeployqt6.exe", "windeployqt.exe")) {
                    $cand = Join-Path $msvc.FullName "bin\$name"
                    if (Test-Path $cand) { return $cand }
                }
            }
        }
    }
    throw "Could not locate windeployqt6.exe or windeployqt.exe."
}

if (Test-Path $StageDir) {
    Remove-Item -Path $StageDir -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $StageDir | Out-Null

$StagedExe = Join-Path $StageDir "jarvis_core.exe"
Copy-Item -Path $SourceExe -Destination $StagedExe -Force

$WinDeployQt = Find-WinDeployQt
Write-Host "Running $WinDeployQt on $StagedExe..."
& $WinDeployQt --release --no-translations --no-opengl-sw --no-system-d3d-compiler $StagedExe
if ($LASTEXITCODE -ne 0) {
    throw "windeployqt failed with exit code $LASTEXITCODE"
}

Copy-Item -Path (Join-Path $RepoRoot "config") -Destination (Join-Path $StageDir "config") -Recurse -Force

$ModelsStage = Join-Path $StageDir "models"
New-Item -ItemType Directory -Force -Path $ModelsStage | Out-Null
Get-ChildItem -Path (Join-Path $RepoRoot "models") -File |
    Where-Object { $_.Name -eq "MANIFEST.json" -or $_.Extension -in @(".onnx", ".json") } |
    Copy-Item -Destination $ModelsStage -Force

$BrainStage = Join-Path $StageDir "brain"
New-Item -ItemType Directory -Force -Path $BrainStage | Out-Null
Copy-Item -Path (Join-Path $RepoRoot "brain\pyproject.toml") -Destination $BrainStage -Force
Copy-Item -Path (Join-Path $RepoRoot "brain\jarvis_brain") -Destination (Join-Path $BrainStage "jarvis_brain") -Recurse -Force
Get-ChildItem -Path $BrainStage -Directory -Recurse -Filter "__pycache__" | Remove-Item -Recurse -Force

if ($IncludeVenv) {
    $VenvSrc = Join-Path $RepoRoot "brain\.venv"
    if (Test-Path $VenvSrc) {
        Copy-Item -Path $VenvSrc -Destination (Join-Path $BrainStage ".venv") -Recurse -Force
    }
}

$ScriptsStage = Join-Path $StageDir "scripts"
New-Item -ItemType Directory -Force -Path $ScriptsStage | Out-Null
Copy-Item -Path (Join-Path $RepoRoot "scripts\setup_dev.ps1") -Destination $ScriptsStage -Force
New-Item -ItemType Directory -Force -Path (Join-Path $StageDir "data") | Out-Null

Write-Host "Smoke-testing staged binary..."
& $StagedExe --smoke-test
if ($LASTEXITCODE -ne 0) {
    throw "Staged smoke-test failed with exit code $LASTEXITCODE"
}

if ($Zip) {
    $ZipPath = "$StageDir.zip"
    if (Test-Path $ZipPath) { Remove-Item -Path $ZipPath -Force }
    Compress-Archive -Path "$StageDir\*" -DestinationPath $ZipPath -Force
    Write-Host "Created archive: $ZipPath"
}

Write-Host "Packaged release cleanly at: $StageDir"
