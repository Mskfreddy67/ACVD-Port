ARMORED CORE: VERDICT DAY - unofficial native PC port - TESTER PACKAGE
=======================================================================

This is an early test build for enthusiasts. It is NOT the game: this package contains no game
data, no game code, no PS3 system software and no keys, and it decrypts nothing. It holds the
port's source code and a setup that builds the game ON YOUR PC from YOUR OWN copy of the game
and YOUR OWN PS3 system software. Nothing built from them may be shared.

Not affiliated with, endorsed or sponsored by FromSoftware, Bandai Namco Entertainment or Sony
Interactive Entertainment. ARMORED CORE is a trademark of its owners.


1. WHAT YOU NEED
----------------
- CPU: x86-64-v3 (AVX2, FMA3, BMI2): Intel Haswell (4th gen Core, 2013) or newer, AMD Zen 1
  (Ryzen 1000) or newer. The setup checks this and stops on older CPUs.
- Windows 10 or 11, 64-bit, with a Direct3D 11 GPU. (Linux with Wine 9+ works too: see 5.)
- About 15 GB free disk space on a normal local folder (not Downloads, OneDrive or Temp),
  e.g. C:\Games\ACVD. Internet for the first setup (the build tools are downloaded, ~200 MB).
- RPCS3 (a recent build from rpcs3.net) with the PS3 system software (firmware) 4.93 installed
  in it (File > Install Firmware), as you use it to play. The setup finds it in the usual
  places (C:\RPCS3, your user folder, Downloads...) or asks for its folder. It only runs
  "rpcs3.exe --decrypt" on COPIES of the game's EBOOT.BIN and of 11 system modules from RPCS3's
  dev_flash; your RPCS3, its settings and games are not changed. (No PS3UPDAT.PUP is needed
  unless RPCS3 has no firmware yet: then the setup asks for it and RPCS3 installs it.)
- Your own copy of the game: ARMORED CORE: VERDICT DAY, USA disc BLUS31194, disc version
  01.00, as RPCS3 plays it: the setup takes it from RPCS3's game list, or asks for it. Either a
  folder holding PS3_GAME (a disc dump) or a DECRYPTED .iso (copied out into local\disc, about
  6 GB more). An encrypted Redump ISO does not work: decrypt it first (as you did for RPCS3).
  The European disc BLES01898 is not supported yet.
Every input is checked by its SHA-256 after decryption; anything else is refused with a message
that names the file. (Advanced: -Decrypted <folder> takes files you decrypted yourself: EBOOT.elf,
libsre libsail libpamf libdmux libdmuxpamf libadec libvpost libatrac3plus libatxdec libat3dec
libspurs_jq as .prx, flashATRAC.pic, flashMP3.pic.)


2. SETUP (Windows)
------------------
1. Unzip this package into an empty folder, e.g. C:\Games\ACVD.
2. Double-click ACVD-Setup.bat. It finds RPCS3 and the game, or asks for them. You can also
   pass them: ACVD-Setup.bat -Rpcs3 C:\RPCS3 -Disc D:\ACVD   (or -Disc D:\ACVD.iso)
3. It then works through 8 steps (15-60 minutes, mostly step 7, the compile):
   toolchain download, tools, decrypted files, import, PowerPC recompile, SPU recompile,
   build acvd.exe, settings. If it stops, fix what it says and run it again: finished steps
   are skipped. Everything it does is written to setup.log.
4. Start the game with the desktop shortcut "ACVD (native port)" or Play-ACVD.bat.
   The FIRST start copies the game's data install (about 5.5 GB, a few minutes, as on the PS3),
   then the game's first-run setup (emblem, pilot name, team) follows.

Settings are in user\settings.ini (made by the setup: borderless window on the main display,
frame rate cap 60 = 60 fps menus and the game's own 30 fps in missions, render_scale 100, or 75
on displays above 1440 lines). Saves go to user\savedata. F11 or Alt+Enter switch window modes.


3. CONTROLS
-----------
Xbox-style controllers (XInput) work as a PS3 pad: A = Cross, B = Circle, X = Square,
Y = Triangle, LB/RB = L1/R1, LT/RT = L2/R2, Back = Select, Start = Start.
Keyboard and mouse (defaults; change them in user\settings.ini, [keyboard] and [menu]):
  Move W A S D              Turn / look: mouse (or I J K L, Num8/4/5/6)
  Boost Space (hold: rise)  Quick boost Shift      Over boost Ctrl
  Right arm weapon: right mouse button      Left arm weapon: left mouse button
  Shoulder weapon C         Switch weapon Q (left) / E (right), hold to reload
  Lock on: middle mouse     Reset view V           Pause Tab / Escape    Select Enter
  Menus: arrows or W A S D, Enter/Space = confirm, Escape/Backspace = back; the mouse points
  and clicks (left: choose, right: back, wheel: up/down).


4. KNOWN ISSUES (please do not report these)
-------------------------------------------
- Online play, World Mode and anything that needs the PSN servers are unavailable; the game
  starts offline ("Starting the game offline").
- The intro movie cannot be skipped with Start.
- Tested so far: boot, first-run setup, World Menu, Workshop / Assembly, AC Test and story
  mission 01. Other missions and maps are untested: reports about them are very welcome.
- Some SPU code (a few % of the game's SPU programs) is not pre-compiled and runs in an
  interpreter the first time; a scene may stutter or run slower than 30 fps where it is used.
  Reports with the scene name help.
- Running natively on Windows is new: the port was developed under Wine. Anything that works
  differently on Windows (fps, audio, controller, crashes) is exactly what we want to hear.
- On the first start the screen stays dark for a while during the data install.


5. LINUX (Wine)
---------------
./acvd-setup.sh [--rpcs3 flatpak|<rpcs3 binary or AppImage>] [--disc <folder or .iso>]
Without options it uses the RPCS3 flatpak (net.rpcs3.RPCS3) or `rpcs3` on PATH, and the game
from RPCS3's game list. Needs wine, cmake 3.25+, ninja, curl, tar, xz (and 7z or bsdtar for an
ISO). It uses its own Wine prefix (local/wineprefix).
Start with ./play.sh. DXVK is recommended: put DXVK's x64 d3d11.dll and dxgi.dll next to
acvd.exe. A controller with stick drift can move menu cursors by itself (Wine passes it through).


6. FEEDBACK
-----------
Run Make-Report.bat (Linux: ./make-report.sh) after the problem happened (before you start the
game again). It writes acvd-report-<date>.zip in this folder. It contains ONLY:
  report.txt     port version, CPU model, GPU name and driver version, Windows version,
                 RAM size, display mode, and the list of files below
  perf.txt       frame-time summary of the last run (per minute), counts of warnings/errors
  acvd.log       the last run's log, trimmed (start, warnings and errors, end)
  settings.ini   your settings (display, mouse, key bindings)
  setup-log.txt  the end of setup.log
It contains no saves, no game files, no screenshots and no personal data: folder paths are
written as <install>, your user folder as %USERPROFILE% and your account name as <user>.
Open the zip and check it before you send it.
Send it with a few words (what you did, what you expected, what happened) to:
  [FEEDBACK ADDRESS - to be filled in before publishing]


7. LICENSES
-----------
The port is MIT-licensed (port\LICENSE). The game you build also contains parts of LLVM's
libc++/libunwind/compiler-rt, the mingw-w64 runtime (incl. gdtoa) and zlib: their notices are in
port\THIRD_PARTY.md and port\licenses\ (and at the end of this file). The build tools
(llvm-mingw, CMake, Ninja) are downloaded from their official release pages by the setup.
