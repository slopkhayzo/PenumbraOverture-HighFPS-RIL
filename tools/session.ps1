<#
.SYNOPSIS
Records or replays a test session of Penumbra: Overture with the plugin.

.DESCRIPTION
record: loads a save from the main menu and records your input until F11 (or
        until you quit). F9 marks a moment. The recording goes to
        research\recordings\<Name>.{sav,input,track,session.txt}.
play:   loads the recording's save, replays the recorded input tick for tick,
        compares the camera with the recording, writes a frame trace, and quits.
list:   lists the recordings.

The game runs through the shared test queue (an atomic job) unless -NoQueue
is given (used inside a queue job). The plugin build, its INI and the game's
settings file are put back as they were afterwards, and game saves made during
the session go to a temporary folder, never to your save slots.

.EXAMPLE
tools\session.ps1 record -Name refinery
tools\session.ps1 record -Name selftest -AutoRecordSeconds 6 -AutoInput 'w:1-3;d:2-2.5;mouse=6/0:3-4'
tools\session.ps1 play -Name refinery -Profile release
tools\session.ps1 play -Name refinery -Profile stock -Set 'Features.RenderUnlock=true' -Repeat 2
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory, Position = 0)]
    [ValidateSet('record', 'play', 'list')]
    [string]$Action,
    [string]$Name,
    # record: a .sav file, or 'latest' (your newest save).
    [string]$FromSave = 'latest',
    # INI preset: release (config\PenumbraOverture.FPSFix.ini), stock (every
    # feature off: the game's own 60 FPS), unlock (render unlock only).
    [ValidateSet('release', 'stock', 'unlock')]
    [string]$Profile = 'release',
    # Extra INI values: 'Section.Key=Value;Section.Key=Value'.
    [string]$Set = '',
    # The game's own settings for this run: 'Screen.Vsync=true;Graphics.FSAA=4'.
    [string]$GameSettings = '',
    # Only these logical processors for the game (bit mask), to act like a small CPU.
    [int]$Affinity = 0,
    [switch]$Telemetry,
    [switch]$NoTrace,
    [string]$AutoInput = '',
    [double]$AutoRecordSeconds = 0,
    [int]$Repeat = 1,
    # play: hash the frame of every Nth session tick (alpha forced to 1 there),
    # and save the listed ticks as BMP: '600,1800'. Capture runs are not timing runs.
    [int]$CaptureEvery = 0,
    [string]$CaptureImages = '',
    # A label for the run folder (play).
    [string]$Label = '',
    [string]$GameDir = 'D:\Program Files\Games\GOG\Penumbra - Overture\redist',
    # The Steam copy instead; it borrows the GOG copy's ASI loader for the run.
    [switch]$Steam,
    [string]$Build = '',
    [int]$TimeoutMinutes = 0,
    [switch]$NoQueue
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'game_common.ps1')

if ($Action -eq 'list') {
    Get-ChildItem $RecordingsDir -Filter '*.input' -ErrorAction SilentlyContinue | ForEach-Object {
        $base = [IO.Path]::ChangeExtension($_.FullName, $null).TrimEnd('.')
        $ticks = 0
        if (Test-Path "$base.track") { $ticks = (Get-Content "$base.track" | Measure-Object -Line).Lines - 1 }
        $info = if (Test-Path "$base.session.txt") { (Get-Content "$base.session.txt" | Where-Object { $_ -like 'save=*' }) -replace '^save=', '' } else { '' }
        [pscustomobject]@{ Name = $_.BaseName; Ticks = $ticks; Seconds = [math]::Round($ticks / 60, 1); Recorded = $_.LastWriteTime; FromSave = $info }
    } | Format-Table -AutoSize
    return
}
if (-not $Name -or $Name -notmatch '^[a-z0-9_\-]+$') {
    throw '-Name is required: lowercase letters, digits, _ and - only.'
}
if ($TimeoutMinutes -le 0) { $TimeoutMinutes = if ($Action -eq 'record') { 60 } else { 30 * [math]::Max(1, $Repeat) } }

