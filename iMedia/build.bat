@echo off
setlocal
cd /d "%~dp0"

where cl >nul 2>&1 && goto have_cl
set "VCVARS="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto no_vswhere
setlocal EnableDelayedExpansion
for /f "usebackq delims=" %%I in (`""!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath"`) do if exist "%%I\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%I\VC\Auxiliary\Build\vcvars64.bat"
endlocal & set "VCVARS=%VCVARS%"
:no_vswhere
if not defined VCVARS (echo Visual Studio C++ compiler not found. & exit /b 1)
call "%VCVARS%" >nul
:have_cl

set "KERO=..\Kerosene"
set "RADIO="
for /d %%D in ("..\*Custom-Radio-Station*") do set "RADIO=%%D"
if not defined RADIO if exist "radio-patches\radio_engine.cpp" set "RADIO=radio-patches"

if not exist build mkdir build
if exist build\iMedia.asi del /f /q build\iMedia.asi
lib /nologo /DEF:"%KERO%\sdk\vicehook\ViceHook.def" /MACHINE:X64 /OUT:build\ViceHook.lib
if errorlevel 1 exit /b 1

cl /nologo /c /MP4 /O2 /MT /W0 /D_CRT_SECURE_NO_WARNINGS /I"%RADIO%\third_party" /I"third_party\rbf_sdk\runtime" /I"third_party\rbf_sdk\build" "%RADIO%\src\decoders_impl.c" "%RADIO%\src\vorbis_impl.c" src\rbf_edit_wrap.c /Fo:build\
if errorlevel 1 exit /b 1

set "CXXFLAGS=/nologo /c /MP4 /std:c++20 /O2 /EHsc /MT /utf-8 /permissive- /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /Isrc /I"%KERO%\sdk\vicehook\inc" /I"%KERO%\include" /I"%RADIO%\src" /I"%RADIO%\third_party""

cl %CXXFLAGS% ^
  src\game_adapter.cpp ^
  src\main.cpp ^
  src\wheel_inject.cpp ^
  src\text_hook.cpp ^
  src\game_audio.cpp ^
  src\audio_fx.cpp ^
  src\custom_logo.cpp ^
  src\rbf_phone.cpp ^
  src\vise_bridge.cpp ^
  src\ihack.cpp ^
  src\ringtone.cpp ^
  /Fo:build\
if errorlevel 1 exit /b 1

cl %CXXFLAGS% ^
  "%RADIO%\src\radio_engine.cpp" ^
  "%RADIO%\src\tags.cpp" ^
  "%RADIO%\src\youtube.cpp" ^
  "%RADIO%\src\spotify.cpp" ^
  "%RADIO%\src\spotify_capture.cpp" ^
  "%RADIO%\src\apple_uia.cpp" ^
  "%RADIO%\src\loudness.cpp" ^
  "%RADIO%\src\level.cpp" ^
  "%RADIO%\src\mf_audio.cpp" ^
  "%RADIO%\src\wheel_probe.cpp" ^
  "%RADIO%\src\world_mix.cpp" ^
  "%RADIO%\src\meta_hook.cpp" ^
  "%RADIO%\src\song_hook.cpp" ^
  "%RADIO%\src\radio_objects.cpp" ^
  /Fo:build\
if errorlevel 1 exit /b 1

link /NOLOGO /DLL /OUT:build\iMedia.asi ^
  build\game_adapter.obj ^
  build\main.obj ^
  build\wheel_inject.obj ^
  build\text_hook.obj ^
  build\game_audio.obj ^
  build\audio_fx.obj ^
  build\custom_logo.obj ^
  build\rbf_phone.obj ^
  build\vise_bridge.obj ^
  build\ihack.obj ^
  build\ringtone.obj ^
  build\radio_engine.obj ^
  build\tags.obj ^
  build\youtube.obj ^
  build\spotify.obj ^
  build\spotify_capture.obj ^
  build\apple_uia.obj ^
  build\loudness.obj ^
  build\level.obj ^
  build\mf_audio.obj ^
  build\wheel_probe.obj ^
  build\world_mix.obj ^
  build\meta_hook.obj ^
  build\song_hook.obj ^
  build\radio_objects.obj ^
  build\decoders_impl.obj ^
  build\vorbis_impl.obj ^
  build\rbf_edit_wrap.obj ^
  build\ViceHook.lib winmm.lib winhttp.lib ole32.lib gdi32.lib user32.lib advapi32.lib shell32.lib windowsapp.lib windowscodecs.lib oleaut32.lib mfplat.lib mfreadwrite.lib mfuuid.lib
if errorlevel 1 exit /b 1
if not exist build\iMedia.asi exit /b 1

echo Built build\iMedia.asi
exit /b 0
