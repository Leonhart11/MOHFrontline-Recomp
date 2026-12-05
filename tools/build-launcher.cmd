@echo off
rem Builds only the launcher (MOHFrontline.exe) into ..\dist, using the llvm-mingw clang that setup already downloaded.
rem Usage: tools\build-launcher.cmd [path to llvm-mingw\bin]
setlocal
set "BIN=%~1"
if "%BIN%"=="" set "BIN=E:\Recomps\MOHFrontline-Recomp-v0.2.4-windows-x64\build\MOHFrontline-Recomp\tools\llvm-mingw\bin"
set "REPO=%~dp0.."
if not exist "%REPO%\dist" mkdir "%REPO%\dist"
pushd "%REPO%\launcher"
"%BIN%\llvm-windres.exe" mohf_launcher.rc -O coff -o ..\dist\mohf_launcher.res || goto fail
"%BIN%\clang.exe" -O2 -std=c11 -Wall -Wextra -municode -mwindows -static -DKIT_VER=0.2.5 mohf_launcher.c ..\dist\mohf_launcher.res -lole32 -lshell32 -luuid -lcomctl32 -o ..\dist\MOHFrontline.exe || goto fail
popd
echo Built %REPO%\dist\MOHFrontline.exe
exit /b 0
:fail
popd
echo Build failed.
exit /b 1
