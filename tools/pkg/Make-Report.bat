@echo off
rem Makes a feedback zip (no saves, no personal data; README-TESTER.txt lists what is in it).
cd /d "%~dp0"
if not exist "local\build\acvd-prep.exe" (
  echo Run ACVD-Setup.bat first: the report tool is built by the setup.
  pause
  exit /b 1
)
for /f %%t in ('powershell -NoProfile -Command "(Get-Date).ToUniversalTime().ToString('yyyyMMdd-HHmm')"') do set STAMP=%%t
"local\build\acvd-prep.exe" report --install "%~dp0." --out "%~dp0acvd-report-%STAMP%.zip"
echo.
echo Report written: acvd-report-%STAMP%.zip (check its contents before sharing it).
explorer /select,"%~dp0acvd-report-%STAMP%.zip"
pause
