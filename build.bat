@echo off
setlocal
set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" (
    for /f "usebackq delims=" %%I in (`"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe" -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2^>nul`) do (
        if exist "%%I\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%I\VC\Auxiliary\Build\vcvars64.bat"
    )
)
if not exist "%VCVARS%" (
    echo Failed to locate vcvars64.bat!
    exit /b 1
)
call "%VCVARS%"
if %ERRORLEVEL% NEQ 0 (
    echo Failed to initialize MSVC x64 environment!
    exit /b 1
)

if not exist bin mkdir bin
if not exist obj mkdir obj

echo ==================================================
echo  Building TM-Vibrant-Shaders core + shaders + sounds
echo ==================================================
powershell -NoProfile -ExecutionPolicy Bypass -File build_tmvs.ps1
if %ERRORLEVEL% NEQ 0 (
    echo TMVS core build failed!
    exit /b 1
)

set CFLAGS=/LD /O2 /MT /EHsc /std:c++17 /utf-8 /Iinclude /Isrc/minhook /D_CRT_SECURE_NO_WARNINGS
set COMMON_SRC=src\d3d11_hook.cpp src\game_hooks.cpp src\xinput_hook.cpp src\openxr_manager.cpp src\vr_controller_renderer.cpp src\vr_cockpit_overlay.cpp src\vr_settings_ui.cpp src\minhook\buffer.c src\minhook\hook.c src\minhook\trampoline.c src\minhook\hde\hde64.c
set DLL_LIBS=dxgi.lib dxguid.lib d3dcompiler.lib advapi32.lib user32.lib gdi32.lib shell32.lib winmm.lib

echo ==================================================
echo  Assembling src\d3d11_thunks.asm
echo ==================================================
ml64 /nologo /c /Fo obj\d3d11_thunks.obj src\d3d11_thunks.asm
if %ERRORLEVEL% NEQ 0 (
    echo Assembly Failed for src\d3d11_thunks.asm!
    exit /b 1
)

set AUTOTEST_DEFINE=
if /i "%~1"=="release" (
    set AUTOTEST_DEFINE=/DTM2VR_NO_AUTOTEST
    echo  BUILD MODE: RELEASE ^(TM2VR_NO_AUTOTEST^)
) else (
    echo  BUILD MODE: DEV ^(with autotest harness^)
)

echo ==================================================
echo  Compiling src\vr_rtx_scene.cpp
echo ==================================================
cl /nologo /c /O2 /MT /EHsc /std:c++17 /utf-8 /Iinclude /Isrc /Iobj\tmvs_gen /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS src\vr_rtx_scene.cpp /Fo:obj\vr_rtx_scene.obj
if %ERRORLEVEL% NEQ 0 (
    echo Build Failed for src\vr_rtx_scene.cpp!
    exit /b 1
)

echo ==================================================
echo  Compiling src\vr_rtx.cpp
echo ==================================================
cl /nologo /c /O2 /MT /EHsc /std:c++17 /utf-8 /Iinclude /Isrc /Iobj\tmvs_gen /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS src\vr_rtx.cpp /Fo:obj\vr_rtx.obj
if %ERRORLEVEL% NEQ 0 (
    echo Build Failed for src\vr_rtx.cpp!
    exit /b 1
)

echo ==================================================
echo  Compiling src\vr_rtx_voxel.cpp
echo ==================================================
cl /nologo /c /O2 /MT /EHsc /std:c++17 /utf-8 /Iinclude /Isrc /Iobj\tmvs_gen /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS src\vr_rtx_voxel.cpp /Fo:obj\vr_rtx_voxel.obj
if %ERRORLEVEL% NEQ 0 (
    echo Build Failed for src\vr_rtx_voxel.cpp!
    exit /b 1
)

echo ==================================================
echo  Compiling src\vr_rtx_dxr.cpp
echo ==================================================
cl /nologo /c /O2 /MT /EHsc /std:c++17 /utf-8 /Iinclude /Isrc /Iobj\tmvs_gen /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS src\vr_rtx_dxr.cpp /Fo:obj\vr_rtx_dxr.obj
if %ERRORLEVEL% NEQ 0 (
    echo Build Failed for src\vr_rtx_dxr.cpp!
    exit /b 1
)

echo ==================================================
echo  Compiling src\vr_autotest.cpp
echo ==================================================
cl /nologo /c /O2 /MT /EHsc /std:c++17 /utf-8 /Iinclude /Isrc /Isrc\minhook /Ithird_party\tmvs\src /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS %AUTOTEST_DEFINE% src\vr_autotest.cpp /Fo:obj\vr_autotest.obj
if %ERRORLEVEL% NEQ 0 (
    echo Build Failed for src\vr_autotest.cpp!
    exit /b 1
)

echo ==================================================
echo  Compiling src\tmvs_bridge.cpp
echo ==================================================
cl /nologo /c /O2 /MT /EHsc /std:c++17 /utf-8 /Iinclude /Isrc /Ithird_party\tmvs\maniaplanet\src /Ithird_party\tmvs\src /Ithird_party\tmvs\vr_stubs /Iobj\tmvs_gen /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /DTMVS_MANIAPLANET /DTMVS_MP_VERSION=\"2.2.0-vr\" src\tmvs_bridge.cpp /Fo:obj\tmvs_bridge.obj
if %ERRORLEVEL% NEQ 0 (
    echo Build Failed for src\tmvs_bridge.cpp!
    exit /b 1
)

echo ==================================================
echo  Compiling bin\d3d11.dll (OpenXR VR + TMVS single-file)
echo ==================================================
cl %CFLAGS% src\d3d11_proxy.cpp %COMMON_SRC% /Fo:obj\ /Fe:bin\d3d11.dll /link obj\d3d11_thunks.obj obj\vr_rtx_scene.obj obj\vr_rtx.obj obj\vr_rtx_voxel.obj obj\vr_rtx_dxr.obj obj\vr_autotest.obj obj\tmvs_bridge.obj obj\tmvs_core.lib obj\tmvs_sounds.res %DLL_LIBS% /DEF:src\d3d11.def
if %ERRORLEVEL% NEQ 0 (
    echo Build Failed for d3d11.dll!
    exit /b 1
)

echo ==================================================
echo  Compiling bin\test_openxr.exe
echo ==================================================
cl /O2 /MT /EHsc /std:c++17 /Iinclude /D_CRT_SECURE_NO_WARNINGS test_openxr.cpp /Fo:obj\ /Fe:bin\test_openxr.exe /link d3d11.lib advapi32.lib user32.lib
if %ERRORLEVEL% NEQ 0 (
    echo Build Failed for test_openxr.exe!
    exit /b 1
)

echo ==================================================
echo  SUCCESS: bin\d3d11.dll and bin\test_openxr.exe built!
echo ==================================================
