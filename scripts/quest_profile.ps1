<#
.SYNOPSIS
    A CPU profile of TimeSplitters 2 VR from the headset, taken while a level
    is being played.

.DESCRIPTION
    Run it on the PC with the headset connected (USB or adb over Wi-Fi) and
    the game already running. It waits until the log says a level is in
    stereo with the VR menu closed, lets the scene settle, records the game's
    CPU for a few seconds with the headset's own simpleperf, and writes the
    reports, the recording and the game's log into one folder on the PC:

        threads.txt     CPU by thread and library
        self.txt        where the time is spent, function by function
        children.txt    the same with everything each function calls
        driver.txt      inside the graphics driver
        affinity.txt    every thread's name and the cores it may run on
        top.txt         each thread's share of a core, one snapshot
        summary.txt     the settings and the frame pacing the log had then
        ts2prof.data    the recording itself (simpleperf report -i)
        xboxrecomp.log  the game's log

    What it does on the headset: runs simpleperf against the game (the APK is
    built profileable for this), which writes its recording to
    /data/local/tmp/ts2prof.data; that file is removed again once it has been
    copied to the PC. It reads the game's log. It installs nothing, starts
    nothing but simpleperf, and never starts, stops or changes the game.

    The game must be in a level for the numbers to mean anything: the open
    parts of Siberia are where a frame costs most.

.PARAMETER Device
    The adb device (serial, or address:port over Wi-Fi). Not needed when
    exactly one device is connected.

.PARAMETER Seconds
    How long to record (default 25).

.PARAMETER WaitMinutes
    How long to wait for a level before giving up (default 10).

.PARAMETER Settle
    Seconds between the level being seen and the recording (default 15).

.PARAMETER Now
    Record at once, without waiting for the log to show a level.

.PARAMETER Out
    The folder to write into (default build\quest\profiles\<date-time>).

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\quest_profile.ps1
#>
param(
    [string]$Device = "",
    [int]$Seconds = 25,
    [int]$WaitMinutes = 10,
    [int]$Settle = 15,
    [switch]$Now,
    [string]$Out = "",
    [string]$Adb = "",
    [string]$Package = "org.ts2vr.timesplitters2"
)

$ErrorActionPreference = "Stop"

# ---- adb, the device, the game ---------------------------------------------
if (-not $Adb) {
    $candidate = Join-Path $env:LOCALAPPDATA "Android\platform-tools\adb.exe"
    if (Test-Path $candidate) {
        $Adb = $candidate
    } else {
        $found = Get-Command adb -ErrorAction SilentlyContinue
        if ($found) { $Adb = $found.Source }
    }
}
if (-not $Adb -or -not (Test-Path $Adb)) {
    Write-Host "adb was not found: pass -Adb <path to adb.exe>."
    exit 1
}

if (-not $Device) {
    $listed = @(& $Adb devices | Where-Object { $_ -match "^(\S+)\s+device$" } | ForEach-Object { $Matches[1] })
    if ($listed.Count -eq 1) {
        $Device = $listed[0]
    } elseif ($listed.Count -eq 0) {
        Write-Host "No headset is connected to adb (adb devices lists none)."
        exit 1
    } else {
        Write-Host ("More than one device: pass -Device with one of: " + ($listed -join ", "))
        exit 1
    }
}

$appPid = ("" + (& $Adb -s $Device shell "pidof $Package")).Trim()
if (-not $appPid -and $Now) {
    Write-Host "The game is not running on $Device. Start it in the headset, get into a level, and run this again."
    exit 1
}

$log = "/sdcard/Android/data/$Package/files/xboxrecomp.log"
$remote = "/data/local/tmp/ts2prof.data"

