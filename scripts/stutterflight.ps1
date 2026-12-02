# Repeatable autopilot test flight over Oahu (Wheeler -> Pearl City / Honolulu) for stutter measurements.
# Usage: powershell -File scripts\stutterflight.ps1 [-Restart] [-Tag NAME]
#   needs $env:CONDOR_DIR (default D:\Condor3) and the saved flight/landscape Oahu; starts the flight if Condor is not running.
# Writes <Condor>\postfx\stutter_<TAG>.txt: the pacing / slow-frame / autopilot lines of agstream.log + postfx.log during the flight.
param([switch]$Restart, [string]$Tag = (Get-Date -Format 'HHmmss'))
if (-not $env:CONDOR_DIR) { $env:CONDOR_DIR = 'D:\Condor3' }
$s = Join-Path $PSScriptRoot 'autotest.ps1'
$pf = Join-Path $env:CONDOR_DIR 'postfx'
function Cmd([string[]]$l) { powershell -ExecutionPolicy Bypass -File $s cmd @l | Out-Null }
if ($Restart) { Get-Process Condor -ErrorAction SilentlyContinue | Stop-Process -Force; Start-Sleep 5 }
if (-not (Get-Process Condor -ErrorAction SilentlyContinue)) { powershell -ExecutionPolicy Bypass -File $s startflight | Out-Null; Start-Sleep 25 }
$a0 = (Get-Content "$pf\agstream.log").Count; $p0 = (Get-Content "$pf\postfx.log").Count
# 1) straight 150 deg (towards Pearl City / Honolulu) at 120 km/h, from 700 m above Wheeler
Cmd 'frames on', 'freeze on', 'goto 54678.05 38377.50 700 -2 0 150', 'wait 1500', 'speed 120', 'ap on 120', 'freeze off'
Start-Sleep 120
# 2) circle right, 25 deg bank
Cmd 'ap circle 25'
Start-Sleep 60
# 3) straight back, 330 deg
Cmd 'ap straight 330'
Start-Sleep 60
Cmd 'ap', 'ag', 'ap off', 'freeze on'
Start-Sleep 2
$out = "$pf\stutter_$Tag.txt"
((Get-Content "$pf\agstream.log")[$a0..999999] + (Get-Content "$pf\postfx.log")[$p0..999999] |
  Select-String 'pacing|slow frame|stream thread|^ap:|ag frames|texture|memory|helper|^frame|^frames 10 s|frame phases|cmd: ap') | % { $_.Line } | Set-Content $out
"written $out"
