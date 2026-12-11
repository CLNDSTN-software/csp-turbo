param(
    [switch]$Clean,
    [switch]$SkipTests,
    [switch]$SkipShim,
    [switch]$OptTests
)

$ErrorActionPreference = 'Stop'
$swTotal = [System.Diagnostics.Stopwatch]::StartNew()

$root     = $PSScriptRoot
$repoRoot = Split-Path (Split-Path $root -Parent) -Parent
$build    = Join-Path $root 'build'
$bindir   = Join-Path $repoRoot 'bin'
$vsCandidates = @(
    'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat',
    'C:\Program Files\Microsoft Visual Studio\18\Professional\VC\Auxiliary\Build\vcvars64.bat',
    'C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat',
    'C:\Program Files\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat',
    'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat',
    'C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat',
    'C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat',
    'C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
)
$vcvars = $vsCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $vcvars) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $inst = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($inst) {
            $cand = Join-Path $inst 'VC\Auxiliary\Build\vcvars64.bat'
            if (Test-Path $cand) { $vcvars = $cand }
        }
    }
}
if (-not $vcvars) { throw "Could not locate Visual Studio vcvars64.bat (install MSVC x64 C++ Build Tools)." }
$envCache = Join-Path $build 'vcvars64_env.cache'

if (-not (Test-Path $build))  { New-Item -ItemType Directory -Path $build  -Force | Out-Null }
if (-not (Test-Path $bindir)) { New-Item -ItemType Directory -Path $bindir -Force | Out-Null }

