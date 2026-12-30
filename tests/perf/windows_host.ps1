# SPDX-License-Identifier: Apache-2.0
# W-06: performance gate for this PC as a Core on Windows (app-host profile).
# Starts fidenne-cored with serving on, measures idle CPU/RSS/wakeups, then
# streams one original and one opus-256 track paced to real time, and checks
# the result with gate.py --profile app-host. No administrator rights, no ETW.
# Windows PowerShell 5.1 compatible: no PowerShell 7-only operators.
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File tests\perf\windows_host.ps1 `
#     -Build build -Work C:\temp\fidenne-winperf -Out C:\temp\fidenne-winperf\result.json
#   ... -SelfTest
# Exit codes: 0 pass, 1 gate breach, 2 error / core ended, 3 not valid (sleep gap), 4 no address.
[CmdletBinding()]
param(
    [string]$Build = "",
    [string]$Work = "",
    [double]$IdleMinutes = 60,
    [double]$StreamMinutes = 60,
    [string]$Out = "",
    [int]$Tracks = 1000,
    [int]$Port = 19446,
    [switch]$SelfTest
)

$RepoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)

$script:Build = $Build
$script:Work = $Work
$script:Port = $Port
$script:ConfigDir = ""
if (-not [string]::IsNullOrWhiteSpace($Work)) {
    $script:ConfigDir = Join-Path $Work 'config'
}
$script:CoreProc = $null
$script:DaemonPid = 0
$script:Endpoint = ""
$script:CoreStarted = $false
$script:CoreStopped = $false
$script:CoreId = ""
$script:CoreVersion = ""
$script:LanIp = ""
$script:TrackId = ""
$script:LibraryTracks = 0
$script:IdleCpuPerS = 0.0
$script:IdleFdStart = 0
$script:IdleThreadsStart = 0
$script:AbortCode = 0
$script:AbortMessage = ""
$script:CpuCumulative = 0.0
$script:CpuLastSeen = @{}
$script:RunStarted = $false
# Exactly the eight W-06 budgets. Other app-host budgets belong to separate soak/load tests.
$RequiredMetrics = 'idle.cpu_pct,idle.rss_mib,idle.wakeups_per_s,stream.original_cpu_pct,stream.opus256_cpu_pct,leak.fd_delta,leak.threads_delta,leak.restarts'
$script:LastCheck = 0.0
$script:LastLoad = -30.0
$script:LoadTotal = 0.0
$script:LoadCount = 0

function New-RunDirectory {
    param([string]$Parent)
    $root = [System.IO.Path]::GetFullPath($Parent)
    [void][System.IO.Directory]::CreateDirectory($root)
    $child = Join-Path $root ('w06-' + [guid]::NewGuid().ToString('N'))
    # Exclusive creation. Never clean or reuse an existing config, library, or client state.
    $created = New-Item -ItemType Directory -Path $child -ErrorAction Stop
    return $created.FullName
}

function Test-RunBoundary {
    param([bool]$Exited, [double]$Gap)
    if ($Exited) { return 2 }
    if ($Gap -gt 30) { return 3 }
    return 0
}

function Assert-RunContinuous {
    $now = $script:RunClock.Elapsed.TotalSeconds
    $script:AbortCode = Test-RunBoundary $script:CoreProc.HasExited ($now - $script:LastCheck)
    if ($script:AbortCode -eq 2) { throw 'core ended' }
    if ($script:AbortCode -eq 3) { throw 'not valid' }
    $script:LastCheck = $now
    if ($now - $script:LastLoad -ge 30.0) {
        $load = Get-HostLoadSample
        if ($null -ne $load) {
            $script:LoadTotal += $load
            $script:LoadCount++
        }
        $script:LastLoad = $now
    }
}

function Test-FetchResult {
    param($Result, [int]$Code, [string]$Tier)
    if ($Code -ne 0 -or !$Result -or $Result.ok -ne $true -or
        $Result.ticket.effective_tier -ne $Tier -or $Result.received -le 0) { return $false }
    if ($Tier -eq 'opus-256') {
        return ($Result.opus.valid -eq $true -and [Math]::Abs([double]$Result.opus.seconds - 60.0) -lt 0.1)
    }
    return $Tier -eq 'original'
}

function Resolve-Python {
    foreach ($candidate in @('python', 'python3')) {
        try {
            $probe = & $candidate -c "import sys; print(sys.version)" 2>$null
        } catch {
            continue
        }
        if ($LASTEXITCODE -eq 0 -and $probe) {
            return $candidate
        }
    }
    return $null
}

function Write-JsonFile {
    param(
        [string]$Path,
        [object]$Object
    )
    $parent = Split-Path -Parent $Path
    if (-not [string]::IsNullOrWhiteSpace($parent)) {
        if (-not (Test-Path -LiteralPath $parent)) {
            [void][System.IO.Directory]::CreateDirectory($parent)
        }
    }
    $text = $Object | ConvertTo-Json -Depth 10
    $encoding = New-Object System.Text.UTF8Encoding($false)
    $bytes = $encoding.GetBytes($text)
    $file = [System.IO.File]::Open($Path, [System.IO.FileMode]::CreateNew)
    try { $file.Write($bytes, 0, $bytes.Length) } finally { $file.Dispose() }
}

function Get-Median {
    param(
        [double[]]$Values
    )
    if (-not $Values -or $Values.Count -eq 0) {
        return $null
    }
    $sorted = @($Values | Sort-Object)
    $mid = [int][Math]::Floor($sorted.Count / 2.0)
    if (($sorted.Count % 2) -eq 1) {
        return [double]$sorted[$mid]
    }
    return ([double]$sorted[$mid - 1] + [double]$sorted[$mid]) / 2.0
}

function Test-PrivateIPv4 {
    param(
        [string]$Ip
    )
    if ([string]::IsNullOrWhiteSpace($Ip)) {
        return $false
    }
    try {
        $addr = [System.Net.IPAddress]::Parse($Ip)
    } catch {
        return $false
    }
    if ($addr.AddressFamily -ne [System.Net.Sockets.AddressFamily]::InterNetwork) {
        return $false
    }
    $parts = $Ip.Split('.')
    if ($parts.Count -ne 4) {
        return $false
    }
    $first = 0
    $second = 0
    if (-not [int]::TryParse($parts[0], [ref]$first)) {
        return $false
    }
    if (-not [int]::TryParse($parts[1], [ref]$second)) {
        return $false
    }
    if ($first -eq 127) {
        return $false
    }
    if ($first -eq 10) {
        return $true
    }
    if ($first -eq 192 -and $second -eq 168) {
        return $true
    }
    if ($first -eq 172 -and $second -ge 16 -and $second -le 31) {
        return $true
    }
    return $false
}

function Find-PrivateLanIp {
    param(
        [object]$Status
    )
    if (-not $Status -or -not $Status.server -or -not $Status.server.bindings) {
        return ""
    }
    foreach ($binding in $Status.server.bindings) {
        if ($binding.class -eq 'lan' -and (Test-PrivateIPv4 $binding.ip)) {
            return $binding.ip
        }
    }
    foreach ($binding in $Status.server.bindings) {
        if (Test-PrivateIPv4 $binding.ip) {
            return $binding.ip
        }
    }
    return ""
}

function Get-WorkerPids {
    $pids = @()
    if ($script:DaemonPid -le 0) {
        return $pids
    }
    $workers = @(Get-CimInstance Win32_Process -Filter "Name = 'fidenne-scan-worker.exe'" -ErrorAction Stop | Where-Object { $_.ParentProcessId -eq $script:DaemonPid })
    foreach ($worker in $workers) {
        if ($worker.ProcessId) { $pids += $worker.ProcessId }
    }
    return $pids
}

function Get-ProcessSample {
    $pids = @()
    if ($script:DaemonPid -gt 0) {
        $pids += $script:DaemonPid
    }
    $pids += @(Get-WorkerPids)
    $rssMiB = 0.0
    $handles = 0
    $threads = 0
    foreach ($pidValue in $pids) {
        $procObj = Get-Process -Id $pidValue -ErrorAction Stop
        if ($null -eq $procObj.TotalProcessorTime -or $procObj.WorkingSet64 -le 0 -or
            $procObj.HandleCount -le 0 -or !$procObj.Threads.Count) { throw 'incomplete process sample' }
        $curCpu = $procObj.TotalProcessorTime.TotalSeconds
        $key = "$pidValue"
        if ($script:CpuLastSeen.ContainsKey($key)) {
            $delta = $curCpu - $script:CpuLastSeen[$key]
            if ($delta -lt 0) { throw 'process CPU counter decreased' }
            $script:CpuCumulative += $delta
        } elseif ($script:CpuLastSeen.Count -gt 0 -and $script:RunStarted) {
            $script:CpuCumulative += $curCpu   # worker launched during sampling
        }
        $script:CpuLastSeen[$key] = $curCpu
        $rssMiB += $procObj.WorkingSet64 / 1048576.0
        $handles += $procObj.HandleCount
        $threads += $procObj.Threads.Count
    }
    $script:RunStarted = $true
    return @{
        Pids = $pids
        CpuCumulative = $script:CpuCumulative
        RssMiB = $rssMiB
        Handles = $handles
        Threads = $threads
    }
}

function Get-WakeupCounter {
    $pids = @()
    if ($script:DaemonPid -gt 0) {
        $pids += $script:DaemonPid
    }
    $pids += @(Get-WorkerPids)
    if ($pids.Count -eq 0) {
        return $null
    }
    try {
        $rows = @(Get-CimInstance Win32_PerfRawData_PerfProc_Thread -ErrorAction Stop | Where-Object { $pids -contains $_.IDProcess })
    } catch {
        return $null
    }
    if ($rows.Count -eq 0) {
        return $null
    }
    $sum = [uint64]0
    foreach ($pidValue in $pids) {
        if ($rows.IDProcess -notcontains $pidValue) { return $null }
    }
    foreach ($row in $rows) {
        if ($null -eq $row.ContextSwitchesPersec) { return $null }
        $sum += [uint64]$row.ContextSwitchesPersec
    }
    return $sum
}

function Get-HostLoadSample {
    try {
        $sample = Get-CimInstance Win32_PerfFormattedData_PerfOS_Processor -Filter "Name = '_Total'" -ErrorAction Stop
        if ($null -ne $sample.PercentProcessorTime) { return [double]$sample.PercentProcessorTime }
    } catch {
    }
    return $null
}

function Invoke-AdminCall {
    param(
        [string]$Endpoint,
        [string]$Json
    )
    if ([string]::IsNullOrWhiteSpace($Endpoint)) {
        return $null
    }
    $pipeName = $Endpoint
    if ($pipeName.StartsWith("\\.\pipe\")) {
        $pipeName = $pipeName.Substring(9)
    }
    $stream = $null
    try {
        $stream = New-Object System.IO.Pipes.NamedPipeClientStream('.', $pipeName, [System.IO.Pipes.PipeDirection]::InOut)
        $stream.Connect(5000)
        $bytes = [System.Text.Encoding]::UTF8.GetBytes($Json + "`n")
        $stream.Write($bytes, 0, $bytes.Length)
        $stream.Flush()
        $byteList = New-Object System.Collections.Generic.List[byte]
        while ($true) {
            $b = $stream.ReadByte()
            if ($b -lt 0) {
                break
            }
            if ($b -eq 10) {
                break
            }
            $byteList.Add([byte]$b)
        }
        $stream.Close()
        $stream.Dispose()
        if ($byteList.Count -eq 0) {
            return $null
        }
        $text = [System.Text.Encoding]::UTF8.GetString($byteList.ToArray())
        if ([string]::IsNullOrWhiteSpace($text)) {
            return $null
        }
        return ($text | ConvertFrom-Json)
    } catch {
        if ($stream) {
            try { $stream.Close() } catch { }
            try { $stream.Dispose() } catch { }
        }
        return $null
    }
}

