# ACVD-Setup: builds the ACVD native port on this PC from the player's own disc and PS3 system
# software (run through ACVD-Setup.bat in the unzipped package folder; tools/acvd-setup.sh is the
# Linux counterpart with the same steps and checks).
#   ACVD-Setup.bat [-Rpcs3 <RPCS3 folder or rpcs3.exe>] [-Disc <folder or .iso>] [-Pup <PS3UPDAT.PUP>]
#                  [-Decrypted <folder>] [-Jobs N]
#   -Rpcs3      your RPCS3 (found by itself in the usual places): it decrypts copies of EBOOT.BIN and
#               11 system modules (rpcs3.exe --decrypt); the modules and flashATRAC.pic/flashMP3.pic
#               come from its dev_flash (system software 4.93). RPCS3 itself is not changed.
#   -Disc       the game: a folder holding PS3_GAME (disc dump, the folder RPCS3 lists) or a
#               decrypted .iso (copied out into local\disc, ~6 GB). Default: RPCS3's games.yml entry.
#   -Pup        PS3UPDAT.PUP 4.93: only needed when RPCS3 has no system software (RPCS3 then
#               installs it; its window asks), else only hash-checked
#   -Decrypted  a folder with files you decrypted yourself instead (EBOOT.elf, the 11 <module>.prx,
#               flashATRAC.pic, flashMP3.pic)
# Missing paths are asked for. Each step records what it was made from (local\state\<step>.txt) and
# is skipped when that matches, so an interrupted setup resumes. Output also goes to setup.log.
# Nothing leaves this PC except the toolchain downloads (data\toolchain.txt, checked by SHA-256).
param([string]$Disc = "", [string]$Decrypted = "", [string]$Rpcs3 = "", [string]$Pup = "", [int]$Jobs = 0)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)   # the package folder (port\tools\..\..)
$port = Join-Path $here "port"
$data = Join-Path $here "local"
$user = Join-Path $here "user"
$LLE = "libsre libsail libpamf libdmux libdmuxpamf libadec libvpost libatrac3plus libatxdec libat3dec libspurs_jq".Split(" ")
New-Item -ItemType Directory -Force -Path (Join-Path $data "state"), $user, (Join-Path $data "gen\ppu"), (Join-Path $data "gen\spu") | Out-Null
Start-Transcript -Append -Path (Join-Path $here "setup.log") | Out-Null
$srcId = (Get-Content (Join-Path $port "VERSION") -TotalCount 1) + "-" + $(if (Test-Path (Join-Path $port "SOURCE_ID")) { (Get-Content (Join-Path $port "SOURCE_ID") -TotalCount 1) } else { "dev" })
Write-Host "== ACVD setup $srcId $((Get-Date).ToUniversalTime().ToString('yyyy-MM-dd HH:mm')) UTC"
if ($Jobs -le 0) { $Jobs = [Environment]::ProcessorCount }

function Ask([string]$value, [string]$prompt) {
  while (-not $value) { $value = (Read-Host $prompt).Trim().Trim('"') }
  return $value.Trim('"')
}
function Fail([string]$msg) { Write-Host ""; Write-Host "SETUP STOPPED: $msg" -ForegroundColor Red; Stop-Transcript | Out-Null; Read-Host "Press Enter to close"; exit 1 }
$script:t0 = Get-Date
function Step([string]$name) { $script:t0 = Get-Date; Write-Host ""; Write-Host "== [$((Get-Date).ToString('HH:mm:ss'))] $name" -ForegroundColor Cyan }
function Done([string]$name) { Write-Host ("   ({0}: {1:n0} s)" -f $name, ((Get-Date) - $script:t0).TotalSeconds) }
function StampOk([string]$s, [string]$v) { $f = Join-Path $data "state\$s.txt"; (Test-Path $f) -and ((Get-Content $f -Raw) -eq $v) }
function StampSet([string]$s, [string]$v) { Set-Content -NoNewline -Path (Join-Path $data "state\$s.txt") -Value $v }
# Native tools: their output goes to the window and setup.log (lines matching $skip are left out,
# $last > 0 keeps only the last lines); returns only the exit code. Exit codes decide: Windows
# PowerShell 5.1 turns a tool's stderr lines into error records.
function Run([string]$exe, [string[]]$argv, [string]$skip = "", [int]$last = 0) {
  $ErrorActionPreference = "Continue"
  $lines = @(& $exe @argv 2>&1 | ForEach-Object { "$_" } | Where-Object { -not $skip -or $_ -notmatch $skip })
  $code = $LASTEXITCODE
  if ($last -gt 0) { $lines = @($lines | Select-Object -Last $last) }
  $lines | ForEach-Object { Write-Host "   $_" }
  return $code
}

