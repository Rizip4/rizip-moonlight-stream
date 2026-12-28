@echo off
REM ============================================================================
REM Option A: Bundle all dependencies for self-contained distribution
REM ============================================================================
REM This script copies all required DLLs to a dist/ folder for easy deployment.
REM The resulting folder can be copied to any OBS installation and will work
REM regardless of the OBS version's FFmpeg/codec versions.
REM ============================================================================

setlocal enabledelayedexpansion

set PROJECT_DIR=%~dp0
set BUILD_DIR=%PROJECT_DIR%build_x64\RelWithDebInfo
set DEPS_BIN=%PROJECT_DIR%.deps\obs-deps-2025-07-11-x64\bin
set DIST_DIR=%PROJECT_DIR%dist

echo ============================================================================
echo Option A: Creating self-contained bundle
echo ============================================================================

REM Create dist directory
if not exist "%DIST_DIR%" mkdir "%DIST_DIR%"
if not exist "%DIST_DIR%\data\locale" mkdir "%DIST_DIR%\data\locale"

echo.
echo [1/6] Copying plugin DLL...
if exist "%BUILD_DIR%\RizipMoonlightStream.dll" (
    copy "%BUILD_DIR%\RizipMoonlightStream.dll" "%DIST_DIR%\" >nul
    echo   OK: RizipMoonlightStream.dll
) else (
    echo   ERROR: Plugin DLL not found. Build first!
    goto :error
)

echo.
echo [2/6] Copying OpenSSL DLLs...
set VCPKG_BIN=%PROJECT_DIR%..\obs-moonlight-source\build_x64\vcpkg_installed\x64-windows\bin
for %%f in (libcrypto-3-x64.dll libssl-3-x64.dll) do (
    if exist "%BUILD_DIR%\%%f" (
        copy "%BUILD_DIR%\%%f" "%DIST_DIR%\" >nul
        echo   OK: %%f
    ) else if exist "%VCPKG_BIN%\%%f" (
        copy "%VCPKG_BIN%\%%f" "%DIST_DIR%\" >nul
        echo   OK: %%f (from vcpkg)
    ) else if exist "%DEPS_BIN%\%%f" (
        copy "%DEPS_BIN%\%%f" "%DIST_DIR%\" >nul
        echo   OK: %%f (from deps)
    ) else (
        echo   WARNING: %%f not found
    )
)

echo.
echo [3/6] Copying FFmpeg DLLs...
for %%f in (avcodec-61.dll avformat-61.dll avutil-59.dll swresample-5.dll swscale-8.dll) do (
    if exist "%DEPS_BIN%\%%f" (
        copy "%DEPS_BIN%\%%f" "%DIST_DIR%\" >nul
        echo   OK: %%f
    ) else (
        echo   WARNING: %%f not found
    )
)

echo.
echo [4/6] Copying codec DLLs...
for %%f in (libx264-164.dll) do (
    if exist "%DEPS_BIN%\%%f" (
        copy "%DEPS_BIN%\%%f" "%DIST_DIR%\" >nul
        echo   OK: %%f
    ) else (
        echo   WARNING: %%f not found
    )
)

echo.
echo [5/6] Copying other dependencies...
for %%f in (libcurl.dll libexpat.dll z.dll) do (
    if exist "%BUILD_DIR%\%%f" (
        copy "%BUILD_DIR%\%%f" "%DIST_DIR%\" >nul
        echo   OK: %%f
    ) else if exist "%DEPS_BIN%\%%f" (
        copy "%DEPS_BIN%\%%f" "%DIST_DIR%\" >nul
        echo   OK: %%f (from deps)
    ) else (
        echo   WARNING: %%f not found
    )
)

echo.
echo [6/6] Copying locale files...
if exist "%PROJECT_DIR%data\locale\en-US.ini" (
    copy "%PROJECT_DIR%data\locale\en-US.ini" "%DIST_DIR%\data\locale\" >nul
    echo   OK: en-US.ini
) else (
    echo   WARNING: locale file not found
)

echo.
echo ============================================================================
echo Bundle created successfully!
echo ============================================================================
echo.
echo Output directory: %DIST_DIR%
echo.

REM List all files in dist
echo Files in bundle:
dir "%DIST_DIR%" /B
echo.
echo Total size:
powershell -Command "(Get-ChildItem '%DIST_DIR%' -Recurse | Measure-Object -Property Length -Sum).Sum / 1MB" 2>nul
echo MB

echo.
echo ============================================================================
echo Deployment instructions:
echo ============================================================================
echo 1. Copy all files from: %DIST_DIR%
echo 2. To: C:\Program Files\obs-studio\obs-plugins\64bit\
echo 3. Copy data\ subfolder to: C:\Program Files\obs-studio\data\obs-plugins\RizipMoonlightStream\
echo 4. Restart OBS
echo.
echo Or run the deploy script: deploy_bundled.bat
echo ============================================================================

pause
exit /b 0

:error
echo.
echo Build failed! Please build the plugin first.
pause
exit /b 1