# 1. Load cached MSVC x64 environment (saves ~3-4s of vcvars64.bat startup on every build!)
$needEnv = $Clean -or -not (Test-Path $envCache) -or ((Get-Item $vcvars).LastWriteTimeUtc -gt (Get-Item $envCache).LastWriteTimeUtc)
if ($needEnv) {
    $envLines = cmd.exe /c "`"$vcvars`" >nul 2>&1 && set"
    if ($LASTEXITCODE -ne 0) { throw "vcvars64.bat failed ($LASTEXITCODE)" }
    Set-Content -Path $envCache -Value $envLines -Encoding UTF8
}
foreach ($line in (Get-Content -Path $envCache -Encoding UTF8)) {
    $eq = $line.IndexOf('=')
    if ($eq -gt 0) {
        $k = $line.Substring(0, $eq)
        $v = $line.Substring($eq + 1)
        if ($k -in @('PATH','Path','INCLUDE','LIB','LIBPATH','WindowsSdkDir','VCToolsInstallDir','VCINSTALLDIR')) {
            [Environment]::SetEnvironmentVariable($k, $v, 'Process')
        }
    }
}

$sfInc = "$root\third_party\smart_fill\include"
$sfSrc = "$root\third_party\smart_fill\src"
$sfLib = "$build\smart_fill.lib"

$pchHdr  = "$root\src\pch.hpp"
$pchSrc  = "$root\src\pch.cpp"
$pchO2   = "$build\pch_o2.pch"
$pchO2Obj = "$build\pch_o2.obj"
$pchTestFlag = if ($OptTests) { '/O2' } else { '/Od' }
$pchTestTag  = if ($OptTests) { 'o2' } else { 'od' }
$pchTest     = "$build\pch_$pchTestTag.pch"
$pchTestObj  = "$build\pch_$pchTestTag.obj"

# Compute newest header timestamp per dependency tier so unchanged .objs are skipped cleanly
$coreHdrTime = (Get-ChildItem "$root\include\*.hpp" -ErrorAction SilentlyContinue | Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1).LastWriteTimeUtc
$allHdrTime  = (Get-ChildItem "$root\include\*.hpp", "$root\src\*.hpp" -ErrorAction SilentlyContinue | Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1).LastWriteTimeUtc
$hookHdrTime = (Get-Item "$root\src\hook_x64.hpp").LastWriteTimeUtc
$pchHdrTime  = (Get-Item $pchHdr).LastWriteTimeUtc

function Test-NeedBuild([string]$outPath, [string[]]$srcPaths, [datetime]$hdrTime) {
    if ($Clean -or -not (Test-Path $outPath)) { return $true }
    $outTime = (Get-Item $outPath).LastWriteTimeUtc
    if ($hdrTime -gt $outTime) { return $true }
    foreach ($s in $srcPaths) {
        if ((Test-Path $s) -and ((Get-Item $s).LastWriteTimeUtc -gt $outTime)) { return $true }
    }
    return $false
}

function Start-ClJob([string]$label, [string[]]$clArgs) {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = 'cl.exe'
    $psi.Arguments = ($clArgs -join ' ')
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError  = $true
    $psi.CreateNoWindow = $true
    $p = New-Object System.Diagnostics.Process
    $p.StartInfo = $psi
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    [void]$p.Start()
    try { $p.PriorityClass = [System.Diagnostics.ProcessPriorityClass]::BelowNormal } catch {}
    $outTask = $p.StandardOutput.ReadToEndAsync()
    $errTask = $p.StandardError.ReadToEndAsync()
    return [pscustomobject]@{ Label = $label; Proc = $p; Out = $outTask; Err = $errTask; Sw = $sw }
}

function Wait-ClJobs([array]$jobs) {
    $failed = $false
    foreach ($j in $jobs) {
        $j.Proc.WaitForExit()
        $j.Sw.Stop()
        $stdout = $j.Out.GetAwaiter().GetResult()
        $stderr = $j.Err.GetAwaiter().GetResult()
        $trueSec = try { [math]::Round(($j.Proc.ExitTime - $j.Proc.StartTime).TotalSeconds, 1) } catch { [math]::Round($j.Sw.Elapsed.TotalSeconds, 1) }
        Write-Host ("  [{0}] done in {1}s (rc={2})" -f $j.Label, $trueSec, $j.Proc.ExitCode)
        if ($stdout.Trim()) { Write-Host $stdout.TrimEnd() }
        if ($stderr.Trim()) { Write-Host $stderr.TrimEnd() }
        if ($j.Proc.ExitCode -ne 0) { $failed = $true }
    }
    if ($failed) { throw "One or more cl.exe compile jobs failed." }
}

# 2. Build static smart_fill.lib if missing or any source/header changed
$sfSrcNewest = (Get-ChildItem "$sfSrc\*.cpp","$sfSrc\*.hpp","$sfInc\sf\*\*.hpp" -ErrorAction SilentlyContinue | Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1).LastWriteTimeUtc
$needSfLib = $Clean -or -not (Test-Path $sfLib) -or ($sfSrcNewest -and ((Get-Item $sfLib).LastWriteTimeUtc -lt $sfSrcNewest))
if ($needSfLib) {
    Write-Host "=== Building smart_fill.lib ==="
    $sfObjDir = "$build\sf"
    if (-not (Test-Path $sfObjDir)) { New-Item -ItemType Directory -Path $sfObjDir -Force | Out-Null }
    & cl /nologo /utf-8 /std:c++20 /O2 /arch:AVX2 /EHsc /W3 /MP "/I$sfInc" "/I$sfSrc" /c "$sfSrc\*.cpp" "/Fo$sfObjDir\"
    if ($LASTEXITCODE -ne 0) { throw "smart_fill compile failed" }
    & lib /nologo "/OUT:$sfLib" "$sfObjDir\*.obj"
    if ($LASTEXITCODE -ne 0) { throw "smart_fill lib failed" }
}

# 3. Build precompiled headers (Win32/DXGI/D3D11/D2D/C++20 STL) ONLY when pch.hpp changes
$pchJobs = @()
$rebuiltPchO2   = $false
$rebuiltPchTest = $false

if ((Test-NeedBuild $pchO2 @($pchSrc) $pchHdrTime) -or -not (Test-Path $pchO2Obj)) {
    $rebuiltPchO2 = $true
    $pchJobs += Start-ClJob 'pch_o2' @(
        '/nologo','/utf-8','/std:c++20','/O2','/arch:AVX2','/cgthreads8','/EHsc','/W3','/DNOMINMAX',
        "`"/I$root\include`"","`"/I$root\src`"",
        '/Yc"pch.hpp"',"`"/Fp$pchO2`"",'/c',"`"$pchSrc`"","`"/Fo$pchO2Obj`""
    )
}
if (-not $SkipTests -and (-not $OptTests) -and ((Test-NeedBuild $pchTest @($pchSrc) $pchHdrTime) -or -not (Test-Path $pchTestObj))) {
    $rebuiltPchTest = $true
    $pchJobs += Start-ClJob "pch_$pchTestTag" @(
        '/nologo','/utf-8','/std:c++20',$pchTestFlag,'/arch:AVX2','/EHsc','/W3','/DNOMINMAX',
        "`"/I$root\include`"","`"/I$root\src`"",
        '/Yc"pch.hpp"',"`"/Fp$pchTest`"",'/c',"`"$pchSrc`"","`"/Fo$pchTestObj`""
    )
}
if ($pchJobs.Count -gt 0) {
    Write-Host ("=== Building {0} precompiled header(s) in parallel ===" -f $pchJobs.Count)
    Wait-ClJobs $pchJobs
}

