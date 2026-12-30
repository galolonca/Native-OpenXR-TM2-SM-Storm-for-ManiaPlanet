$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$tmvsRoot = Join-Path $root 'third_party\tmvs'
$mpSrc    = Join-Path $tmvsRoot 'maniaplanet\src'
$mpShd    = Join-Path $tmvsRoot 'maniaplanet\shaders'
$comSrc   = Join-Path $tmvsRoot 'src'
$stubsDir = Join-Path $tmvsRoot 'vr_stubs'
$soundsDir = Join-Path $tmvsRoot 'sounds'
$minimp3Dir = Join-Path $root 'third_party\minimp3'
$stbDir   = Join-Path $root 'third_party\stb'

$genDir   = Join-Path $root 'obj\tmvs_gen'
$shdOut   = Join-Path $genDir 'shaders'
$objDir   = Join-Path $root 'obj\tmvs'
$resOut   = Join-Path $root 'obj\tmvs_sounds.res'
$libOut   = Join-Path $root 'obj\tmvs_core.lib'

New-Item -ItemType Directory -Force -Path $shdOut, $objDir | Out-Null

# Locate Windows 10 SDK x64 fxc.exe and rc.exe (prefer newest installed)
$sdkBins = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin' -Directory -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -match '^10\.' } |
    Sort-Object Name -Descending |
    ForEach-Object { Join-Path $_.FullName 'x64' }

$fxc = $sdkBins | ForEach-Object { Join-Path $_ 'fxc.exe' } | Where-Object { Test-Path $_ } | Select-Object -First 1
$dxc = $sdkBins | ForEach-Object { Join-Path $_ 'dxc.exe' } | Where-Object { Test-Path $_ } | Select-Object -First 1
$rc  = $sdkBins | ForEach-Object { Join-Path $_ 'rc.exe' }  | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $fxc) { throw "fxc.exe (x64) not found in Windows 10 SDK!" }
if (-not $dxc) { throw "dxc.exe (x64) not found in Windows 10 SDK!" }
if (-not $rc)  { throw "rc.exe (x64) not found in Windows 10 SDK!" }

Write-Output "[TMVS] Using fxc: $fxc"
Write-Output "[TMVS] Using dxc: $dxc"
Write-Output "[TMVS] Using rc:  $rc"

# 1. Incremental HLSL shader compilation -> obj\tmvs_gen\shaders\<entry>.h
$hlsliFiles = @(Get-ChildItem $mpShd -Filter '*.hlsli')
$smaaShared = Join-Path $tmvsRoot 'shaders\SMAA.hlsl'
$maxIncludeTime = ($hlsliFiles | Measure-Object -Property LastWriteTimeUtc -Maximum).Maximum
if (Test-Path $smaaShared) {
    $t = (Get-Item $smaaShared).LastWriteTimeUtc
    if (-not $maxIncludeTime -or $t -gt $maxIncludeTime) { $maxIncludeTime = $t }
}

$hlslFiles = Get-ChildItem $mpShd -Filter '*.hlsl' | Sort-Object Name
$compiledShaders = 0
$skippedShaders = 0
foreach ($hlsl in $hlslFiles) {
    $srcTime = $hlsl.LastWriteTimeUtc
    if ($maxIncludeTime -and $maxIncludeTime -gt $srcTime) { $srcTime = $maxIncludeTime }
    $entryLines = Select-String -Path $hlsl.FullName -Pattern '^// entries:'
    foreach ($line in $entryLines) {
        $items = ($line.Line -replace '^// entries:\s*', '').Trim() -split '\s+'
        foreach ($item in $items) {
            if (-not $item) { continue }
            $parts = $item -split ':'
            if ($parts.Count -ne 2) { throw "Invalid entry spec '$item' in $($hlsl.Name)" }
            $entry = $parts[0]
            $profile = $parts[1]
            $outHdr = Join-Path $shdOut "$entry.h"
            if ((Test-Path $outHdr) -and ((Get-Item $outHdr).LastWriteTimeUtc -ge $srcTime)) {
                $skippedShaders++
                continue
            }
            Write-Output "[TMVS] fxc $entry ($profile) from $($hlsl.Name)"
            & $fxc /nologo /O3 /T $profile /E $entry /Vn "g_$entry" /Fh $outHdr $hlsl.FullName
            if ($LASTEXITCODE -ne 0) { throw "fxc failed for $entry in $($hlsl.Name)" }
            $compiledShaders++
        }
    }
}
Write-Output "[TMVS] Shaders: compiled=$compiledShaders, up-to-date=$skippedShaders"

