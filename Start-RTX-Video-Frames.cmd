@echo off
setlocal
pushd "%~dp0" || exit /b 1

if not exist "RTX-Video-Frames.exe" (
    echo RTX-Video-Frames.exe was not found. Extract the Windows ZIP first.
    goto fail
)
if exist "nvidia-runtime\NVVideoEffects.dll" if exist "nvidia-runtime\NVCVImage.dll" if exist "nvidia-runtime\cudart64_12.dll" if exist "nvidia-runtime\nvVFXVideoFrameGeneration.dll" goto launch

echo First run: download the NVIDIA Maxine runtime from NVIDIA ^(about 416 MiB^).
echo Read the NVIDIA dependency information in README.md and THIRD_PARTY.md first.
choice /C YN /N /M "Download and set up the runtime now? [Y/N] "
if errorlevel 2 goto cancel
if errorlevel 1 goto download
goto fail

:download
set "STAGE=%CD%\.setup"
set "RTX_WHEEL=%STAGE%\nvidia_vfx-0.2.0.0-cp312-abi3-win_amd64.whl"
if not exist "%STAGE%\" mkdir "%STAGE%"
if not exist "%STAGE%\" goto fail
if exist "%RTX_WHEEL%" call :verify
if exist "%RTX_WHEEL%" if not errorlevel 1 goto extract
if exist "%RTX_WHEEL%" for %%I in ("%RTX_WHEEL%") do if %%~zI GEQ 435807359 goto invalid_hash
"%SystemRoot%\System32\curl.exe" --fail --location --proto "=https" --proto-redir "=https" --retry 2 --continue-at - --output "%RTX_WHEEL%" "https://pypi.nvidia.com/nvidia-vfx/nvidia_vfx-0.2.0.0-cp312-abi3-win_amd64.whl"
if errorlevel 1 goto fail
call :verify
if errorlevel 1 goto invalid_hash

:extract
"%SystemRoot%\System32\tar.exe" -xf "%RTX_WHEEL%" -C "%STAGE%" nvvfx/libs nvidia_vfx-0.2.0.0.dist-info/licenses
if errorlevel 1 goto fail
if exist "nvidia-runtime\" (
    xcopy "%STAGE%\nvvfx\libs\*" "nvidia-runtime\" /E /I /Y /Q >nul
    if errorlevel 1 goto fail
) else (
    move "%STAGE%\nvvfx\libs" "%CD%\nvidia-runtime" >nul
    if errorlevel 1 goto fail
)
xcopy "%STAGE%\nvidia_vfx-0.2.0.0.dist-info\licenses\*" "nvidia-runtime\licenses\" /E /I /Y /Q >nul
if errorlevel 1 goto fail
if not exist "nvidia-runtime\nvVFXVideoFrameGeneration.dll" goto fail
del /q "%RTX_WHEEL%"

:launch
start "" "%CD%\RTX-Video-Frames.exe"
if errorlevel 1 goto fail
:cancel
popd
exit /b 0

:verify
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -Command "try { $stream = [IO.File]::OpenRead($env:RTX_WHEEL); $sha = [Security.Cryptography.SHA256]::Create(); try { $hash = [BitConverter]::ToString($sha.ComputeHash($stream)).Replace('-', ''); if ($hash -ne 'cebaa12411f7e22b39293205c5c4d07b8073d14ca1e0e7727ee4375207a36445') { exit 1 } } finally { $sha.Dispose(); $stream.Dispose() }; exit 0 } catch { [Console]::Error.WriteLine($_.Exception.Message); exit 1 }"
exit /b %errorlevel%

:invalid_hash
echo SHA-256 verification failed. Delete the wheel in .setup and try again.
goto fail

:fail
echo Setup failed. Keep the console error above and see README.md.
pause
popd
exit /b 1
