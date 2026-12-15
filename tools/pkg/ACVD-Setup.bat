@echo off
rem Builds the ACVD native port from your own disc and PS3 system software (see README-TESTER.txt).
rem Options: -Disc <folder> -Decrypted <folder> -Rpcs3 <rpcs3.exe> -Pup <PS3UPDAT.PUP> -Jobs N
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0port\tools\acvd-setup.ps1" %*
