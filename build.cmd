@echo off
rem Builds the driver, settings window and test host into build\
setlocal
cd /d "%~dp0"
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set VS=%%i
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist build\obj mkdir build\obj
set FLAGS=/nologo /std:c++20 /EHsc /W4 /WX /O2 /MT /DUNICODE /D_UNICODE /DNOMINMAX /external:I asiosdk /external:W0 /Idriver /Icommon /Fobuild\obj\
cl %FLAGS% /LD driver\driver.cpp driver\input.cpp driver\output.cpp /Fe:build\SampleTap.dll /link /DEF:driver\driver.def ole32.lib mmdevapi.lib avrt.lib winmm.lib user32.lib advapi32.lib uuid.lib || exit /b 1
cl %FLAGS% testhost\testhost.cpp /Fe:build\testhost.exe /link ole32.lib mmdevapi.lib winmm.lib user32.lib advapi32.lib uuid.lib || exit /b 1
rc /nologo /fo build\obj\settings.res settings\settings.rc || exit /b 1
cl %FLAGS% settings\settings.cpp build\obj\settings.res /Fe:build\SampleTapSettings.exe /link /SUBSYSTEM:WINDOWS /MANIFEST:NO user32.lib gdi32.lib ole32.lib comctl32.lib gdiplus.lib dwmapi.lib uxtheme.lib advapi32.lib version.lib winhttp.lib shell32.lib uuid.lib || exit /b 1
echo Build OK
