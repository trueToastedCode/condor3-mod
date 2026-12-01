# autotest.ps1 - Windows version of autotest.sh: drive Condor through the mod's remote control (<Condor>\postfx\cmd.txt).
#   powershell -ExecutionPolicy Bypass -File scripts\autotest.ps1 launch              start Condor (kills a running one)
#   ... autotest.ps1 cmd "freeze on" "goto oahu-wheeler"                              send command lines, wait until consumed
#   ... autotest.ps1 log [N]                                                          last N lines of postfx.log (default 15)
#   ... autotest.ps1 shot out.jpg [width]                                             screenshot of the main screen (JPEG, default 1280 px)
#   ... autotest.ps1 startflight                                                      launch, Free Flight, Start (pilot's flight plan),
#                                                                                     wait until frames are rendered
# The game folder is $env:CONDOR_DIR (default C:\Condor3). Commands: README_POSTFX.md, "Remote control".
param([Parameter(Position = 0)][string]$Action, [Parameter(Position = 1, ValueFromRemainingArguments = $true)][string[]]$Rest)
$Game = if ($env:CONDOR_DIR) { $env:CONDOR_DIR } else { 'C:\Condor3' }
$Cmd = Join-Path $Game 'postfx\cmd.txt'
$Log = Join-Path $Game 'postfx\postfx.log'

function Send-Cmd([string[]]$Lines) {
    [IO.File]::WriteAllText($Cmd, (($Lines -join "`n") + "`n"))
    for ($i = 0; $i -lt 240 -and (Test-Path $Cmd); $i++) { Start-Sleep -Milliseconds 250 }
    Start-Sleep -Milliseconds 500
}
function Save-Shot([string]$Out, [int]$Width = 1280) {
    Add-Type -AssemblyName System.Drawing, System.Windows.Forms
    $b = [Windows.Forms.Screen]::PrimaryScreen.Bounds
    $full = New-Object Drawing.Bitmap $b.Width, $b.Height
    $g = [Drawing.Graphics]::FromImage($full); $g.CopyFromScreen($b.Location, [Drawing.Point]::Empty, $b.Size); $g.Dispose()
    $h = [int]($b.Height * $Width / $b.Width)
    $small = New-Object Drawing.Bitmap $full, $Width, $h
    $enc = [Drawing.Imaging.ImageCodecInfo]::GetImageEncoders() | Where-Object { $_.MimeType -eq 'image/jpeg' }
    $p = New-Object Drawing.Imaging.EncoderParameters 1
    $p.Param[0] = New-Object Drawing.Imaging.EncoderParameter ([Drawing.Imaging.Encoder]::Quality), 80L
    $small.Save($Out, $enc, $p); $small.Dispose(); $full.Dispose()
}
function Start-Condor {
    Get-Process Condor, c3helper -ErrorAction SilentlyContinue | Stop-Process -Force; Start-Sleep 2
    Start-Process -FilePath (Join-Path $Game 'Condor.exe') -WorkingDirectory $Game
    Start-Sleep 20
}

switch ($Action) {
    'launch' { Start-Condor }
    'cmd' { Send-Cmd $Rest }
    'log' { $n = if ($Rest) { [int]$Rest[0] } else { 15 }; Get-Content $Log -Tail $n }
    'shot' { if ($Rest.Count -gt 1) { Save-Shot $Rest[0] ([int]$Rest[1]) } else { Save-Shot $Rest[0] } }
    'startflight' {
        # Free Flight in the main menu, then Start in the flight planner (the planner's pilot flight plan is used). The planner may open
        # behind the main menu window: it is raised with a click on its right edge first. mclick takes main-window client pixels.
        Start-Condor
        Send-Cmd @('mclick 137 212')
        $pl = $null; $mw = $null
        for ($i = 0; $i -lt 40 -and -not $pl; $i++) {
            Start-Sleep 1; Send-Cmd @('windows')
            $w = Get-Content $Log -Tail 12
            $pl = $w | Where-Object { $_ -match "'FLIGHT PLANNER' client (\d+)x(\d+) at screen (-?\d+),(-?\d+)" } | Select-Object -Last 1
            $mw = $w | Where-Object { $_ -match "'Condor version [^']*' client (\d+)x(\d+) at screen (-?\d+),(-?\d+)" } | Select-Object -Last 1
        }
        if (-not $pl -or -not $mw) { Write-Output 'flight planner did not open'; exit 1 }
        $null = $pl -match "client (\d+)x(\d+) at screen (-?\d+),(-?\d+)"; $pw = [int]$Matches[1]; $ph = [int]$Matches[2]; $px = [int]$Matches[3]; $py = [int]$Matches[4]
        $null = $mw -match "at screen (-?\d+),(-?\d+)"; $mx = [int]$Matches[1]; $my = [int]$Matches[2]
        Start-Sleep 3
        Send-Cmd @("mclick $($px + $pw - 12 - $mx) $($py + [int]($ph / 2) - $my)"); Start-Sleep 1     # raise the planner
        Send-Cmd @("mclick $($px + 1025 - $mx) $($py + 680 - $my)")                                       # its Start button
        for ($i = 0; $i -lt 60; $i++) {
            Start-Sleep 3; Send-Cmd @('state')
            if ((Get-Content $Log -Tail 4) -match 'flying=1') { break }
        }
        Start-Sleep 3
    }
    default { Get-Content $PSCommandPath -TotalCount 9 | Select-Object -Skip 1 }
}