function Get-CoreStatus {
    try {
        $outLines = & (Join-Path $script:Build 'fidenne-core.exe') status --json 2>$null
        if ($LASTEXITCODE -ne 0) {
            return $null
        }
        if (-not $outLines) {
            return $null
        }
        $text = $outLines -join "`n"
        if ([string]::IsNullOrWhiteSpace($text)) {
            return $null
        }
        return ($text | ConvertFrom-Json)
    } catch {
        return $null
    }
}

function Stop-CoreGracefully {
    if (-not $script:CoreProc) {
        $script:CoreStopped = $true
        return $true
    }
    if ($script:CoreStopped) {
        return $true
    }
    $proc = $script:CoreProc
    if ($proc.HasExited) {
        $script:CoreStopped = $true
        Write-Host "core ended"
        return $false   # even exit 0 before our stop event invalidates the run
    }
    try {
        $event = [System.Threading.EventWaitHandle]::OpenExisting("Local\fidenne-core-stop-$($proc.Id)")
        $null = $event.Set()
        $event.Close()
    } catch {
        Write-Host "windows_host: could not open stop event for pid $($proc.Id)"
        return $false
    }
    $exited = $proc.WaitForExit(10000)
    if (-not $exited) {
        try { $proc.Kill() } catch { }
        $null = $proc.WaitForExit(5000)
        Write-Host "windows_host: core did not exit, killed"
        return $false
    }
    $script:CoreStopped = $true
    if ($proc.ExitCode -ne 0) {
        Write-Host "core exit code $($proc.ExitCode)"
        return $false
    }
    return $true
}

