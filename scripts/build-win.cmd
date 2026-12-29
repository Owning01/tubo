@echo off
rem Compila Tubo para Windows -> build\Tubo.exe
rem Ajusta las rutas de abajo si tu Blood, clang o MSVC viven en otro lado.
setlocal
call "G:\Dev\toolchains\msvc\Install\VC\Auxiliary\Build\vcvars64.bat" >nul
set "PATH=G:\Dev\blood-win\src;G:\Dev\toolchains\llvm\bin;%PATH%"
set "BLOOD_CC=G:\Dev\toolchains\llvm\bin\clang.exe"
set "BLOOD_STD_STORE=G:\Dev\blood-win\src\std-store"
cd /d "%~dp0.."
call blood pkg lock >nul
if errorlevel 1 exit /b 1
call blood pkg fetch >nul
if errorlevel 1 exit /b 1
if not exist build mkdir build
call blood build tubo.app.main -o build\Tubo.exe --release --opt s --lto thin
set "RC=%ERRORLEVEL%"
if "%RC%"=="0" powershell -NoProfile -ExecutionPolicy Bypass -File "scripts\gui-subsystem.ps1" -Exe "build\Tubo.exe"
if "%RC%"=="0" if exist "assets\tubo.ico" powershell -NoProfile -ExecutionPolicy Bypass -File "scripts\set-icon.ps1" -Exe "build\Tubo.exe" -Ico "assets\tubo.ico"
exit /b %RC%
