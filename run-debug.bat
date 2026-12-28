@echo off
REM OpenScaler debug v0.4.1 (GPU build)
setlocal
cd /d "%~dp0"
echo OpenScaler debug v0.4.1
echo Folder: %~dp0
echo Windows architecture: %PROCESSOR_ARCHITECTURE%
echo.
dir /b "%~dp0"
echo.
echo === hello-c test (click OK on popup) ===
if exist "%~dp0hello-c.exe" "%~dp0hello-c.exe"
echo hello-c exit code: %errorlevel%
echo.
echo === selftest (includes GPU adapter probe) ===
if exist "%~dp0OpenScaler-debug.exe" "%~dp0OpenScaler-debug.exe" --selftest
echo selftest exit code: %errorlevel%
echo.
echo === OpenScaler ===
if not exist "%~dp0OpenScaler.exe" echo EXE MISSING - extract zip fully / check antivirus.
if exist "%~dp0OpenScaler.exe" "%~dp0OpenScaler.exe"
echo OpenScaler exit code: %errorlevel%
echo.
echo ----- openscaler.log -----
if exist "%~dp0openscaler.log" (type "%~dp0openscaler.log") else (echo No openscaler.log created.)
echo ---------------------------
echo If GPU not used: screenshot THIS whole window and send it + openscaler.log.
pause
endlocal
