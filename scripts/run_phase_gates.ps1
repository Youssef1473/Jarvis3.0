param(
    [string]$Preset = "win-release-gates",
    [switch]$SkipRuntimeGates
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path

function Import-BuildEnvironment {
    $cmakeBin = "C:\Qt\Tools\CMake_64\bin"
    if ((Test-Path $cmakeBin) -and ($env:PATH -notlike "*$cmakeBin*")) {
        $env:PATH = "$cmakeBin;$env:PATH"
    }

    $qtPrefix = "C:\Qt\6.7.3\msvc2019_64"
    if (-not $env:CMAKE_PREFIX_PATH -and (Test-Path $qtPrefix)) {
        $env:CMAKE_PREFIX_PATH = $qtPrefix
    }

    if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
        $vcvarsCandidates = @(
            "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
            "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
            "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat",
            "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
        )
        $vcvars = $vcvarsCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
        if ($vcvars) {
            Write-Host "Importing MSVC x64 environment from $vcvars..."
            cmd.exe /c "`"$vcvars`" >nul 2>&1 && set" | ForEach-Object {
                if ($_ -match "^([^=]+)=(.*)$") {
                    [System.Environment]::SetEnvironmentVariable($matches[1], $matches[2], "Process")
                }
            }
        }
    }
}

function Get-ProcessDedicatedVramMb {
    param([int]$ProcessId)
    $samples = Get-Counter "\GPU Process Memory(*)\Dedicated Usage" -ErrorAction SilentlyContinue
    if (-not $samples) {
        return 0.0
    }
    $totalBytes = 0.0
    $prefix = "pid_${ProcessId}_"
    foreach ($s in $samples.CounterSamples) {
        if ($s.InstanceName -like "*$prefix*") {
            $totalBytes += [double]$s.CookedValue
        }
    }
    return [math]::Round($totalBytes / 1MB, 3)
}

function Get-DescendantProcesses {
    param([int]$RootPid)
    $allProcs = Get-CimInstance Win32_Process -ErrorAction SilentlyContinue
    if (-not $allProcs) {
        return @()
    }
    $childrenByParent = @{}
    foreach ($proc in $allProcs) {
        $ppid = [int]$proc.ParentProcessId
        if (-not $childrenByParent.ContainsKey($ppid)) {
            $childrenByParent[$ppid] = New-Object 'System.Collections.Generic.List[object]'
        }
        $childrenByParent[$ppid].Add($proc)
    }

    $descendants = New-Object 'System.Collections.Generic.List[object]'
    $queue = New-Object 'System.Collections.Generic.Queue[int]'
    $visited = New-Object 'System.Collections.Generic.HashSet[int]'
    $queue.Enqueue($RootPid)
    [void]$visited.Add($RootPid)

    while ($queue.Count -gt 0) {
        $currentPid = $queue.Dequeue()
        if ($childrenByParent.ContainsKey($currentPid)) {
            foreach ($child in $childrenByParent[$currentPid]) {
                $childPid = [int]$child.ProcessId
                if ($visited.Add($childPid)) {
                    $descendants.Add($child)
                    $queue.Enqueue($childPid)
                }
            }
        }
    }
    return $descendants.ToArray()
}

Import-BuildEnvironment

$BuildPreset = if ($Preset -eq "win-release-gates") { "win-release" } else { $Preset }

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

Write-Host "Running Python RRF & Indexer benchmark telemetry..."
& $PythonExe (Join-Path $TestsDir "bench_memory_rrf.py")
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

if ($SkipRuntimeGates) {
    exit 0
}

$JarvisCoreExe = Join-Path $RepoRoot "build\$BuildPreset\native\jarvis_core.exe"
if (-not (Test-Path $JarvisCoreExe)) {
    throw "jarvis_core.exe not found at $JarvisCoreExe. Build preset '$BuildPreset' first."
}

Write-Host "Running live Process A (jarvis_core.exe) & Process B (jarvis_brain.main) idle resource gates..."
$coreProc = $null
$descendantPids = @()
try {
    $coreProc = Start-Process -FilePath $JarvisCoreExe -WorkingDirectory $RepoRoot -PassThru
    # Allow Qt startup + 2000ms working-set trim + worker_ready handshake to settle.
    Start-Sleep -Seconds 4

    $coreProc.Refresh()
    if ($coreProc.HasExited) {
        throw "jarvis_core.exe exited prematurely with code $($coreProc.ExitCode)"
    }

    $sampleSeconds = 3
    $cpuStart = [double]$coreProc.CPU
    Start-Sleep -Seconds $sampleSeconds
    $coreProc.Refresh()
    $cpuEnd = [double]$coreProc.CPU

    $logicalCpus = [Environment]::ProcessorCount
    $idleCpuPct = [math]::Round((($cpuEnd - $cpuStart) / ($sampleSeconds * $logicalCpus)) * 100.0, 3)
    $coreRamMb = [math]::Round($coreProc.WorkingSet64 / 1MB, 2)
    $coreVramMb = Get-ProcessDedicatedVramMb -ProcessId $coreProc.Id

    $descendants = @(Get-DescendantProcesses -RootPid $coreProc.Id)
    $descendantPids = @($descendants | ForEach-Object { [int]$_.ProcessId })
    $pythonDescendants = @($descendants | Where-Object { $_.Name -ieq "python.exe" })
    $pythonParentIds = @{}
    foreach ($py in $pythonDescendants) {
        $pythonParentIds[[int]$py.ParentProcessId] = $true
    }
    $brainWmi = $pythonDescendants |
        Where-Object {
            $_.CommandLine -like "*jarvis_brain.main*" -and
            -not $pythonParentIds.ContainsKey([int]$_.ProcessId)
        } |
        Select-Object -First 1
    if (-not $brainWmi) {
        throw "Process B leaf worker (python.exe *jarvis_brain.main*) not found among $($descendants.Count) descendant(s) of jarvis_core.exe (PID $($coreProc.Id))."
    }
    $brainProc = Get-Process -Id ([int]$brainWmi.ProcessId)
    $brainRamMb = [math]::Round($brainProc.WorkingSet64 / 1MB, 2)
    $brainVramMb = Get-ProcessDedicatedVramMb -ProcessId $brainProc.Id

    Write-Host ("[Gate] Process A (jarvis_core.exe, PID {0}) Idle CPU: {1:N3}% (gate < 1.0%)" -f $coreProc.Id, $idleCpuPct)
    Write-Host ("[Gate] Process A (jarvis_core.exe, PID {0}) Resident RAM: {1:N2} MB (gate < 60.0 MB)" -f $coreProc.Id, $coreRamMb)
    Write-Host ("[Gate] Process A (jarvis_core.exe, PID {0}) Dedicated VRAM: {1:N3} MB (gate == 0.0 MB)" -f $coreProc.Id, $coreVramMb)
    Write-Host ("[Gate] Process B (jarvis_brain.main, PID {0}) Idle RAM: {1:N2} MB (gate < 250.0 MB)" -f $brainProc.Id, $brainRamMb)
    Write-Host ("[Gate] Process B (jarvis_brain.main, PID {0}) Dedicated VRAM: {1:N3} MB (gate == 0.0 MB)" -f $brainProc.Id, $brainVramMb)

    if ($idleCpuPct -ge 1.0) { throw "Process A Idle CPU gate failed: $idleCpuPct% >= 1.0%" }
    if ($coreRamMb -ge 60.0) { throw "Process A RAM gate failed: $coreRamMb MB >= 60.0 MB" }
    if ($coreVramMb -gt 0.0) { throw "Process A VRAM gate failed: $coreVramMb MB > 0.0 MB" }
    if ($brainRamMb -ge 250.0) { throw "Process B RAM gate failed: $brainRamMb MB >= 250.0 MB" }
    if ($brainVramMb -gt 0.0) { throw "Process B VRAM gate failed: $brainVramMb MB > 0.0 MB" }

    Write-Host "All AGENTS.md Section 1 runtime & benchmark gates PASSED."
} finally {
    $cleanupPids = New-Object 'System.Collections.Generic.HashSet[int]'
    foreach ($dpid in $descendantPids) {
        [void]$cleanupPids.Add($dpid)
    }
    if ($coreProc) {
        $liveDescendants = @(Get-DescendantProcesses -RootPid $coreProc.Id)
        foreach ($d in $liveDescendants) {
            [void]$cleanupPids.Add([int]$d.ProcessId)
        }
        if (-not $coreProc.HasExited) {
            Stop-Process -Id $coreProc.Id -Force -ErrorAction SilentlyContinue
        }
    }
    foreach ($cpid in $cleanupPids) {
        Stop-Process -Id $cpid -Force -ErrorAction SilentlyContinue
    }
}
