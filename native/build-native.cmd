@echo off
rem Build the native runtime (no Dolphin) for Windows with the kit's own clang and Python.
rem usage: build-native.cmd [build folder]   (the folder with game\, tools\ and build\)
setlocal
set "BUILD=%~1"
if "%BUILD%"=="" set "BUILD=E:\Recomps\MOHFrontline-Recomp-v0.2.4-windows-x64\build\MOHFrontline-Recomp"
"%BUILD%\tools\python\python.exe" "%~dp0build_native.py" "%BUILD%"
