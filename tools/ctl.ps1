# DIAG driver for the ACVD_CTRL control file (src/runtime/hle/sys_io.cpp, namespace ctl).
#   .\tools\ctl.ps1 start                      launch acvd with the test profile (local\testuser)
#   .\tools\ctl.ps1 press cross [down ...]     queue presses
#   .\tools\ctl.ps1 shot name                  save local\testuser\shots\name.png and wait for it
#   .\tools\ctl.ps1 send mouse 0 130          any control line (mouse, click, wheel)
#   .\tools\ctl.ps1 quit
param([Parameter(Mandatory)][string]$Cmd, [Parameter(ValueFromRemainingArguments)][string[]]$Args2)
$root = Split-Path -Parent $PSScriptRoot
$user = Join-Path $root "local\testuser"
$ctl = Join-Path $user "ctl.txt"
$shots = Join-Path $user "shots"
New-Item -ItemType Directory -Force $shots | Out-Null

function Send-Lines([string[]]$lines) {
  for ($i = 0; $i -lt 50 -and (Test-Path $ctl); $i++) { Start-Sleep -Milliseconds 50 }
  [IO.File]::WriteAllText($ctl, ($lines -join "`n") + "`n")
}

switch ($Cmd) {
  "start" {
    $env:ACVD_CTRL = $ctl
    Remove-Item $ctl -ErrorAction SilentlyContinue  # a stale "quit" from an earlier run would stop this one
    $name = if ($Args2) { $Args2[0] } else { "TESTPILOT" }
    $extra = if ($Args2 -and $Args2.Count -gt 1) { $Args2[1..($Args2.Count - 1)] } else { @() }  # e.g. --spu-collect
    $p = Start-Process -FilePath (Join-Path $root "local\build\release\acvd.exe") `
      -ArgumentList (@('--disc', 'D:\ACVD_disc', '--user', $user, '--auto-name', $name) + $extra) -PassThru
    "pid $($p.Id)"
  }
  "press" { Send-Lines ($Args2 | ForEach-Object { "press $_" }) }
  "send" { Send-Lines @($Args2 -join " ") }  # any control line: send mouse 0 130, send click 1
  "shot" {
    $png = Join-Path $shots ($Args2[0] + ".png")
    Remove-Item $png -ErrorAction SilentlyContinue
    Send-Lines @("shot $png")
    for ($i = 0; $i -lt 100 -and -not (Test-Path $png); $i++) { Start-Sleep -Milliseconds 100 }
    if (Test-Path $png) { $png } else { "no shot" }
  }
  "quit" { Send-Lines @("quit") }
}
