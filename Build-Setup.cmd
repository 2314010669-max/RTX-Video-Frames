@echo off
setlocal
pushd "%~dp0" || exit /b 1
if not exist ".build\RTX-Video-Frames-Portable.exe" (
    echo Build the frame-generation-only app with Build-Native.cmd first.
    popd
    exit /b 1
)
"%SystemRoot%\Microsoft.NET\Framework64\v4.0.30319\csc.exe" ^
    /nologo /optimize+ /target:winexe /platform:x64 /codepage:65001 ^
    /out:".build\RTX-Video-Frames-Setup.exe" ^
    /reference:System.Windows.Forms.dll,System.Drawing.dll,System.IO.Compression.dll ^
    /resource:".build\RTX-Video-Frames-Portable.exe",App.exe ^
    /resource:README.md,README.md /resource:THIRD_PARTY.md,THIRD_PARTY.md ^
    Setup.cs
set "RESULT=%errorlevel%"
popd
exit /b %RESULT%
