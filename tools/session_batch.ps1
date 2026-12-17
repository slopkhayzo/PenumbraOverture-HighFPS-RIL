<#
.SYNOPSIS
Runs several session playbacks back to back as one atomic queue job.

.DESCRIPTION
The steps file (.psd1) lists playbacks:

  @{ Steps = @(
      @{ Name = 'refinery'; Profile = 'stock' }
      @{ Name = 'refinery'; Profile = 'release'; Repeat = 2 }
      @{ Name = 'refinery'; Profile = 'release'; Set = 'Features.ParticleInterpolation=false'; Label = 'noparticles' }
  ) }

After each step the batch lists other processes that used more than a second of
CPU time during it, and marks the step DISTURBED when processes started since
the batch began used more than -DisturbedSeconds (builds, tests, decompilers):
rerun those. A summary goes to research\runs\batch-<time>.txt.

.EXAMPLE
tools\session_batch.ps1 -Steps research\batches\baseline.psd1 -Name 'baseline: stock vs release'
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string]$Steps,
    [string]$Name = '',
    [double]$DisturbedSeconds = 5,
    [switch]$NoQueue
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'game_common.ps1')
$stepsPath = (Resolve-Path $Steps).Path
$plan = Import-PowerShellDataFile $stepsPath
if (-not $Name) { $Name = [IO.Path]::GetFileNameWithoutExtension($stepsPath) }

if (-not $NoQueue) {
    $minutes = 15 * (($plan.Steps | ForEach-Object { if ($_.Repeat) { $_.Repeat } else { 1 } }) | Measure-Object -Sum).Sum + 10
    $command = "& '$PSCommandPath' -Steps '$stepsPath' -Name '$($Name -replace "'", "''")' -DisturbedSeconds $DisturbedSeconds -NoQueue"
    & $QueueScript submit -Name "Penumbra batch: $Name" -Owner $QueueOwner -Atomic `
        -WorkingDirectory $RepoRoot -TimeoutMinutes $minutes -Command $command -Wait -Tail 60
    exit $LASTEXITCODE
}

function Get-CpuSnapshot {
    $map = @{}
    foreach ($p in Get-Process -ErrorAction SilentlyContinue) {
        try { $map[$p.Id] = [pscustomobject]@{ Name = $p.ProcessName; Cpu = $p.TotalProcessorTime.TotalSeconds; Start = $p.StartTime } } catch { }
    }
    $map
}

$batchStart = Get-Date
$summary = @("batch $Name ($stepsPath) started $($batchStart.ToString('s'))")
$index = 0
foreach ($step in $plan.Steps) {
    ++$index
    $playArgs = @{ Action = 'play'; Name = $step.Name; NoQueue = $true }
    foreach ($key in 'Profile', 'Set', 'Repeat', 'Label', 'CaptureEvery', 'CaptureImages', 'GameSettings', 'Affinity', 'Build') { if ($step.ContainsKey($key)) { $playArgs[$key] = $step[$key] } }
    if ($step.Telemetry) { $playArgs['Telemetry'] = $true }
    if ($step.NoTrace) { $playArgs['NoTrace'] = $true }
    if ($step.Steam) { $playArgs['Steam'] = $true }
    $before = Get-CpuSnapshot
    $runsBefore = @(Get-ChildItem $RunsDir -Directory -ErrorAction SilentlyContinue | ForEach-Object Name)
    Write-Host "=== step $index/$($plan.Steps.Count): $($step.Name) $($playArgs['Profile']) $($playArgs['Set']) ==="
    & (Join-Path $PSScriptRoot 'session.ps1') @playArgs
    $after = Get-CpuSnapshot
    $others = foreach ($id in $after.Keys) {
        $now = $after[$id]
        if ($now.Name -in @('Penumbra', 'Idle', 'System')) { continue }
        $used = $now.Cpu - $(if ($before.ContainsKey($id)) { $before[$id].Cpu } else { 0 })
        if ($used -gt 1) { [pscustomobject]@{ Name = $now.Name; Seconds = [math]::Round($used, 1); New = ($now.Start -gt $batchStart) } }
    }
    $newCpu = ($others | Where-Object New | Measure-Object Seconds -Sum).Sum
    $flag = if ($newCpu -gt $DisturbedSeconds) { 'DISTURBED' } else { 'quiet' }
    $runs = @(Get-ChildItem $RunsDir -Directory | Where-Object { $_.Name -notin $runsBefore } | ForEach-Object Name)
    $line = "step $index $flag ($([math]::Round($newCpu, 1)) s by new processes): $($step.Name) $($playArgs['Profile']) $($playArgs['Set']) -> $($runs -join ', ')"
    if ($others) { $line += "`n    other CPU: " + (($others | Sort-Object Seconds -Descending | ForEach-Object { "$($_.Name) $($_.Seconds)s$(if ($_.New) { '*' })" }) -join ', ') }
    Write-Host $line
    $summary += $line
}
$file = Join-Path $RunsDir "batch-$($batchStart.ToString('yyyyMMdd-HHmmss')).txt"
Set-Content $file $summary -Encoding UTF8
Write-Host "Summary: $file"