if (-not $NoQueue) {
    # Run this same command as one atomic queue job and wait for it.
    $forward = @("-NoQueue")
    foreach ($key in $PSBoundParameters.Keys) {
        if ($key -in @('NoQueue', 'Action')) { continue }
        $value = $PSBoundParameters[$key]
        if ($value -is [switch]) { if ($value) { $forward += "-$key" } }
        else { $forward += "-$key '" + ([string]$value -replace "'", "''") + "'" }
    }
    $command = "& '$PSCommandPath' $Action " + ($forward -join ' ')
    $what = if ($Action -eq 'record') { "record '$Name' (user at the keyboard)" } else { "play '$Name' ($Profile) x$Repeat" }
    & $QueueScript submit -Name "Penumbra session: $what" -Owner $QueueOwner -Atomic `
        -WorkingDirectory $RepoRoot -TimeoutMinutes ($TimeoutMinutes + 10) -Command $command -Wait -Tail 40
    exit $LASTEXITCODE
}

$asi = if ($Build) { $Build } else { Join-Path $RepoRoot 'build-x86\bin\PenumbraOverture.FPSFix.asi' }
if (-not (Test-Path $asi)) { throw "Plugin build not found: $asi" }
New-Item -ItemType Directory -Force $RecordingsDir, $RunsDir | Out-Null

$lend = @{}
if ($Steam) {
    if (-not (Get-Process -Name steam -ErrorAction SilentlyContinue)) { throw 'Steam is not running.' }
    $lend = @{ LoaderFrom = (Join-Path $GameDir 'winmm.dll'); SteamAppId = '22180' }
    $GameDir = 'D:\Program Files\Games\Steam\steamapps\common\Penumbra Overture\redist'
}
$runs = if ($Action -eq 'record') { 1 } else { $Repeat }
$exitCode = 0
for ($run = 1; $run -le $runs; ++$run) {
    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
    $suffix = if ($Action -eq 'play') { "-$Profile" + $(if ($Label) { "-$Label" } else { '' }) } else { '' }
    $runDir = Join-Path $RunsDir "$stamp-$Action-$Name$suffix"
    New-Item -ItemType Directory -Force $runDir | Out-Null
    $sessionDir = Join-Path $env:TEMP "PenumbraOverture.FPSFix\session-$stamp"
    foreach ($sub in 'save\auto', 'save\spot', 'save\favorite') { New-Item -ItemType Directory -Force (Join-Path $sessionDir $sub) | Out-Null }

    $base = Join-Path $RecordingsDir $Name
    if ($Action -eq 'record') {
        $save = if ($FromSave -eq 'latest') { Get-LatestSave } else { (Resolve-Path $FromSave).Path }
        if (-not $save) { throw 'No save found to record from.' }
        # Never replace a recording: one of the same name moves to <name>-<its date>.
        if (Test-Path "$base.input") {
            $kept = "$base-" + (Get-Item "$base.input").LastWriteTime.ToString('yyyyMMdd-HHmmss')
            foreach ($ext in '.sav', '.input', '.track', '.session.txt') {
                if (Test-Path "$base$ext") { Move-Item "$base$ext" "$kept$ext" }
            }
            Write-Host "The earlier recording '$Name' is kept as '$(Split-Path -Leaf $kept)'."
        }
        Copy-Item $save "$base.sav" -Force
        Write-Host "Recording '$Name' from $save"
    } else {
        foreach ($ext in '.sav', '.input') { if (-not (Test-Path "$base$ext")) { throw "Recording not found: $base$ext" } }
        $save = "$base.sav"
    }
    Copy-Item $save (Join-Path $sessionDir 'save\spot\session.sav')

    $ini = Get-ProfileIni -Profile $Profile -Telemetry:$Telemetry
    $ini['Session'] = [ordered]@{
        Mode       = $Action
        Input      = "$base.input"
        Track      = "$base.track"
        PlayedTrack = (Join-Path $runDir 'track.csv')
        Result     = (Join-Path $runDir 'session.result.txt')
        SaveDir    = $sessionDir
        Load       = 'save/spot/session.sav'
        Seed       = (Get-Random -Minimum 1 -Maximum 2147483647)
        QuitAtEnd  = 'true'
    }
    if ($Action -eq 'record' -and $AutoInput) { $ini['Session']['AutoInput'] = $AutoInput }
    if ($Action -eq 'record' -and $AutoRecordSeconds -gt 0) { $ini['Session']['AutoRecordSeconds'] = $AutoRecordSeconds }
    if ($Action -eq 'record') { $ini['Session']['QuitAtEnd'] = $(if ($AutoRecordSeconds -gt 0) { 'true' } else { 'false' }) }
    if (-not $NoTrace) { $ini['Trace'] = [ordered]@{ File = (Join-Path $runDir 'frames.csv') } }
    if ($Action -eq 'play' -and ($CaptureEvery -gt 0 -or $CaptureImages)) {
        $ini['Session']['CaptureDir'] = (Join-Path $runDir 'captures')
        $ini['Session']['CaptureEvery'] = $CaptureEvery
        $ini['Session']['CaptureImages'] = $CaptureImages
    }
    # Settings that change what a tick computes from the input must match the
    # recording's, whatever the profile: the mouse axis correction scales yaw.
    if ($Action -eq 'play' -and (Test-Path "$base.session.txt")) {
        $recorded = Get-Content "$base.session.txt" | Where-Object { $_ -like 'mouse_axis_correction=*' }
        if ($recorded) { $ini['Features']['MouseAxisCorrection'] = ($recorded -split '=', 2)[1] }
    }
    Set-IniOverrides $ini $Set

    $result = Invoke-GameSession -GameDir $GameDir -Asi $asi -Ini $ini -RunDir $runDir -TimeoutMinutes $TimeoutMinutes -GameSettings $GameSettings -Affinity $Affinity @lend
    if ($Action -eq 'record') {
        $meta = @(
            "name=$Name", "save=$save", "recorded=$(Get-Date -Format s)", "profile=$Profile",
            "set=$Set", "auto_input=$AutoInput", "plugin_ini=$(Join-Path $runDir 'plugin.ini')",
            "mouse_axis_correction=$($ini['Features']['MouseAxisCorrection'])"
        )
        Set-Content "$base.session.txt" $meta -Encoding UTF8
    }
    Remove-Item $sessionDir -Recurse -Force -ErrorAction SilentlyContinue
    Write-Host ''
    Write-Host "Run folder: $runDir"
    if (Test-Path (Join-Path $runDir 'session.result.txt')) {
        Get-Content (Join-Path $runDir 'session.result.txt') | ForEach-Object { Write-Host "  $_" }
    } else {
        Write-Host '  (no session result: the session did not start; see plugin.log)'
        $exitCode = 2
    }
    if ($result -ne 0) { $exitCode = $result }
    if ($Action -eq 'play' -and (Test-Path (Join-Path $runDir 'frames.csv'))) {
        & python -I (Join-Path $PSScriptRoot 'analyze_frames.py') $runDir --session-only
    }
}
# Keep the queue app's "Save to start from" list current (new saves from this session).
try { & python -I (Join-Path $PSScriptRoot 'update_record_profile.py') | Out-Null } catch { }
exit $exitCode
