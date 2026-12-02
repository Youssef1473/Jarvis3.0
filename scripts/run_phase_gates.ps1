param(
    [string]$Preset = "win-release"
)

$ErrorActionPreference = "Stop"
$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")

Write-Host "Running CTest for preset '$Preset'..."
Push-Location $RepoRoot
try {
    ctest --preset $Preset --output-on-failure
    $ctestExit = $LASTEXITCODE
} finally {
    Pop-Location
}
if ($ctestExit -ne 0) { exit $ctestExit }

$VenvPython = Join-Path $RepoRoot "brain\.venv\Scripts\python.exe"
$PythonExe = if (Test-Path $VenvPython) { $VenvPython } else { "python" }
$TestsDir = Join-Path $RepoRoot "brain\tests"
$BuildDir = Join-Path $RepoRoot "build"
if (-not (Test-Path $BuildDir)) {
    New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null
}
$PytestTemp = Join-Path $BuildDir ".pytest_tmp"

Write-Host "Running Python pytest gates using $PythonExe..."
& $PythonExe -m pytest $TestsDir -p no:cacheprovider --basetemp $PytestTemp -q --tb=short
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