# 1b. Extra SMAA quality preset shaders (Medium / High; Ultra uses default headers above)
$smaaHlsl = Join-Path $mpShd 'smaa.hlsl'
$smaaSrcTime = (Get-Item $smaaHlsl).LastWriteTimeUtc
if (Test-Path $smaaShared) {
    $t = (Get-Item $smaaShared).LastWriteTimeUtc
    if ($t -gt $smaaSrcTime) { $smaaSrcTime = $t }
}
$smaaVariants = @(
    @{ Entry = 'PS_SmaaEdges';   Out = 'PS_SmaaEdges_Med.h';    Sym = 'g_PS_SmaaEdges_Med';    Def = 'SMAA_PRESET_MEDIUM' },
    @{ Entry = 'PS_SmaaWeights'; Out = 'PS_SmaaWeights_Med.h';  Sym = 'g_PS_SmaaWeights_Med';  Def = 'SMAA_PRESET_MEDIUM' },
    @{ Entry = 'PS_SmaaEdges';   Out = 'PS_SmaaEdges_High.h';   Sym = 'g_PS_SmaaEdges_High';   Def = 'SMAA_PRESET_HIGH' },
    @{ Entry = 'PS_SmaaWeights'; Out = 'PS_SmaaWeights_High.h'; Sym = 'g_PS_SmaaWeights_High'; Def = 'SMAA_PRESET_HIGH' }
)
foreach ($v in $smaaVariants) {
    $outHdr = Join-Path $shdOut $v.Out
    if ((Test-Path $outHdr) -and ((Get-Item $outHdr).LastWriteTimeUtc -ge $smaaSrcTime)) {
        $skippedShaders++
        continue
    }
    Write-Output "[TMVS] fxc $($v.Sym) (ps_4_0, $($v.Def)) from smaa.hlsl"
    & $fxc /nologo /O3 /D "$($v.Def)" /T ps_4_0 /E $v.Entry /Vn $v.Sym /Fh $outHdr $smaaHlsl
    if ($LASTEXITCODE -ne 0) { throw "fxc failed for $($v.Sym) in smaa.hlsl" }
    $compiledShaders++
}

# 1c. Experimental [EXP] 3D Voxel GI / Reflections + shared Denoiser & Composite (SM 5.0 via fxc.exe)
$rtxShdDir = Join-Path $root 'src\shaders'
$rtxIncFiles = @(Get-ChildItem $rtxShdDir -Filter '*.hlsli' -ErrorAction SilentlyContinue)
$rtxIncTime = ($rtxIncFiles | Measure-Object -Property LastWriteTimeUtc -Maximum).Maximum