if (-not $Out) {
    $root = Split-Path -Parent $PSScriptRoot
    $Out = Join-Path $root ("build\quest\profiles\" + (Get-Date -Format "yyyyMMdd-HHmmss"))
}
New-Item -ItemType Directory -Force $Out | Out-Null
Write-Host "Headset $Device. Writing to $Out"

# ---- wait for a level: in stereo, the VR menu closed -------------------------
# A level is in play when the game is running, its log was written in the
# last 20 seconds (a log left by an earlier run ends in a level too, and the
# game's process is there while the headset is still building it), the last
# 5-second report had 200 or more of its frames drawn in stereo (the front
# end's and the pause menu's are on the virtual screen), and the VR menu is
# not open.
if (-not $Now) {
    Write-Host "Waiting for a level (in stereo, the VR menu closed), up to $WaitMinutes minutes..."
    $deadline = (Get-Date).AddMinutes($WaitMinutes)
    $ready = $false
    $ask = 'echo pid=$(pidof ' + $Package + '); now=$(date +%s); m=$(stat -c %Y ' + $log +
           ' 2>/dev/null || echo 0); echo age=$((now-m)); ' +
           'grep -aE ''^\[VR\] [0-9]+ title frames'' ' + $log + ' 2>/dev/null | tail -1; echo ---; ' +
           'grep -aoE ''^\[VR\] menu (open|closed)'' ' + $log + ' 2>/dev/null | tail -1'
    while ((Get-Date) -lt $deadline) {
        $text = (@(& $Adb -s $Device shell $ask) -join "`n")
        $parts = $text -split "---"
        $head = "" + $parts[0]
        $menu = ""
        if ($parts.Count -gt 1) { $menu = ("" + $parts[1]).Trim() }
        $running = $head -match "pid=(\d+)"
        if ($running) { $appPid = $Matches[1] }
        $age = 999999
        if ($head -match "age=(-?\d+)") { $age = [int]$Matches[1] }
        $stereo = 0
        if ($head -match "(\d+) drawn in stereo") { $stereo = [int]$Matches[1] }
        if ($running -and $age -le 20 -and $stereo -ge 200 -and $menu -notmatch "open") {
            $ready = $true
            break
        }
        Start-Sleep -Seconds 5
    }
    if (-not $ready) {
        Write-Host "No level seen in time (the game not running, its log not being written, the last report not in stereo, or the VR menu open). Nothing was recorded."
        exit 1
    }
    Write-Host ("A level is in play at " + (Get-Date -Format "HH:mm:ss") + "; recording in $Settle s. Keep playing.")
    Start-Sleep -Seconds $Settle
}

# ---- record -----------------------------------------------------------------
Write-Host "Recording $Seconds s..."
$recorded = @(& $Adb -s $Device shell "cd /data/local/tmp && simpleperf record --app $Package -e cpu-clock -f 1000 --call-graph fp --duration $Seconds -o $remote 2>&1 | tail -4")
$recorded | ForEach-Object { Write-Host "  $_" }
$size = ("" + (& $Adb -s $Device shell "ls -l $remote 2>/dev/null | wc -l")).Trim()
if ($size -ne "1") {
    Write-Host "simpleperf made no recording. Is the installed APK a profileable build (scripts/build_quest_apk.sh makes one)?"
    exit 1
}

# ---- what the threads may run on, and what they were using ------------------
# (taken straight after the recording, while the same level is in play)
& $Adb -s $Device shell "for t in /proc/$appPid/task/*; do echo `${t##*/} `$(cat `$t/comm 2>/dev/null) : `$(grep Cpus_allowed_list `$t/status 2>/dev/null); done" |
    Out-File -Encoding utf8 (Join-Path $Out "affinity.txt")
& $Adb -s $Device shell "top -H -b -n 1 -p $appPid 2>/dev/null | head -45" |
    Out-File -Encoding utf8 (Join-Path $Out "top.txt")

# ---- reports ----------------------------------------------------------------
Write-Host "Writing the reports..."
& $Adb -s $Device shell "simpleperf report -i $remote --sort comm,dso -n 2>&1 | head -45" |
    Out-File -Encoding utf8 (Join-Path $Out "threads.txt")
& $Adb -s $Device shell "simpleperf report -i $remote --sort dso,symbol -n --percent-limit 0.3 2>&1 | head -260" |
    Out-File -Encoding utf8 (Join-Path $Out "self.txt")
& $Adb -s $Device shell "simpleperf report -i $remote --children --sort symbol -n --percent-limit 0.5 2>&1 | grep -v '^ *|\|^ *-\|^ *$' | head -260" |
    Out-File -Encoding utf8 (Join-Path $Out "children.txt")
& $Adb -s $Device shell "simpleperf report -i $remote --dsos /vendor/lib64/hw/vulkan.adreno.so --sort symbol -n --percent-limit 0.2 2>&1 | head -80" |
    Out-File -Encoding utf8 (Join-Path $Out "driver.txt")

# ---- bring it home, leave nothing behind ------------------------------------
& $Adb -s $Device pull $remote (Join-Path $Out "ts2prof.data") | Out-Null
& $Adb -s $Device pull $log (Join-Path $Out "xboxrecomp.log") | Out-Null
& $Adb -s $Device shell "rm -f $remote" | Out-Null

# ---- what the game was set to, and how its frames were going ----------------
$summary = Join-Path $Out "summary.txt"
$localLog = Join-Path $Out "xboxrecomp.log"
$lines = @()
$lines += "Recorded " + (Get-Date -Format "yyyy-MM-dd HH:mm:ss") + ", $Seconds s, headset $Device"
if (Test-Path $localLog) {
    $all = Get-Content $localLog
    $pick = {
        param($pattern, $count)
        @($all | Where-Object { $_ -match $pattern } | Select-Object -Last $count)
    }
    $lines += ""
    $lines += "-- the headset and the settings"
    $lines += & $pick '^\[VR\] headset:' 1
    $lines += & $pick '^\[VR\] settings \(' 1
    $lines += & $pick '^\[VR\] display at ' 1
    $lines += ""
    $lines += "-- the last 5-second reports before the log was copied"
    $lines += & $pick '^\[VR\] \d+ title frames' 3
    $lines += & $pick '^\[VR\] single pass, a title frame' 3
    $lines += & $pick '^\[VR\] cadence:' 3
    $lines += & $pick '^\[VR\] dynamic resolution: now' 2
    $lines += & $pick '^\[VR\] governor:' 3
    $lines += & $pick '^\[RHI\] vulkan GPU time by submission' 2
    $lines += & $pick '^\[RHI\] vulkan: of \d+ draws' 1
    $lines += & $pick '^\[RHI\] vulkan passes a frame' 1
}
$lines | Out-File -Encoding utf8 $summary

Write-Host ""
Write-Host "Done. In ${Out}:"
Get-ChildItem $Out | ForEach-Object { Write-Host ("  {0,-16} {1,10:N0} bytes" -f $_.Name, $_.Length) }
Write-Host ""
Write-Host "CPU by thread and library (threads.txt):"
if (Test-Path (Join-Path $Out "threads.txt")) {
    Get-Content (Join-Path $Out "threads.txt") | Select-Object -Skip 6 -First 12 | ForEach-Object { Write-Host "  $_" }
}