# RPCS3: the folder with rpcs3.exe (dev_flash and games.yml live there).
$rpcsDir = ""
if ($Rpcs3) { $rpcsDir = if (Test-Path $Rpcs3 -PathType Leaf) { Split-Path -Parent $Rpcs3 } else { $Rpcs3 } }
if (-not $Decrypted -and -not $rpcsDir) {
  $cands = @("C:\RPCS3", "D:\RPCS3", "C:\Program Files\RPCS3", "C:\Games\RPCS3", (Join-Path $env:USERPROFILE "RPCS3"),
    (Join-Path $env:LOCALAPPDATA "RPCS3"), (Join-Path ([Environment]::GetFolderPath("Desktop")) "RPCS3"))
  $cands += @(Get-ChildItem -Directory -ErrorAction SilentlyContinue (Join-Path $env:USERPROFILE "Downloads") -Filter "rpcs3*" | ForEach-Object { $_.FullName })
  $rpcsDir = $cands | Where-Object { $_ -and (Test-Path (Join-Path $_ "rpcs3.exe")) } | Select-Object -First 1
  while (-not $rpcsDir -or -not (Test-Path (Join-Path $rpcsDir "rpcs3.exe"))) {
    $a = Ask "" "Your RPCS3 folder (the one with rpcs3.exe)"
    $rpcsDir = if (Test-Path $a -PathType Leaf) { Split-Path -Parent $a } else { $a }
  }
}
if ($rpcsDir) {
  $rpcsDir = (Resolve-Path $rpcsDir).Path
  Write-Host "RPCS3: $rpcsDir"
}
# The game: -Disc, else RPCS3's game list (games.yml: "BLUS31194: <path>"), else asked.
if (-not $Disc -and $rpcsDir) {
  foreach ($y in @((Join-Path $rpcsDir "config\games.yml"), (Join-Path $rpcsDir "games.yml"))) {
    $line = Get-Content $y -ErrorAction SilentlyContinue | Where-Object { $_ -match "^BLUS31194:" } | Select-Object -First 1
    if ($line) { $Disc = ($line -replace "^BLUS31194:\s*", "").Trim().Trim('"').Trim("'").TrimEnd('/', '\'); Write-Host "game from RPCS3's game list: $Disc"; break }
  }
}
while (-not $Disc -or -not (Test-Path $Disc)) { $Disc = Ask "" "The game: its folder (holding PS3_GAME) or a decrypted .iso" }
if ((Test-Path $Disc -PathType Leaf) -and $Disc -match "\.iso$") {
  $iso = (Resolve-Path $Disc).Path
  $Disc = Join-Path $data "disc"
  $isoKey = "$iso|$((Get-Item $iso).Length)"
  if ((Test-Path (Join-Path $Disc "PS3_GAME\PARAM.SFO")) -and (StampOk "iso" $isoKey)) { Write-Host "ISO copied out already: $Disc" } else {
    Write-Host "copying the game out of the ISO into $Disc (~6 GB)"
    $img = Mount-DiskImage -ImagePath $iso -PassThru
    try {
      $letter = ($img | Get-Volume).DriveLetter
      if (-not $letter) { Fail "Windows could not mount $iso (is it decrypted?)" }
      New-Item -ItemType Directory -Force -Path $Disc | Out-Null
      robocopy "$($letter):\" $Disc /E /NFL /NDL /NJH /NJS /R:1 /W:1 | Out-Null
      if ($LASTEXITCODE -ge 8) { Fail "copying out of the ISO failed (robocopy $LASTEXITCODE)" }
    } finally { Dismount-DiskImage -ImagePath $iso | Out-Null }
    StampSet "iso" $isoKey
  }
}
if (-not (Test-Path (Join-Path $Disc "PS3_GAME"))) {
  $sub = Get-ChildItem -Directory $Disc -ErrorAction SilentlyContinue | Where-Object { Test-Path (Join-Path $_.FullName "PS3_GAME") } | Select-Object -First 1
  if ($sub) { $Disc = $sub.FullName }
}
if (-not (Test-Path (Join-Path $Disc "PS3_GAME\PARAM.SFO"))) { Fail "no PS3_GAME\PARAM.SFO in $Disc (give the game's folder or a decrypted ISO)" }
$Disc = (Resolve-Path $Disc).Path
$drive = (Get-Item $here).PSDrive
if ($drive -and ($drive.Free / 1GB) -lt 15) { Write-Host ("WARNING: only {0:n0} GB free on {1}:; the setup and the game's install need about 15 GB" -f ($drive.Free / 1GB), $drive.Name) -ForegroundColor Yellow }
if ($here -match "OneDrive|\\Downloads\\|\\Temp\\") { Write-Host "WARNING: this folder is in Downloads, Temp or OneDrive; Windows may delete or upload files here. A folder like C:\Games\ACVD is better." -ForegroundColor Yellow }

# 1. toolchain
Step "1/8 toolchain (llvm-mingw, CMake, Ninja; pinned by SHA-256)"
& (Join-Path $port "tools\bootstrap.ps1") -BuildOnly
$tools = Join-Path $port "local\tools"
$dirs = Get-Content (Join-Path $port "data\toolchain.txt") | Where-Object { $_ -and -not $_.StartsWith("#") } | ForEach-Object { Join-Path $tools (($_ -split "\s+")[4]) }
$env:PATH = ($dirs -join ';') + ';' + $env:PATH
Done "toolchain"

$bdir = Join-Path $data "build"
function Configure {
  $rc = Run "cmake" @("-S", $port, "-B", $bdir, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++",
    "-DACVD_GEN_DIR=$data\gen\ppu", "-DACVD_SPU_GEN_DIR=$data\gen\spu", "-DACVD_SPU_LIB=")
  if ($rc -ne 0) { Fail "CMake could not configure the build (see above)" }
}

# 2. preparation tools and the CPU check
Step "2/8 preparation tools (acvd-prep, acvd-recomp, acvd-spurecomp)"
Configure
if ((Run "cmake" @("--build", $bdir, "-j", "$Jobs", "--target", "acvd-prep", "acvd-recomp", "acvd-spurecomp")) -ne 0) { Fail "the tools did not build (see above)" }
$prep = Join-Path $bdir "acvd-prep.exe"
if ((Run $prep @("cpu")) -ne 0) { Fail "this CPU cannot run the port" }
Done "tools"

# 3. decrypted files: the player's RPCS3 decrypts copies (it is not changed)
Step "3/8 game and decrypted files (your RPCS3)"
if ((Run $prep @("check-disc", "--disc", $Disc)) -ne 0) { Fail "this is not the supported disc folder; nothing was built (README-TESTER.txt, 'What you need')" }
if (-not $Decrypted) {
  $Decrypted = Join-Path $data "decrypted"
  $ErrorActionPreference = "Continue"
  $null = & $prep check --disc $Disc --files $Decrypted 2>&1
  $ErrorActionPreference = "Stop"
  if ($LASTEXITCODE -eq 0) { Write-Host "   decrypted files present and checked: $Decrypted" } else {
    $exe = Join-Path $rpcsDir "rpcs3.exe"
    $flash = Join-Path $rpcsDir "dev_flash"
    $verFile = Join-Path $flash "vsh\etc\version.txt"
    if (-not (Test-Path $verFile)) {
      Write-Host "   RPCS3 has no PS3 system software installed."
      $Pup = Ask $Pup "PS3UPDAT.PUP (system software 4.93) for RPCS3 to install"
      Write-Host "   RPCS3 installs $Pup now: answer its window, then close RPCS3 when it is done."
      $p = Start-Process -FilePath $exe -ArgumentList @("--installfw", ('"' + $Pup + '"')) -PassThru
      $p.WaitForExit()
    }
    $ver = (Get-Content $verFile -ErrorAction SilentlyContinue | Select-String "^release:").Line
    if ($ver -notmatch "04\.9300") { Fail "RPCS3's system software is '$ver'; the port needs 4.93: RPCS3 > File > Install Firmware > PS3UPDAT.PUP" }
    $Rpcs3 = $exe
    if ($true) {
      $work = Join-Path $data "rpcs3-work"
      New-Item -ItemType Directory -Force -Path $work, $Decrypted | Out-Null
      Copy-Item -Force (Join-Path $Disc "PS3_GAME\USRDIR\EBOOT.BIN") $work
      $argv = @("--decrypt", (Join-Path $work "EBOOT.BIN"))
      foreach ($m in $LLE) { Copy-Item -Force (Join-Path $flash "sys\external\$m.sprx") $work; $argv += @("--decrypt", (Join-Path $work "$m.sprx")) }
      Copy-Item -Force (Join-Path $flash "sys\external\flashATRAC.pic"), (Join-Path $flash "sys\external\flashMP3.pic") $Decrypted
      Write-Host "   RPCS3 decrypts EBOOT.BIN and 11 system modules (your RPCS3's settings and games are not changed)"
      $p = Start-Process -FilePath $Rpcs3 -ArgumentList ($argv | ForEach-Object { '"' + $_ + '"' }) -PassThru -WindowStyle Minimized
      if (-not $p.WaitForExit(300000)) { $p.Kill(); Fail "RPCS3 did not finish decrypting in 5 minutes" }
      Move-Item -Force (Join-Path $work "EBOOT.elf") $Decrypted -ErrorAction SilentlyContinue
      foreach ($m in $LLE) { Move-Item -Force (Join-Path $work "$m.prx") $Decrypted -ErrorAction SilentlyContinue }
      Remove-Item -Recurse -Force $work
    }
  }
}
if ($Pup -and (Test-Path $Pup)) { $ErrorActionPreference = "Continue"; & $prep check --disc $Disc --files $Decrypted --pup $Pup 2>&1 | Select-Object -First 1 | ForEach-Object { Write-Host "   $_" }; $ErrorActionPreference = "Stop" }
if ((Run $prep @("check", "--disc", $Disc, "--files", $Decrypted)) -ne 0) { Fail "the inputs above are not right; nothing was built (README-TESTER.txt, 'What you need')" }
Done "inputs"

# 4. import
Step "4/8 import (verify by SHA-256, relocate the system modules)"
$key = "$srcId|$Disc"
if ((StampOk "import" $key) -and (Test-Path (Join-Path $data "game\BLUS31194\lle\libspurs_jq.elf"))) { Write-Host "   up to date" } else {
  if ((Run $prep @("import", "--disc", $Disc, "--files", $Decrypted, "--data", $data) "" 4) -ne 0) { Fail "the import failed" }
  StampSet "import" $key
}
Done "import"

# 5. PPU recompilation
Step "5/8 recompile the game's PowerPC code (acvd-recomp emit)"
if ((StampOk "emit" $srcId) -and (Test-Path (Join-Path $data "gen\ppu\ppu_functab.cpp"))) { Write-Host "   up to date" } else {
  Remove-Item -Force (Join-Path $data "gen\ppu\*.cpp"), (Join-Path $data "gen\ppu\gen_info.txt") -ErrorAction SilentlyContinue
  $argv = @("emit", (Join-Path $data "game\BLUS31194\eboot.elf"), (Join-Path $data "gen\ppu"), "--hooks", (Join-Path $port "data\ppu_hooks.txt"))
  foreach ($m in $LLE) { $argv += @("--module", (Join-Path $data "game\BLUS31194\lle\$m.elf")) }
  if ((Run (Join-Path $bdir "acvd-recomp.exe") $argv "" 3) -ne 0) { Fail "the recompiler failed" }
  StampSet "emit" $srcId
}
Done "emit"

# 6. SPU code: records from the shipped manifest (positions only) + any the player collected
Step "6/8 recompile the game's SPU code (manifest -> records -> acvd-spurecomp)"
$cache = Join-Path $data "spu_cache"
$n = if (Test-Path $cache) { (Get-ChildItem $cache -Filter *.spurec).Count } else { 0 }
if ((StampOk "spu" "$srcId|$n") -and (Get-ChildItem (Join-Path $data "gen\spu") -Filter *.cpp -ErrorAction SilentlyContinue)) { Write-Host "   up to date" } else {
  if ((Run $prep @("spu-records", "--manifest", (Join-Path $port "data\acvd_spu_manifest.txt"), "--out", $cache, (Join-Path $data "game\BLUS31194")) "" 3) -ne 0) {
    Fail "the SPU code records could not be rebuilt (see above)" }
  Remove-Item -Force (Join-Path $data "gen\spu\*.cpp") -ErrorAction SilentlyContinue
  if ((Run (Join-Path $bdir "acvd-spurecomp.exe") @((Join-Path $data "gen\spu"), $cache) "" 2) -ne 0) { Fail "the SPU recompiler failed" }
  $n = (Get-ChildItem $cache -Filter *.spurec).Count
  StampSet "spu" "$srcId|$n"
}
Done "spu"

# 7. build
Step "7/8 build acvd.exe (-j $Jobs; the longest step, 20-60 minutes)"
Configure
if ((Run "cmake" @("--build", $bdir, "-j", "$Jobs", "--target", "acvd") '^\[\d+/\d+\]') -ne 0) { Fail "the game did not build (see above)" }
Copy-Item -Force (Join-Path $bdir "acvd.exe") (Join-Path $here "acvd.exe")
Done "build"

# 8. settings, play script, shortcut
Step "8/8 settings, Play-ACVD.bat, desktop shortcut"
$null = Run $prep @("settings", "--file", (Join-Path $user "settings.ini"))
Set-Content -Path (Join-Path $here "Play-ACVD.bat") -Encoding ASCII -Value "@echo off`r`ncd /d `"%~dp0`"`r`nstart `"`" acvd.exe --data local --user user %*`r`n"
try {
  $ws = New-Object -ComObject WScript.Shell
  $lnk = $ws.CreateShortcut((Join-Path ([Environment]::GetFolderPath("Desktop")) "ACVD (native port).lnk"))
  $lnk.TargetPath = Join-Path $here "acvd.exe"
  $lnk.Arguments = "--data local --user user"
  $lnk.WorkingDirectory = $here
  $lnk.Save()
  Write-Host "   desktop shortcut: ACVD (native port)"
} catch { Write-Host "   (no desktop shortcut: $_)" }
Done "settings"
Write-Host ("   disk used by this folder: {0:n1} GB" -f ((Get-ChildItem -Recurse -File $here -ErrorAction SilentlyContinue | Measure-Object Length -Sum).Sum / 1GB))
Write-Host ""
Write-Host "READY. Start the game with Play-ACVD.bat or the desktop shortcut. Feedback: Make-Report.bat" -ForegroundColor Green
Stop-Transcript | Out-Null
Read-Host "Press Enter to close"