$rtxVoxelHlsl = Join-Path $rtxShdDir 'rtx_voxel.hlsl'
if (Test-Path $rtxVoxelHlsl) {
    $voxTime = (Get-Item $rtxVoxelHlsl).LastWriteTimeUtc
    if ($rtxIncTime -and $rtxIncTime -gt $voxTime) { $voxTime = $rtxIncTime }
    $voxEntries = @(
        @{ Entry = 'VS_RtxFull';            Profile = 'vs_5_0' },
        @{ Entry = 'PS_SampleAvgColor';     Profile = 'ps_5_0' },
        @{ Entry = 'PS_BlitAtlasTile';      Profile = 'ps_5_0' },
        @{ Entry = 'CS_RtxDownsampleLit';   Profile = 'cs_5_0' },
        @{ Entry = 'CS_VoxelScrollDecay';   Profile = 'cs_5_0' },
        @{ Entry = 'CS_VoxelInjectWorld3D'; Profile = 'cs_5_0' },
        @{ Entry = 'CS_VoxelInject';        Profile = 'cs_5_0' },
        @{ Entry = 'CS_VoxelMipDown';       Profile = 'cs_5_0' },
        @{ Entry = 'CS_VoxelConeTrace';     Profile = 'cs_5_0' },
        @{ Entry = 'CS_RtxDenoise';         Profile = 'cs_5_0' },
        @{ Entry = 'CS_RtxAtrous';          Profile = 'cs_5_0' },
        @{ Entry = 'CS_RtxPrepRefl';        Profile = 'cs_5_0' },
        @{ Entry = 'CS_VoxelTraceRefl';     Profile = 'cs_5_0' },
        @{ Entry = 'CS_RtxDenoiseRefl';     Profile = 'cs_5_0' },
        @{ Entry = 'CS_RtxAtrousRefl';      Profile = 'cs_5_0' },
        @{ Entry = 'PS_RtxComposite';       Profile = 'ps_5_0' }
    )
    foreach ($ve in $voxEntries) {
        $outHdr = Join-Path $shdOut "$($ve.Entry).h"
        if ((Test-Path $outHdr) -and ((Get-Item $outHdr).LastWriteTimeUtc -ge $voxTime)) {
            $skippedShaders++
            continue
        }
        Write-Output "[RTX] fxc $($ve.Entry) ($($ve.Profile)) from rtx_voxel.hlsl"
        & $fxc /nologo /O3 /I $rtxShdDir /T $ve.Profile /E $ve.Entry /Vn "g_$($ve.Entry)" /Fh $outHdr $rtxVoxelHlsl
        if ($LASTEXITCODE -ne 0) { throw "fxc failed for $($ve.Entry) in rtx_voxel.hlsl" }
        $compiledShaders++
    }
}

# 1d. Experimental [EXP] Hardware DXR Tier 1.1 Inline RayQuery (SM 6.5 via dxc.exe)
$rtxDxrHlsl = Join-Path $rtxShdDir 'rtx_dxr.hlsl'
if (Test-Path $rtxDxrHlsl) {
    $dxrTime = (Get-Item $rtxDxrHlsl).LastWriteTimeUtc
    if ($rtxIncTime -and $rtxIncTime -gt $dxrTime) { $dxrTime = $rtxIncTime }
    $dxrEntries = @('CS_DxrExtractLights', 'CS_DxrBuildMesh', 'CS_DxrScrollCache', 'CS_DxrInjectCache', 'CS_DxrTrace', 'CS_DxrClassifyReflTiles', 'CS_DxrTraceRefl')
    foreach ($de in $dxrEntries) {
        $outHdr = Join-Path $shdOut "$de.h"
        if ((Test-Path $outHdr) -and ((Get-Item $outHdr).LastWriteTimeUtc -ge $dxrTime)) {
            $skippedShaders++
            continue
        }
        Write-Output "[RTX] dxc $de (cs_6_5) from rtx_dxr.hlsl"
        & $dxc -nologo -O3 -I $rtxShdDir -T cs_6_5 -E $de -Vn "g_$de" -Fh $outHdr $rtxDxrHlsl
        if ($LASTEXITCODE -ne 0) { throw "dxc failed for $de in rtx_dxr.hlsl" }
        $compiledShaders++
    }
}

# 2. Incremental weather sound resource compilation -> obj\tmvs_sounds.res
$soundsRc = Join-Path $soundsDir 'sounds.rc'
$mp3Files = @(Get-ChildItem $soundsDir -Filter '*.mp3')
$maxSoundTime = (Get-Item $soundsRc).LastWriteTimeUtc
foreach ($m in $mp3Files) {
    if ($m.LastWriteTimeUtc -gt $maxSoundTime) { $maxSoundTime = $m.LastWriteTimeUtc }
}
if (-not (Test-Path $resOut) -or ((Get-Item $resOut).LastWriteTimeUtc -lt $maxSoundTime)) {
    Write-Output "[TMVS] rc sounds.rc -> obj\tmvs_sounds.res"
    & $rc /nologo /I $soundsDir /fo $resOut $soundsRc
    if ($LASTEXITCODE -ne 0) { throw "rc.exe failed for sounds.rc" }
} else {
    Write-Output "[TMVS] sounds.rc up-to-date"
}

