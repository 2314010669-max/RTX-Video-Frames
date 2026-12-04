@echo off
setlocal
if "%~1"=="" (
    echo Usage: Build-Native.cmd "path to Maxine-VFX-SDK" ["path to RTX Video SDK 1.1.0"]
    exit /b 2
)
if not exist "%~f1\nvvfx\include\nvTransferD3D11.h" exit /b 2
set "FEATURE_FLAGS=/DRTX_FRAMES_ONLY"
set "FEATURE_LIB="
if not "%~2"=="" (
    if not exist "%~f2\include\nvsdk_ngx_helpers_vsr.h" exit /b 2
    set FEATURE_FLAGS=/external:I "%~f2\include"
    set FEATURE_LIB="%~f2\lib\Windows\x64\nvsdk_ngx_s.lib"
)
where cl.exe >nul 2>&1 || exit /b 2
pushd "%~dp0" || exit /b 1
if not exist ".build\" mkdir ".build"
rc.exe /nologo /fo .build\native-video.res native-video.rc
if errorlevel 1 goto finish
cl.exe /nologo /std:c++17 /utf-8 /O2 /EHsc /MT /W4 /wd4191 /external:I "%WindowsSdkDir%Include\%WindowsSDKVersion%cppwinrt" /external:I "%~f1\nvvfx\include" /external:I "%~f1\samples\external\cuda\include" %FEATURE_FLAGS% /external:W0 /Fo:.build\native-video.obj /Fe:.build\RTX-Video-Frames.exe native-video.cpp .build\native-video.res /link /SUBSYSTEM:WINDOWS /MANIFEST:NO %FEATURE_LIB% d3d11.lib dxgi.lib d3dcompiler.lib dwmapi.lib runtimeobject.lib windowsapp.lib user32.lib gdi32.lib comctl32.lib shell32.lib winmm.lib advapi32.lib shlwapi.lib ole32.lib version.lib
if errorlevel 1 goto finish
if "%~2"=="" copy /Y ".build\RTX-Video-Frames.exe" ".build\RTX-Video-Frames-Portable.exe" >nul
:finish
set "CODE=%errorlevel%"
popd
exit /b %CODE%
