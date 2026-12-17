# Shared by session.ps1 and session_batch.ps1: paths, plugin INI profiles, and
# one game run with the plugin installed and everything put back afterwards.

$RepoRoot = Split-Path -Parent $PSScriptRoot
$RecordingsDir = Join-Path $RepoRoot 'research\recordings'
$RunsDir = Join-Path $RepoRoot 'research\runs'
$QueueScript = 'D:\Githubs\_agents\queue_executor\queue.ps1'
$QueueOwner = 'PenumbraOverture-HighFPS-RIL'
$PluginName = 'PenumbraOverture.FPSFix'

function Get-GameDocumentsDir {
    Join-Path ([Environment]::GetFolderPath('MyDocuments')) 'Penumbra Overture\Episode1'
}

function Get-LatestSave {
    $saves = Get-ChildItem (Join-Path (Get-GameDocumentsDir) 'save') -Recurse -Filter '*.sav' -ErrorAction SilentlyContinue
    ($saves | Sort-Object LastWriteTime -Descending | Select-Object -First 1).FullName
}

function Read-Ini([string]$Path) {
    $ini = [ordered]@{}
    $section = $null
    foreach ($line in Get-Content $Path) {
        $text = $line.Trim()
        if ($text -eq '' -or $text.StartsWith(';') -or $text.StartsWith('#')) { continue }
        if ($text -match '^\[(.+)\]$') {
            $section = $Matches[1]
            if (-not $ini.Contains($section)) { $ini[$section] = [ordered]@{} }
            continue
        }
        if ($section -and $text -match '^([^=]+?)\s*=\s*(.*)$') { $ini[$section][$Matches[1]] = $Matches[2] }
    }
    $ini
}

function Get-ProfileIni([string]$Profile, [switch]$Telemetry) {
    $ini = Read-Ini (Join-Path $RepoRoot "config\$PluginName.ini")
    if ($Profile -ne 'release') {
        foreach ($key in @($ini['Features'].Keys)) { $ini['Features'][$key] = 'false' }
        if ($Profile -eq 'unlock') { $ini['Features']['RenderUnlock'] = 'true' }
        if ($ini.Contains('RenderThread')) { $ini['RenderThread']['Enabled'] = 'false' }
    }
    $ini['General']['Enabled'] = 'true'
    if (-not $ini.Contains('Telemetry')) { $ini['Telemetry'] = [ordered]@{} }
    $ini['Telemetry']['Enabled'] = $(if ($Telemetry) { 'true' } else { 'false' })
    $ini
}

# 'Section.Key=Value;Section.Key=Value'
function Set-IniOverrides($Ini, [string]$Overrides) {
    foreach ($item in ($Overrides -split ';')) {
        if ($item.Trim() -eq '') { continue }
        if ($item -notmatch '^\s*([^.=]+)\.([^=]+?)\s*=\s*(.*)$') { throw "Bad override '$item' (want Section.Key=Value)" }
        if (-not $Ini.Contains($Matches[1])) { $Ini[$Matches[1]] = [ordered]@{} }
        $Ini[$Matches[1]][$Matches[2]] = $Matches[3].Trim()
    }
}

# The game's settings.cfg: one element per section with attributes.
# 'Screen.Vsync=true;Graphics.FSAA=4'. Invoke-GameSession restores the file.
function Set-GameSettings([string]$Path, [string]$Overrides) {
    $text = [IO.File]::ReadAllText($Path)
    foreach ($item in ($Overrides -split ';')) {
        if ($item.Trim() -eq '') { continue }
        if ($item -notmatch '^\s*(\w+)\.(\w+)\s*=\s*([\w.]+)\s*$') { throw "Bad game setting '$item' (want Section.Key=Value)" }
        $section, $key, $value = $Matches[1], $Matches[2], $Matches[3]
        $pattern = "(<$section\b[^>]*\s$key="")[^""]*("")"
        if ($text -notmatch $pattern) { throw "No $section.$key in $Path" }
        $text = [regex]::Replace($text, $pattern, "`${1}$value`${2}")
    }
    [IO.File]::WriteAllText($Path, $text)
}

function Write-Ini($Ini, [string]$Path) {
    $lines = foreach ($section in $Ini.Keys) {
        "[$section]"
        foreach ($key in $Ini[$section].Keys) { "$key = $($Ini[$section][$key])" }
        ''
    }
    # UTF-16 LE with BOM: GetPrivateProfileStringW reads any path exactly.
    Set-Content -Path $Path -Value $lines -Encoding Unicode
}

