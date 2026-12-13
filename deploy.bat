@echo off
setlocal

for %%G in (
    "C:\Program Files (x86)\Steam\steamapps\common\ManiaPlanet_TMCanyon"
    "C:\Program Files (x86)\Steam\steamapps\common\ManiaPlanet_TMLagoon"
    "C:\Program Files (x86)\Steam\steamapps\common\ManiaPlanet_TMStadium"
    "C:\Program Files (x86)\Steam\steamapps\common\ManiaPlanet_TMValley"
    "C:\Program Files (x86)\Steam\steamapps\common\ManiaPlanet_SMStorm"
) do (
    if exist %%~G (
        echo Deploying native d3d11.dll to %%~G
        copy /Y "bin\d3d11.dll" "%%~G\d3d11.dll"
        if errorlevel 1 (
            echo ERROR: Failed to copy d3d11.dll to %%~G
            exit /b 1
        )
        if exist "%%~G\dxgi.dll" (
            echo Removing conflicting dxgi.dll from %%~G
            del /f /q "%%~G\dxgi.dll"
        )
        if exist "%%~G\openvr_api.dll" (
            echo Removing obsolete openvr_api.dll from %%~G
            del /f /q "%%~G\openvr_api.dll"
        )
    )
)

if exist "%USERPROFILE%\Documents\Maniaplanet\vr_mod.log" (
    del /f /q "%USERPROFILE%\Documents\Maniaplanet\vr_mod.log"
)

echo Native VR deploy completed successfully!
