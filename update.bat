@echo off
rem Trae los cambios nuevos de PCSX2 oficial (upstream/master) a esta rama sin perder los del fork.
rem Doble clic = actualizar. Opciones: update.bat -Help
rem Ejemplos:  update.bat -DryRun    update.bat -Build    update.bat -Build -UpdateDeps
setlocal
set "POWERSHELL_TELEMETRY_OPTOUT=1"
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\build\update.ps1" %*
set "RC=%ERRORLEVEL%"
rem Con doble clic la ventana se cerraria sola: espera una tecla.
echo %CMDCMDLINE% | find /i "%~0" >nul && pause
exit /b %RC%