# 3. Incremental C++ compilation -> obj\tmvs\*.obj (NEVER pass /Isrc to avoid log.h collision!)
$mpCppNames = @(
    'autoquality11.cpp',
    'effects.cpp',
    'effects_cinema.cpp',
    'effects_headlights.cpp',
    'effects_sky.cpp',
    'effects_trail.cpp',
    'effects_water.cpp',
    'effects_weather.cpp',
    'engine_frame.cpp',
    'engine_lights.cpp',
    'engine_tweaks.cpp',
    'game.cpp',
    'log.cpp',
    'maplook.cpp',
    'options.cpp',
    'renderer.cpp',
    'shaderdb.cpp',
    'smaa11.cpp',
    'softshadow.cpp',
    'water11.cpp',
    'watercalm11.cpp'
)
$comCppNames = @(
    'audio.cpp',
    'config.cpp',
    'image.cpp',
    'inifile.cpp',
    'keys.cpp',
    'lut.cpp',
    'noise.cpp',
    'waterfx.cpp',
    'weather.cpp'
)

$sources = @()
foreach ($n in $mpCppNames) {
    $sources += [PSCustomObject]@{ Prefix = 'mp'; Path = (Join-Path $mpSrc $n); Name = $n }
}
foreach ($n in $comCppNames) {
    $sources += [PSCustomObject]@{ Prefix = 'cm'; Path = (Join-Path $comSrc $n); Name = $n }
}

$maxHdrTime = (Get-ChildItem $mpSrc, $comSrc, $stubsDir -Include '*.h','*.inc' -Recurse | Measure-Object -Property LastWriteTimeUtc -Maximum).Maximum
$maxGenHdrTime = (Get-ChildItem $shdOut -Filter '*.h' | Measure-Object -Property LastWriteTimeUtc -Maximum).Maximum
if ($maxGenHdrTime -and (-not $maxHdrTime -or $maxGenHdrTime -gt $maxHdrTime)) {
    $maxHdrTime = $maxGenHdrTime
}

$clFlags = @(
    '/nologo', '/c', '/O2', '/MT', '/EHsc', '/std:c++17', '/utf-8', '/W0',
    '/DWIN32_LEAN_AND_MEAN', '/DNOMINMAX', '/D_CRT_SECURE_NO_WARNINGS',
    '/DTMVS_MANIAPLANET', '/DTMVS_MP_VERSION=\"2.2.0-vr\"',
    "/I$mpSrc", "/I$comSrc", "/I$stubsDir", "/I$genDir", "/I$minimp3Dir", "/I$stbDir"
)

$objFiles = @()
$rebuiltObjs = 0
$toBuild = @()
foreach ($s in $sources) {
    $objName = "$($s.Prefix)_$([IO.Path]::GetFileNameWithoutExtension($s.Name)).obj"
    $objPath = Join-Path $objDir $objName
    $objFiles += $objPath
    $depTime = (Get-Item $s.Path).LastWriteTimeUtc
    if ($maxHdrTime -and $maxHdrTime -gt $depTime) { $depTime = $maxHdrTime }
    if (-not (Test-Path $objPath) -or ((Get-Item $objPath).LastWriteTimeUtc -lt $depTime)) {
        $toBuild += [PSCustomObject]@{ Source = $s.Path; Obj = $objPath; Label = $objName }
    }
}

foreach ($item in $toBuild) {
    Write-Output "[TMVS] cl $($item.Label)"
    & cl.exe @clFlags "/Fo$($item.Obj)" $item.Source
    if ($LASTEXITCODE -ne 0) { throw "cl.exe failed for $($item.Source)" }
    $rebuiltObjs++
}

Write-Output "[TMVS] Objects: compiled=$rebuiltObjs, up-to-date=$($objFiles.Count - $rebuiltObjs)"

# 4. Archive obj\tmvs_core.lib
if ($rebuiltObjs -gt 0 -or -not (Test-Path $libOut)) {
    Write-Output "[TMVS] lib -> obj\tmvs_core.lib"
    & lib.exe /nologo "/OUT:$libOut" @objFiles
    if ($LASTEXITCODE -ne 0) { throw "lib.exe failed for tmvs_core.lib" }
} else {
    Write-Output "[TMVS] tmvs_core.lib up-to-date"
}

Write-Output "[TMVS] Core build complete! lib=$([math]::Round((Get-Item $libOut).Length/1MB, 2)) MB, res=$([math]::Round((Get-Item $resOut).Length/1MB, 2)) MB"
