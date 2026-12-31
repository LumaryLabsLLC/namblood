@echo off
rem Puts the NAM Blood plugins (VST3 and CLAP) where DAWs look for them. Double-click it.
rem For everyone on this PC when Windows lets it (it asks), or for you alone.
setlocal
title NAM Blood plugins
set "HERE=%~dp0"
set "SELF=%~f0"
set "MINE_VST3=%LOCALAPPDATA%\Programs\Common\VST3"
set "MINE_CLAP=%LOCALAPPDATA%\Programs\Common\CLAP"

if not exist "%HERE%Plugins\NAM Blood.vst3" (
  echo The Plugins folder is not beside this file. Unzip the whole download first.
  if not "%~1"=="quiet" pause
  exit /b 1
)

if "%~1"=="everyone" (
  call :install "%CommonProgramFiles%\VST3" "%CommonProgramFiles%\CLAP"
  exit /b
)
if "%~1"=="quiet" goto mine

echo Installing for everyone on this PC. Windows asks for your permission.
powershell -NoProfile -ExecutionPolicy Bypass -Command "try { $p = Start-Process -FilePath $env:SELF -ArgumentList 'everyone' -Verb RunAs -WindowStyle Hidden -Wait -PassThru; exit $p.ExitCode } catch { exit 9 }"
if %errorlevel%==0 (
  rem One copy only: an older one of yours would show up twice.
  if exist "%MINE_VST3%\NAM Blood.vst3" rmdir /s /q "%MINE_VST3%\NAM Blood.vst3"
  if exist "%MINE_CLAP%\NAM Blood" rmdir /s /q "%MINE_CLAP%\NAM Blood"
  goto done
)
if not %errorlevel%==9 goto failed
echo No permission: installing for you alone.

:mine
call :install "%MINE_VST3%" "%MINE_CLAP%"
if errorlevel 1 goto failed

:done
echo.
echo Installed: NAM Blood and NAM Blood Synth, as VST3 and CLAP.
echo Open the NAM Blood app once, so the plugins can find it, then restart your DAW or rescan its plugins.
if not "%~1"=="quiet" pause
exit /b 0

:failed
echo.
echo The plugins could not be copied. Close your DAW, then try again.
if not "%~1"=="quiet" pause
exit /b 1

rem :install <VST3 folder> <CLAP folder>: replaces what is there.
:install
if exist "%~1\NAM Blood.vst3" rmdir /s /q "%~1\NAM Blood.vst3"
if exist "%~1\NAM Blood.vst3" exit /b 1
if exist "%~2\NAM Blood" rmdir /s /q "%~2\NAM Blood"
if exist "%~2\NAM Blood" exit /b 1
xcopy "%HERE%Plugins\NAM Blood.vst3" "%~1\NAM Blood.vst3\" /e /i /q /y >nul || exit /b 1
xcopy "%HERE%Plugins\CLAP\NAM Blood" "%~2\NAM Blood\" /e /i /q /y >nul || exit /b 1
exit /b 0