function Pair-Device {
    param(
        [string]$StateFile
    )
    $reply = Invoke-AdminCall $script:Endpoint '{"cmd":"pair.open"}'
    if (-not $reply -or $reply.ok -ne $true -or [string]::IsNullOrWhiteSpace($reply.code)) {
        Write-Host "windows_host: pair.open failed"
        return $false
    }
    $code = $reply.code
    $coreId = $reply.core_id
    if ([string]::IsNullOrWhiteSpace($coreId)) {
        $coreId = $script:CoreId
    }
    $clientExe = Join-Path $script:Build 'fidenne-core-client.exe'
    $out = & $clientExe --state $StateFile pair $script:LanIp $script:Port $code --core-id $coreId 2>&1
    $exitCode = $LASTEXITCODE
    $joined = ""
    if ($out) {
        $joined = $out -join "`n"
    }
    if ($exitCode -ne 0 -or $joined -notmatch '"paired":true') {
        Write-Host "windows_host: pairing $StateFile failed"
        return $false
    }
    return $true
}

function Run-StreamSubphase {
    param(
        [string]$Tier,
        [string]$StateFile,
        [double]$DurationSec
    )
    $startSample = Get-ProcessSample
    $startCpuCum = $startSample.CpuCumulative
    $phaseSw = [System.Diagnostics.Stopwatch]::StartNew()
    $audioDelivered = 0.0
    $okCount = 0
    $clientExe = Join-Path $script:Build 'fidenne-core-client.exe'
    $outFile = Join-Path $script:Work ("fetch-" + $Tier + ".bin")
    while ($phaseSw.Elapsed.TotalSeconds -lt $DurationSec) {
        Assert-RunContinuous
        $fetchStart = $phaseSw.Elapsed.TotalSeconds
        $fetchOut = & $clientExe --state $StateFile fetch $script:TrackId $Tier $outFile 2>$null
        $fetchCode = $LASTEXITCODE
        Assert-RunContinuous
        $parsed = $null
        if ($fetchOut) {
            $lastLine = $fetchOut | Select-Object -Last 1
            try {
                $parsed = $lastLine | ConvertFrom-Json
            } catch {
                $parsed = $null
            }
        }
        if (!(Test-FetchResult $parsed $fetchCode $Tier)) { throw "invalid $Tier fetch" }
        $okCount += 1
        if ($Tier -eq 'opus-256') {
            $audioDelivered += [double]$parsed.opus.seconds
        } else {
            $audioDelivered += 60.0
        }
        $elapsedSinceFetch = $phaseSw.Elapsed.TotalSeconds - $fetchStart
        $remainingPace = 60.0 - $elapsedSinceFetch
        while ($remainingPace -gt 0 -and $phaseSw.Elapsed.TotalSeconds -lt $DurationSec) {
            $chunk = [Math]::Min(5.0, $remainingPace)
            $chunk = [Math]::Min($chunk, $DurationSec - $phaseSw.Elapsed.TotalSeconds)
            if ($chunk -le 0) {
                break
            }
            Start-Sleep -Milliseconds ([int][Math]::Max(50, [Math]::Round($chunk * 1000.0)))
            Assert-RunContinuous
            $remainingPace = 60.0 - ($phaseSw.Elapsed.TotalSeconds - $fetchStart)
        }
    }
    Assert-RunContinuous
    $endSample = Get-ProcessSample
    $winS = $phaseSw.Elapsed.TotalSeconds
    $cpuDelta = $endSample.CpuCumulative - $startCpuCum
    $cpuPct = $null
    if ($audioDelivered -gt 0) {
        $cpuPct = [Math]::Max(0.0, ($cpuDelta - $script:IdleCpuPerS * $winS) / $audioDelivered * 100.0)
    }
    return @{
        CpuPct = $cpuPct
        AudioDelivered = $audioDelivered
        WindowS = $winS
        CpuDeltaS = $cpuDelta
        OkCount = $okCount
    }
}

