@echo off
setlocal enabledelayedexpansion

rem Builds player.exe with MSVC (VS 2019 or newer) against ..\ffmpeg
set "ROOT=%~dp0"
set "FF=%ROOT%..\ffmpeg"

if not exist "%FF%\include\libavcodec\avcodec.h" (
  echo error: FFmpeg headers not found at "%FF%"
  exit /b 1
)

where cl >nul 2>nul
if errorlevel 1 (
  set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
  if not exist "!VSWHERE!" (
    echo error: vswhere.exe not found; run this from a "Developer Command Prompt"
    exit /b 1
  )
  for /f "usebackq tokens=*" %%i in (`"!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSPATH=%%i"
  if not defined VSPATH (
    echo error: MSVC C++ tools not found
    exit /b 1
  )
  call "!VSPATH!\VC\Auxiliary\Build\vcvars64.bat" >nul
  if errorlevel 1 exit /b 1
)

if not exist "%ROOT%build" mkdir "%ROOT%build"
pushd "%ROOT%build"

cl /nologo /std:c++17 /EHsc /O2 /MT /utf-8 /W3 "%ROOT%main.cpp" ^
  /I"%FF%\include" /Fe:"%ROOT%build\player.exe" ^
  /link /LIBPATH:"%FF%\lib" ^
  avformat.lib avcodec.lib avutil.lib swresample.lib swscale.lib ^
  winmm.lib user32.lib gdi32.lib
if errorlevel 1 (
  popd
  echo build failed
  exit /b 1
)

popd
copy /y "%FF%\bin\*.dll" "%ROOT%build\" >nul
echo.
echo Built "%ROOT%build\player.exe"