# Installs the plugin with $Ini into $GameDir, runs the game until it exits
# (or the timeout ends it), collects the logs into $RunDir and restores the
# folder and the game's settings file. Returns 0, or 124 on a timeout.
function Invoke-GameSession {
    param([string]$GameDir, [string]$Asi, $Ini, [string]$RunDir, [int]$TimeoutMinutes, [string]$GameSettings = '', [int]$Affinity = 0, [string]$LoaderFrom = '', [string]$SteamAppId = '')
    if (Get-Process -Name 'Penumbra' -ErrorAction SilentlyContinue) { throw 'Penumbra.exe is already running.' }
    $exe = Join-Path $GameDir 'Penumbra.exe'
    if (-not (Test-Path $exe)) { throw "Game not found: $exe" }
    # Files a folder without an ASI loader gets for this run only (Steam copy).
    $lent = @{}
    if ($LoaderFrom -and -not (Test-Path (Join-Path $GameDir 'winmm.dll'))) { $lent['winmm.dll'] = $LoaderFrom }
    if (-not $lent.ContainsKey('winmm.dll') -and -not (Test-Path (Join-Path $GameDir 'winmm.dll'))) { throw "No ASI loader (winmm.dll) in $GameDir" }

    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss-fff'
    $backup = Join-Path $env:TEMP "$PluginName\installed-$stamp"
    New-Item -ItemType Directory -Force $backup | Out-Null
    $owned = foreach ($ext in '.asi', '.ini', '.log') { Join-Path $GameDir "$PluginName$ext" }
    $settings = Join-Path (Get-GameDocumentsDir) 'settings.cfg'
    $settingsBackup = Join-Path $backup 'settings.cfg'
    $code = 0
    try {
        foreach ($file in $owned) { if (Test-Path $file) { Move-Item $file $backup -Force } }
        if (Test-Path $settings) { Copy-Item $settings $settingsBackup -Force }
        if ($GameSettings) { Set-GameSettings $settings $GameSettings }
        foreach ($name in $lent.Keys) { Copy-Item $lent[$name] (Join-Path $GameDir $name) }
        # SteamStub then starts the game in place instead of through Steam.
        $appId = Join-Path $GameDir 'steam_appid.txt'
        if ($SteamAppId -and -not (Test-Path $appId)) {
            Set-Content -LiteralPath $appId -Value $SteamAppId -Encoding ascii -NoNewline
            $lent['steam_appid.txt'] = ''
        }
        Copy-Item $Asi (Join-Path $GameDir "$PluginName.asi") -Force
        $iniPath = Join-Path $GameDir "$PluginName.ini"
        Write-Ini $Ini $iniPath
        Copy-Item $iniPath (Join-Path $RunDir 'plugin.ini') -Force

        $started = Get-Date
        $process = Start-Process -FilePath $exe -WorkingDirectory $GameDir -PassThru
        if ($Affinity -gt 0) { $process.ProcessorAffinity = [IntPtr]$Affinity }
        Write-Host "Game started (PID $($process.Id)) at $($started.ToString('HH:mm:ss')); limit $TimeoutMinutes min."
        if (-not $process.WaitForExit($TimeoutMinutes * 60 * 1000)) {
            Write-Host 'Time limit reached: ending the game.'
            Stop-Process -Id $process.Id -Force -ErrorAction SilentlyContinue
            $process.WaitForExit(10000) | Out-Null
            $code = 124
        }
        Write-Host ("Game exited after {0:N1} s." -f ((Get-Date) - $started).TotalSeconds)
    } finally {
        Start-Sleep -Milliseconds 500
        $log = Join-Path $GameDir "$PluginName.log"
        if (Test-Path $log) { Move-Item $log (Join-Path $RunDir 'plugin.log') -Force }
        $hpl = Join-Path (Get-GameDocumentsDir) 'hpl.log'
        if (Test-Path $hpl) { Copy-Item $hpl (Join-Path $RunDir 'hpl.log') -Force }
        foreach ($file in $owned) { if (Test-Path $file) { Remove-Item $file -Force } }
        foreach ($name in $lent.Keys) { Remove-Item (Join-Path $GameDir $name) -Force -ErrorAction SilentlyContinue }
        foreach ($file in Get-ChildItem $backup -File) {
            if ($file.Name -eq 'settings.cfg') { Copy-Item $file.FullName $settings -Force }
            else { Move-Item $file.FullName $GameDir -Force }
        }
        Remove-Item $backup -Recurse -Force -ErrorAction SilentlyContinue
    }
    $code
}