function Run-SelfTest {
    param(
        [string]$Py
    )
    $tmpBase = [System.IO.Path]::GetTempPath()
    $dir = Join-Path $tmpBase ("fidenne-winperf-selftest-" + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $exitCode = 1
    try {
        $goodMetrics = [ordered]@{
            'idle.cpu_pct' = 0.1
            'idle.rss_mib' = 20
            'idle.wakeups_per_s' = 1.0
            'stream.original_cpu_pct' = 0.5
            'stream.opus256_cpu_pct' = 4.0
            'leak.fd_delta' = 0
            'leak.threads_delta' = 0
            'leak.restarts' = 0
        }
        $badMetrics = [ordered]@{
            'idle.cpu_pct' = 0.5
            'idle.rss_mib' = 50
            'idle.wakeups_per_s' = 1.0
            'stream.original_cpu_pct' = 0.5
            'stream.opus256_cpu_pct' = 4.0
            'leak.fd_delta' = 0
            'leak.threads_delta' = 0
            'leak.restarts' = 0
        }
        $hostInfo = [ordered]@{
            os = 'Windows'
            arch = 'x64'
            cpus = 1
            cpu_model = 'selftest'
            core_version = '0.0.0-selftest'
            machine_class = 'windows-desktop'
        }
        $good = [ordered]@{
            kind = 'windows_host'
            host = $hostInfo
            host_load = [ordered]@{ avg_system_cpu_pct = 0.0 }
            duration_s = 360
            library_tracks = 0
            metrics = $goodMetrics
            not_measured = [ordered]@{}
        }
        $bad = [ordered]@{
            kind = 'windows_host'
            host = $hostInfo
            host_load = [ordered]@{ avg_system_cpu_pct = 0.0 }
            duration_s = 360
            library_tracks = 0
            metrics = $badMetrics
            not_measured = [ordered]@{}
        }
        $goodPath = Join-Path $dir 'good.json'
        $badPath = Join-Path $dir 'bad.json'
        Write-JsonFile $goodPath $good
        Write-JsonFile $badPath $bad
        $gate = Join-Path $RepoRoot 'tests\perf\gate.py'
        & $Py $gate --profile app-host --strict --only $RequiredMetrics $goodPath | Out-Host
        if ($LASTEXITCODE -ne 0) { throw 'good result' }
        & $Py $gate --profile app-host --strict --only $RequiredMetrics $badPath | Out-Host
        if ($LASTEXITCODE -ne 1) { throw 'breach' }
        foreach ($name in $RequiredMetrics.Split(',')) {
            $value = $goodMetrics[$name]
            $goodMetrics[$name] = $null
            $missing = Join-Path $dir ($name + '.json')
            Write-JsonFile $missing $good
            & $Py $gate --profile app-host --strict --only $RequiredMetrics $missing | Out-Null
            if ($LASTEXITCODE -ne 1) { throw "missing $name passed" }
            $goodMetrics[$name] = $value
        }
        if ((Get-Median @(8,2,1)) -ne 2 -or (Get-Median @(1,2,6,8)) -ne 4) { throw 'median' }
        if ((Test-RunBoundary $true 0) -ne 2 -or (Test-RunBoundary $false 30) -ne 0 -or
            (Test-RunBoundary $false 30.01) -ne 3) { throw 'phase boundary' }
        $fixture = @{ok=$true; received=42; ticket=@{effective_tier='opus-256'}; opus=@{valid=$true; seconds=60.0}}
        if (!(Test-FetchResult $fixture 0 'opus-256') -or (Test-FetchResult $fixture 1 'opus-256') -or
            (Test-FetchResult $fixture 0 'original')) { throw 'fetch status or tier' }
        $fixture.opus.valid = $false
        if (Test-FetchResult $fixture 0 'opus-256') { throw 'invalid decoder' }
        $saved = Join-Path $dir 'config'
        [void][System.IO.Directory]::CreateDirectory($saved)
        $marker = Join-Path $saved 'keep'
        [System.IO.File]::WriteAllText($marker, 'intact')
        $first = New-RunDirectory $dir
        $second = New-RunDirectory $dir
        if ($first -eq $second -or [System.IO.File]::ReadAllText($marker) -ne 'intact') { throw 'workspace reuse' }
        $refused = $false
        try { Write-JsonFile $marker $good } catch { $refused = $true }
        if (!$refused -or [System.IO.File]::ReadAllText($marker) -ne 'intact') { throw 'overwrote result' }
        Write-Host 'self-test: PASS (good/breach, 8 missing metrics, medians, early stop/gap, fetch validation, file safety)'
        $exitCode = 0
    } catch {
        Write-Host "self-test: FAIL ($($_.Exception.Message))"
        $exitCode = 1
    } finally {
        Remove-Item -Recurse -Force -LiteralPath $dir -ErrorAction SilentlyContinue
    }
    return $exitCode
}

$py = Resolve-Python
if (-not $py) {
    Write-Host "windows_host: no working python or python3 found"
    exit 2
}

if ($SelfTest) {
    exit (Run-SelfTest $py)
}

if ([string]::IsNullOrWhiteSpace($Build) -or [string]::IsNullOrWhiteSpace($Work) -or [string]::IsNullOrWhiteSpace($Out)) {
    Write-Host "windows_host: -Build, -Work and -Out are required"
    exit 2
}

$coredExe = Join-Path $Build 'fidenne-cored.exe'
$cliExe = Join-Path $Build 'fidenne-core.exe'
$clientExe = Join-Path $Build 'fidenne-core-client.exe'
if (-not (Test-Path $coredExe) -or -not (Test-Path $cliExe) -or -not (Test-Path $clientExe)) {
    Write-Host "windows_host: missing fidenne-cored.exe, fidenne-core.exe or fidenne-core-client.exe in $Build"
    exit 2
}

$existing = Get-Process -Name fidenne-cored -ErrorAction SilentlyContinue
if ($existing) {
    Write-Host "windows_host: fidenne-cored already running"
    exit 2
}

if ((Test-Path -LiteralPath (Join-Path $Work 'HOLD-ACTIVE.txt')) -or (Test-Path -LiteralPath (Join-Path $RepoRoot 'HOLD-ACTIVE.txt'))) {
    Write-Host "windows_host: HOLD-ACTIVE.txt present, refusing to run"
    exit 2
}

try {
    (Get-Process -Id $PID).PriorityClass = 'BelowNormal'
} catch {
}

try {
    if (Test-Path -LiteralPath $Out) { throw 'result path already exists' }
    $script:Work = New-RunDirectory $Work
    $script:ConfigDir = Join-Path $Work 'config'
    foreach ($sub in @('config', 'music', 'state', 'logs')) {
        [void][System.IO.Directory]::CreateDirectory((Join-Path $Work $sub))
    }
} catch {
    Write-Host "windows_host: workspace unavailable: $($_.Exception.Message)"
    exit 2
}

& $py (Join-Path $RepoRoot 'tests\perf\gen_library.py') tree (Join-Path $Work 'music') --tracks $Tracks
if ($LASTEXITCODE -ne 0) {
    Write-Host "windows_host: gen_library tree failed"
    exit 2
}
& $py (Join-Path $RepoRoot 'tests\perf\gen_library.py') audio (Join-Path $Work 'music\perf-tone.flac') --seconds 60 --title 'Perf Tone'
if ($LASTEXITCODE -ne 0) {
    Write-Host "windows_host: gen_library audio failed"
    exit 2
}

$exitCode = 0
$abort = $false
$runSw = $null
$status = $null
$lanIp = ""
$libraryTracks = $Tracks + 1
$idleCpuPct = $null
$idleRssMiB = $null
$idleWakeups = $null
$originalCpuPct = $null
$opusCpuPct = $null
$leakFdDelta = 0
$leakThreadsDelta = 0
$notMeasured = @{}

try {
    $env:FIDENNE_CONFIG_DIR = $script:ConfigDir
    $stderrLog = Join-Path $Work 'logs\cored-stderr.log'
    New-Item -ItemType File -Force -Path $stderrLog | Out-Null
    $global:StderrLogPath = $stderrLog
    $global:ReadyLine = $null
    $global:ReadySeen = $false

    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $coredExe
    $psi.Arguments = ''
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.WorkingDirectory = $Work
    try { $psi.Environment.Clear() } catch { }
    foreach ($envKey in @('SystemRoot', 'LOCALAPPDATA', 'USERPROFILE', 'TEMP')) {
        $envValue = [System.Environment]::GetEnvironmentVariable($envKey)
        if ($null -ne $envValue) {
            $psi.Environment[$envKey] = $envValue
        }
    }
    $psi.Environment['FIDENNE_HOST_TYPE'] = 'app'
    $psi.Environment['FIDENNE_CONFIG_DIR'] = $script:ConfigDir
    $psi.Environment['FIDENNE_SERVE_ENABLED'] = 'true'
    $psi.Environment['FIDENNE_MUSIC_ROOTS'] = Join-Path $Work 'music'
    $psi.Environment['FIDENNE_BIND_MODE'] = 'lan_only'
    $psi.Environment['FIDENNE_MAX_STREAMS'] = '2'
    $psi.Environment['FIDENNE_MAX_TRANSCODES'] = '1'
    $psi.Environment['FIDENNE_STATUS_PAGE_ENABLED'] = 'false'
    $psi.Environment['FIDENNE_MDNS_ENABLED'] = 'true'
    $psi.Environment['FIDENNE_PORT'] = "$Port"
    $psi.Environment['FIDENNE_PARENT_PID'] = "$PID"

    $proc = New-Object System.Diagnostics.Process
    $proc.StartInfo = $psi
    try {
        $null = $proc.Start()
    } catch {
        Write-Host "windows_host: failed to start fidenne-cored"
        $exitCode = 2
        $abort = $true
    }

    if (-not $abort) {
        $script:CoreProc = $proc
        $script:CoreStarted = $true
        $script:DaemonPid = $proc.Id
        Register-ObjectEvent -InputObject $proc -EventName OutputDataReceived -Action { if ($EventArgs.Data -and -not $global:ReadySeen) { $global:ReadyLine = $EventArgs.Data; $global:ReadySeen = $true } } | Out-Null
        Register-ObjectEvent -InputObject $proc -EventName ErrorDataReceived -Action { if ($EventArgs.Data) { try { [System.IO.File]::AppendAllText($global:StderrLogPath, $EventArgs.Data + "`n", (New-Object System.Text.UTF8Encoding($false))) } catch { } } } | Out-Null
        $proc.BeginOutputReadLine()
        $proc.BeginErrorReadLine()
        $readySw = [System.Diagnostics.Stopwatch]::StartNew()
        while (-not $global:ReadySeen -and $readySw.Elapsed.TotalSeconds -lt 20) {
            if ($proc.HasExited) {
                break
            }
            Start-Sleep -Milliseconds 100
        }
        if ($proc.HasExited -or -not $global:ReadySeen) {
            Write-Host "core ended"
            $exitCode = 2
            $abort = $true
        } else {
            $readyJson = $null
            try {
                $readyJson = $global:ReadyLine | ConvertFrom-Json
            } catch {
                $readyJson = $null
            }
            if (-not $readyJson -or $readyJson.ready -ne $true -or [string]::IsNullOrWhiteSpace($readyJson.endpoint)) {
                Write-Host "core ended"
                $exitCode = 2
                $abort = $true
            } else {
                $script:Endpoint = $readyJson.endpoint
            }
        }
    }

    if (-not $abort) {
        $scanSw = [System.Diagnostics.Stopwatch]::StartNew()
        while ($scanSw.Elapsed.TotalSeconds -lt 600) {
            if ($script:CoreProc.HasExited) {
                Write-Host "core ended"
                $exitCode = 2
                $abort = $true
                break
            }
            $status = Get-CoreStatus
            if ($status -and $status.scanner -and $status.scanner.scanning -eq $false -and $status.scanner.last_scan_ms -gt 0) {
                break
            }
            Start-Sleep -Seconds 2
        }
        if (-not $abort) {
            if (-not $status -or -not $status.scanner -or $status.scanner.scanning -ne $false -or $status.scanner.last_scan_ms -le 0) {
                Write-Host "windows_host: scan did not finish"
                $exitCode = 2
                $abort = $true
            } else {
                $lanIp = Find-PrivateLanIp $status
                $script:LanIp = $lanIp
                if ([string]::IsNullOrWhiteSpace($lanIp)) {
                    Write-Host "no address to listen on"
                    $exitCode = 4
                    $abort = $true
                } else {
                    $script:CoreId = $status.core_id
                    $script:CoreVersion = $status.version
                    if ($status.roots) {
                        $trackSum = 0
                        foreach ($root in $status.roots) {
                            if ($null -ne $root.tracks) {
                                $trackSum += [int]$root.tracks
                            }
                        }
                        if ($trackSum -ne $Tracks + 1) { throw 'incomplete test library' }
                        $libraryTracks = $trackSum
                    } else {
                        throw 'missing test library'
                    }
                }
            }
        }
    }

    if (-not $abort) {
        $script:RunClock = [System.Diagnostics.Stopwatch]::StartNew()
        $runSw = $script:RunClock
        Assert-RunContinuous
        if ($IdleMinutes -gt 0) {
            $durationSec = $IdleMinutes * 60.0
            $startSample = Get-ProcessSample
            $startCpuCum = $startSample.CpuCumulative
            $script:IdleFdStart = $startSample.Handles
            $script:IdleThreadsStart = $startSample.Threads
            $startWake = Get-WakeupCounter
            $rssValues = @()
            $idleSw = [System.Diagnostics.Stopwatch]::StartNew()
            while ($idleSw.Elapsed.TotalSeconds -lt $durationSec) {
                Assert-RunContinuous
                $sample = Get-ProcessSample
                $rssValues += $sample.RssMiB
                $remaining = $durationSec - $idleSw.Elapsed.TotalSeconds
                if ($remaining -le 0) {
                    break
                }
                $sleepSec = [Math]::Min(5.0, $remaining)
                Start-Sleep -Milliseconds ([int][Math]::Max(1, [Math]::Round($sleepSec * 1000.0)))
            }
            if (-not $abort) {
                Assert-RunContinuous
                $endSample = Get-ProcessSample
                $endCpuCum = $endSample.CpuCumulative
                $endWake = Get-WakeupCounter
                $elapsedS = $idleSw.Elapsed.TotalSeconds
                Assert-RunContinuous
                if ($elapsedS -gt 0) {
                    $idleCpuPct = ($endCpuCum - $startCpuCum) / $elapsedS * 100.0
                    $script:IdleCpuPerS = $idleCpuPct / 100.0
                } else {
                    $notMeasured['idle.cpu_pct'] = 'idle elapsed time was zero'
                }
                if ($rssValues.Count -gt 0) {
                    $idleRssMiB = Get-Median $rssValues
                } else {
                    $notMeasured['idle.rss_mib'] = 'no idle samples'
                }
                if ($null -ne $startWake -and $null -ne $endWake -and $elapsedS -gt 0) {
                    if ($endWake -ge $startWake) {
                        $idleWakeups = ([double]($endWake - $startWake)) / $elapsedS
                    } else {
                        $notMeasured['idle.wakeups_per_s'] = 'wakeup counter decreased'
                    }
                } else {
                    $notMeasured['idle.wakeups_per_s'] = 'Win32_PerfRawData_PerfProc_Thread returned no rows for daemon/worker PIDs'
                }
            }
        } else {
            $sample0 = Get-ProcessSample
            $script:IdleFdStart = $sample0.Handles
            $script:IdleThreadsStart = $sample0.Threads
            $script:IdleCpuPerS = 0.0
            $notMeasured['idle.cpu_pct'] = 'IdleMinutes <= 0'
            $notMeasured['idle.rss_mib'] = 'IdleMinutes <= 0'
            $notMeasured['idle.wakeups_per_s'] = 'IdleMinutes <= 0'
        }

        if (-not $abort -and $StreamMinutes -gt 0) {
            $pairAOk = Pair-Device (Join-Path $Work 'state\a.json')
            if (-not $pairAOk) {
                $exitCode = 2
                $abort = $true
            } else {
                $pairBOk = Pair-Device (Join-Path $Work 'state\b.json')
                if (-not $pairBOk) {
                    $exitCode = 2
                    $abort = $true
                }
            }
            if (-not $abort) {
                $libDb = Join-Path $Work 'config\library.db'
                $lookupScript = @'
from pathlib import Path
import sqlite3, sys
uri = Path(sys.argv[1]).resolve().as_uri() + '?mode=ro'
con = sqlite3.connect(uri, uri=True)
row = con.execute("SELECT track_id FROM tracks WHERE title = 'Perf Tone' LIMIT 1").fetchone()
print(row[0] if row else '')
'@
                $tidOut = $lookupScript | & $py - $libDb 2>$null
                $trackFound = $false
                if ($tidOut) {
                    $tid = ($tidOut | Select-Object -Last 1).Trim()
                    if (-not [string]::IsNullOrWhiteSpace($tid)) {
                        $script:TrackId = $tid
                        $trackFound = $true
                    }
                }
                if (-not $trackFound -or [string]::IsNullOrWhiteSpace($script:TrackId)) {
                    Write-Host "windows_host: Perf Tone track not found"
                    $exitCode = 2
                    $abort = $true
                }
            }
            if (-not $abort) {
                $halfSec = ($StreamMinutes * 60.0) / 2.0
                $origResult = Run-StreamSubphase 'original' (Join-Path $Work 'state\a.json') $halfSec
                if (-not $origResult) {
                    $exitCode = $script:AbortCode
                    if ($exitCode -eq 0) {
                        $exitCode = 2
                    }
                    $abort = $true
                } else {
                    $originalCpuPct = $origResult.CpuPct
                    if ($null -eq $originalCpuPct) {
                        $notMeasured['stream.original_cpu_pct'] = 'no successful original fetch'
                    }
                }
                if (-not $abort) {
                    $opusResult = Run-StreamSubphase 'opus-256' (Join-Path $Work 'state\b.json') $halfSec
                    if (-not $opusResult) {
                        $exitCode = $script:AbortCode
                        if ($exitCode -eq 0) {
                            $exitCode = 2
                        }
                        $abort = $true
                    } else {
                        $opusCpuPct = $opusResult.CpuPct
                        if ($null -eq $opusCpuPct) {
                            $notMeasured['stream.opus256_cpu_pct'] = 'no successful opus-256 fetch'
                        }
                    }
                }
            }
        } elseif ($StreamMinutes -le 0) {
            $notMeasured['stream.original_cpu_pct'] = 'StreamMinutes <= 0: stream phase skipped'
            $notMeasured['stream.opus256_cpu_pct'] = 'StreamMinutes <= 0: stream phase skipped'
        }

        if (-not $abort) {
            Assert-RunContinuous
            $finalSample = Get-ProcessSample
            Assert-RunContinuous
            $leakFdDelta = $finalSample.Handles - $script:IdleFdStart
            $leakThreadsDelta = $finalSample.Threads - $script:IdleThreadsStart
            $durationS = 0
            if ($runSw) {
                $durationS = [int][Math]::Round($runSw.Elapsed.TotalSeconds)
            }

            $osInfo = $null
            try {
                $osInfo = Get-CimInstance Win32_OperatingSystem -ErrorAction SilentlyContinue
            } catch {
                $osInfo = $null
            }
            $osCaption = 'Windows'
            $osArch = 'x64'
            if ($osInfo -and $osInfo.Caption) {
                $osCaption = $osInfo.Caption
            }
            if ($osInfo -and $osInfo.OSArchitecture) {
                $osArch = $osInfo.OSArchitecture
            }
            $cpuModel = 'unknown'
            try {
                $procInfo = Get-CimInstance Win32_Processor -ErrorAction SilentlyContinue | Select-Object -First 1
                if ($procInfo -and $procInfo.Name) {
                    $cpuModel = $procInfo.Name
                }
            } catch {
            }
            $hostInfo = [ordered]@{
                os = $osCaption
                arch = $osArch
                cpus = [Environment]::ProcessorCount
                cpu_model = $cpuModel
                core_version = $script:CoreVersion
                machine_class = 'windows-desktop'
            }
            $metrics = [ordered]@{
                'idle.cpu_pct' = $idleCpuPct
                'idle.rss_mib' = $idleRssMiB
                'idle.wakeups_per_s' = $idleWakeups
                'stream.original_cpu_pct' = $originalCpuPct
                'stream.opus256_cpu_pct' = $opusCpuPct
                'leak.fd_delta' = $leakFdDelta
                'leak.threads_delta' = $leakThreadsDelta
                'leak.restarts' = 0  # Same live daemon process required until the explicit stop.
            }
            Assert-RunContinuous
            if (!$script:LoadCount) { throw 'host CPU load unavailable' }
            $result = [ordered]@{
                kind = 'windows_host'
                host = $hostInfo
                host_load = [ordered]@{ avg_system_cpu_pct = ($script:LoadTotal / $script:LoadCount); samples = $script:LoadCount }
                duration_s = $durationS
                library_tracks = $libraryTracks
                metrics = $metrics
                not_measured = $notMeasured
            }

            $stoppedOk = Stop-CoreGracefully
            if (-not $stoppedOk) {
                $exitCode = 2
            } else {
                Write-JsonFile $Out $result
                & $py (Join-Path $RepoRoot 'tests\perf\gate.py') --profile app-host --strict --only $RequiredMetrics $Out
                $exitCode = $LASTEXITCODE
            }
        }
    }
} catch {
    Write-Host "windows_host: $($_.Exception.Message)"
    if ($script:AbortCode -gt 0) {
        $exitCode = $script:AbortCode
    } elseif ($exitCode -eq 0) {
        $exitCode = 2
    }
} finally {
    if ($script:CoreStarted -and -not $script:CoreStopped) {
        try {
            $ok = Stop-CoreGracefully
            if (-not $ok -and $exitCode -eq 0) {
                $exitCode = 2
            }
        } catch {
            if ($exitCode -eq 0) {
                $exitCode = 2
            }
        }
    }
}

exit $exitCode
