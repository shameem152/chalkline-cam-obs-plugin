@echo off
rem Installs Chalkline Cam into OBS 28+ for this computer (OBS also reads plugins from ProgramData). Close OBS first.
rem Put this file next to chalkline-cam.dll and double-click it.
setlocal
set DEST=%ProgramData%\obs-studio\plugins\chalkline-cam\bin\64bit
if not exist "%DEST%" mkdir "%DEST%"
copy /y "%~dp0chalkline-cam.dll" "%DEST%\chalkline-cam.dll" || (pause & exit /b 1)
echo Installed. Start OBS, then Sources ^> + ^> Chalkline Cam (phone).
pause
