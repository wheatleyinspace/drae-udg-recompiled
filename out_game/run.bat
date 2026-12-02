@echo off
cd /d "%~dp0build"
echo Launching udg_recomp.exe %*
udg_recomp.exe --eh-trace %*
echo.
echo Exited with code %ERRORLEVEL%
pause
