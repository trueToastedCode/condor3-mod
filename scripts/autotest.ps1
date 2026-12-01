# autotest.ps1 - Windows version of autotest.sh: drive Condor through the mod's remote control (<Condor>\postfx\cmd.txt).
#   powershell -ExecutionPolicy Bypass -File scripts\autotest.ps1 launch              start Condor (kills a running one)
#   ... autotest.ps1 cmd "freeze on" "goto oahu-wheeler"                              send command lines, wait until consumed
#   ... autotest.ps1 log [N]                                                          last N lines of postfx.log (default 15)
#   ... autotest.ps1 shot out.jpg [width]                                             screenshot of the main screen (JPEG, default 1280 px)
#   ... autotest.ps1 startflight X1 Y1 X2 Y2                                          launch, click Free Flight (X1 Y1) and Start (X2 Y2)
#                                                                                     (client pixels), wait until frames are rendered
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
        Start-Condor
        Send-Cmd @("mclick $($Rest[0]) $($Rest[1])"); Start-Sleep 14
        Send-Cmd @("mclick $($Rest[2]) $($Rest[3])")
        for ($i = 0; $i -lt 60; $i++) {
            Start-Sleep 3; Send-Cmd @('state')
            if ((Get-Content $Log -Tail 4) -match 'flying=1') { break }
        }
        Start-Sleep 3
    }
    default { Get-Content $PSCommandPath -TotalCount 9 | Select-Object -Skip 1 }
}
