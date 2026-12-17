<#
.SYNOPSIS
Plays the game by hand with this repository's plugin build.

.DESCRIPTION
Installs the build into the GOG copy, starts the game, waits until it is quit,
then restores the folder and the settings file. Saves are the player's own: the
save folder is copied to the run folder first. Logs and the frame trace go to
research\runs\<time>-free-<mode>. Run it from the queue (atomic).

-Mode split: the render thread, with ticks beside frames. -Mode released: the
plugin as 1.x (everything on one thread, SDL's mouse motion).
#>
[CmdletBinding()]
param(
    [ValidateSet('split', 'released')] [string]$Mode = 'split',
    # Frames per second; 0 leaves the rate alone.
    [int]$FrameCap = 350,
    [string]$Set = '',
    # As shipped: no telemetry, no frame trace.
    [switch]$Plain,
    [string]$GameDir = 'D:\Program Files\Games\GOG\Penumbra - Overture\redist',
    [int]$Minutes = 60
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'game_common.ps1')
$asi = Join-Path $RepoRoot 'build-x86\bin\PenumbraOverture.FPSFix.asi'
if (-not (Test-Path $asi)) { throw "Plugin build not found: $asi" }
$runDir = Join-Path $RunsDir "$(Get-Date -Format 'yyyyMMdd-HHmmss')-free-$Mode"
New-Item -ItemType Directory -Force $runDir | Out-Null

$saves = Join-Path (Get-GameDocumentsDir) 'save'
if (Test-Path $saves) {
    Copy-Item $saves (Join-Path $runDir 'saves-before') -Recurse
    Write-Host "Your saves are copied to $runDir\saves-before."
} else { Write-Host "No save folder at $saves; nothing copied." }

$ini = Get-ProfileIni -Profile 'release' -Telemetry:(-not $Plain)
if (-not $Plain) { $ini['Trace'] = [ordered]@{ File = (Join-Path $runDir 'frames.csv') } }
if ($FrameCap -gt 0) { Set-IniOverrides $ini "Session.FrameCap=$FrameCap" }
Set-IniOverrides $ini "RenderThread.Enabled=$(if ($Mode -eq 'split') { 'true' } else { 'false' })"
if ($Mode -eq 'released') { Set-IniOverrides $ini 'Features.RawMouse=false' }
Set-IniOverrides $ini $Set

$result = Invoke-GameSession -GameDir $GameDir -Asi $asi -Ini $ini -RunDir $runDir -TimeoutMinutes $Minutes
Write-Host "Run folder: $runDir"
$log = Join-Path $runDir 'plugin.log'
if (Test-Path $log) {
    $errors = @(Get-Content $log | Where-Object { $_ -match 'ERROR' })
    Write-Host "Plugin errors logged: $($errors.Count)"
    $errors | Select-Object -First 10 | ForEach-Object { Write-Host "  $_" }
} else { Write-Host 'No plugin log: the plugin did not load.' }
exit $result
