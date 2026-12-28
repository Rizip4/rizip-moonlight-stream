@echo off
REM ============================================================================
REM Deploy bundled plugin to OBS
REM ============================================================================
REM This script deploys the self-contained bundled plugin to OBS.
REM Run bundle_deps.bat first to create the dist/ folder.
REM ============================================================================

setlocal

set PROJECT_DIR=%~dp0
set DIST_DIR=%PROJECT_DIR%dist
set OBS_PLUGIN_DIR=C:\Program Files\obs-studio\obs-plugins\64bit
set OBS_DATA_DIR=C:\Program Files\obs-studio\data\obs-plugins\RizipMoonlightStream

echo ============================================================================
echo Deploying bundled obs-moonlight-source to OBS
echo ============================================================================

REM Check if dist folder exists
if not exist "%DIST_DIR%" (
    echo ERROR: dist folder not found. Run bundle_deps.bat first!
    pause
    exit /b 1
)

echo.
echo This will copy files to: %OBS_PLUGIN_DIR%
echo Press Ctrl+C to cancel, or any key to continue...
pause >nul

echo.
echo [1/3] Copying plugin and DLLs...
powershell -Command "Copy-Item '%DIST_DIR%\*' '%OBS_PLUGIN_DIR%\' -Force -Verbose"

echo.
echo [2/3] Copying data files...
if not exist "%OBS_DATA_DIR%" mkdir "%OBS_DATA_DIR%"
powershell -Command "Copy-Item '%DIST_DIR%\data\*' '%OBS_DATA_DIR%\' -Recurse -Force -Verbose"

echo.
echo [3/3] Verifying installation...
if exist "%OBS_PLUGIN_DIR%\RizipMoonlightStream.dll" (
    echo OK: Plugin DLL installed
) else (
    echo ERROR: Plugin DLL not found after copy!
)

echo.
echo ============================================================================
echo Deployment complete!
echo ============================================================================
echo.
echo Restart OBS to load the updated plugin.
echo.
echo Installed files:
dir "%OBS_PLUGIN_DIR%\RizipMoonlightStream*" /B 2>nul
echo.
dir "%OBS_PLUGIN_DIR%\avcodec*" /B 2>nul
dir "%OBS_PLUGIN_DIR%\libcrypto*" /B 2>nul
echo ============================================================================

pause
