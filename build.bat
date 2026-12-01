@echo off
rem Punto de entrada de build de PCSX2 (Windows x64).
rem Doble clic = build Release incremental. Opciones: build.bat -Help
rem Ejemplos:  build.bat devel -Run    build.bat debug -Clean    build.bat -UpdateDeps
setlocal
set "POWERSHELL_TELEMETRY_OPTOUT=1"
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\build\build.ps1" %*
exit /b %ERRORLEVEL%