# 4. Launch ALL dirty translation units IN PARALLEL (reusing shared .objs + PCHs!)
$jobs = @()

if (-not $SkipTests) {
    if (Test-NeedBuild "$build\kernels_ref.obj" @("$root\src\kernels_ref.cpp") $coreHdrTime) {
        $jobs += Start-ClJob 'kernels_ref' @('/nologo','/std:c++20','/O2','/GL-','/EHsc','/W3',"`"/I$root\include`"","`"/I$root\src`"",'/c',"`"$root\src\kernels_ref.cpp`"","`"/Fo$build\kernels_ref.obj`"")
    }
    if (Test-NeedBuild "$build\kernels_phase2_ref.obj" @("$root\src\kernels_phase2_ref.cpp") $coreHdrTime) {
        $jobs += Start-ClJob 'kernels_p2_ref' @('/nologo','/std:c++20','/O2','/GL-','/EHsc','/W3',"`"/I$root\include`"","`"/I$root\src`"",'/c',"`"$root\src\kernels_phase2_ref.cpp`"","`"/Fo$build\kernels_phase2_ref.obj`"")
    }
}

if (Test-NeedBuild "$build\kernels_avx2.obj" @("$root\src\kernels_avx2.cpp") $coreHdrTime) {
    $jobs += Start-ClJob 'kernels_avx2' @('/nologo','/std:c++20','/O2','/arch:AVX2','/EHsc','/W3',"`"/I$root\include`"","`"/I$root\src`"",'/c',"`"$root\src\kernels_avx2.cpp`"","`"/Fo$build\kernels_avx2.obj`"")
}
if (Test-NeedBuild "$build\kernels_phase2_avx2.obj" @("$root\src\kernels_phase2_avx2.cpp") $coreHdrTime) {
    $jobs += Start-ClJob 'kernels_p2_avx2' @('/nologo','/std:c++20','/O2','/arch:AVX2','/EHsc','/W3',"`"/I$root\include`"","`"/I$root\src`"",'/c',"`"$root\src\kernels_phase2_avx2.cpp`"","`"/Fo$build\kernels_phase2_avx2.obj`"")
}
if (Test-NeedBuild "$build\hook_x64.obj" @("$root\src\hook_x64.cpp") $hookHdrTime) {
    $jobs += Start-ClJob 'hook_x64' @('/nologo','/std:c++20','/O2','/arch:AVX2','/EHsc','/W3',"`"/I$root\include`"","`"/I$root\src`"",'/c',"`"$root\src\hook_x64.cpp`"","`"/Fo$build\hook_x64.obj`"")
}

if ($rebuiltPchO2 -or (Test-NeedBuild "$build\dllmain.obj" @("$root\src\dllmain.cpp",$pchO2) $allHdrTime)) {
    $jobs += Start-ClJob 'dllmain' @(
        '/nologo','/utf-8','/std:c++20','/O2','/arch:AVX2','/cgthreads8','/EHsc','/W3','/DNOMINMAX',
        "`"/I$root\include`"","`"/I$root\src`"","`"/I$sfInc`"","`"/I$sfSrc`"",
        '/Yu"pch.hpp"','/FI"pch.hpp"',"`"/Fp$pchO2`"",
        '/c',"`"$root\src\dllmain.cpp`"","`"/Fo$build\dllmain.obj`""
    )
}

if (-not $SkipTests -and ($rebuiltPchTest -or ($OptTests -and $rebuiltPchO2) -or (Test-NeedBuild "$build\test_and_bench.obj" @("$root\tests\test_and_bench.cpp",$pchTest) $allHdrTime))) {
    $jobs += Start-ClJob "test_and_bench($pchTestTag)" @(
        '/nologo','/utf-8','/std:c++20',$pchTestFlag,'/arch:AVX2','/EHsc','/W3','/DNOMINMAX',
        "`"/I$root\include`"","`"/I$root\src`"","`"/I$sfInc`"","`"/I$sfSrc`"",
        '/Yu"pch.hpp"','/FI"pch.hpp"',"`"/Fp$pchTest`"",
        '/c',"`"$root\tests\test_and_bench.cpp`"","`"/Fo$build\test_and_bench.obj`""
    )
}

$needShim = (-not $SkipShim) -and (Test-NeedBuild "$build\CSP-Turbo.dll" @("$root\src\loader_shim.cpp") $coreHdrTime)
if ($needShim) {
    $jobs += Start-ClJob 'loader_shim' @('/nologo','/utf-8','/std:c++20','/O2','/MT','/EHsc','/W3','/c',"`"$root\src\loader_shim.cpp`"","`"/Fo$build\loader_shim.obj`"")
}

if ($jobs.Count -gt 0) {
    Write-Host ("=== Compiling {0} dirty unit(s) in parallel ({1}) ===" -f $jobs.Count, (($jobs | ForEach-Object { $_.Label }) -join ', '))
    Wait-ClJobs $jobs
} else {
    Write-Host "=== All .obj files up to date (0 compiles needed) ==="
}

# 5. Link binaries (only relink when inputs are newer than output!)
if (Test-NeedBuild "$bindir\CSP-Turbo-Core.dll" @($pchO2Obj,"$build\kernels_avx2.obj","$build\kernels_phase2_avx2.obj","$build\hook_x64.obj","$build\dllmain.obj",$sfLib) ([datetime]::MinValue)) {
    Write-Host "=== Linking CSP-Turbo-Core.dll ==="
    & link /nologo /DLL "/OUT:$bindir\CSP-Turbo-Core.dll" "/IMPLIB:$build\CSP-Turbo-Core.lib" "/MAP:$build\CSP-Turbo-Core.map" `
        $pchO2Obj "$build\kernels_avx2.obj" "$build\kernels_phase2_avx2.obj" "$build\hook_x64.obj" "$build\dllmain.obj" $sfLib `
        bcrypt.lib winmm.lib user32.lib gdi32.lib shell32.lib Synchronization.lib
    if ($LASTEXITCODE -ne 0) { throw "CSP-Turbo-Core.dll link failed" }
}

if (-not $SkipTests -and (Test-NeedBuild "$build\csp_turbo_tests.exe" @($pchTestObj,"$build\kernels_ref.obj","$build\kernels_phase2_ref.obj","$build\kernels_avx2.obj","$build\kernels_phase2_avx2.obj","$build\hook_x64.obj","$build\test_and_bench.obj",$sfLib) ([datetime]::MinValue))) {
    Write-Host "=== Linking csp_turbo_tests.exe ==="
    & link /nologo /STACK:8388608 "/OUT:$build\csp_turbo_tests.exe" `
        $pchTestObj "$build\kernels_ref.obj" "$build\kernels_phase2_ref.obj" "$build\kernels_avx2.obj" "$build\kernels_phase2_avx2.obj" "$build\hook_x64.obj" "$build\test_and_bench.obj" $sfLib `
        Synchronization.lib gdi32.lib user32.lib bcrypt.lib
    if ($LASTEXITCODE -ne 0) { throw "csp_turbo_tests.exe link failed" }
}

if ($needShim) {
    Write-Host "=== Linking CSP-Turbo.dll (Permanent Loader Shim) ==="
    & link /nologo /DLL "/OUT:$build\CSP-Turbo.dll" "/IMPLIB:$build\CSP-Turbo-Shim.lib" `
        "$build\loader_shim.obj" bcrypt.lib
    if ($LASTEXITCODE -ne 0) { throw "CSP-Turbo.dll link failed" }
}

$swTotal.Stop()
Write-Host ("=== BUILD SUCCEEDED in {0}s ===" -f [math]::Round($swTotal.Elapsed.TotalSeconds, 1))
