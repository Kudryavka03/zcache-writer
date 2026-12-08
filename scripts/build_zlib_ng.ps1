param(
    [ValidateSet("generic", "oryon", "oryon-sve", "mtk-9400", "mtk-9300", "mtk-armv9", "custom")]
    [string]$Profile = "generic",
    [string]$ArchFlags = "",
    [int]$AndroidApi = 0,
    [string]$ProfdataPath = "",
    [string]$OutDir = "",
    [switch]$EnableZcache
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$src = Join-Path $root "zlib-ng"
if (-not $OutDir) { $OutDir = Join-Path $root "out\zlib-ng" }
$suffix = if ($EnableZcache) { "-zcache" } else { "" }
$buildDir = Join-Path $root "out\build-zlib-ng-$Profile$suffix"

function Find-NdkRoot {
    $candidates = @()
    if ($env:ANDROID_NDK_HOME) { $candidates += $env:ANDROID_NDK_HOME }
    if ($env:ANDROID_NDK_ROOT) { $candidates += $env:ANDROID_NDK_ROOT }
    $sdkRoot = if ($env:ANDROID_HOME) { $env:ANDROID_HOME } elseif ($env:ANDROID_SDK_ROOT) { $env:ANDROID_SDK_ROOT } elseif ($env:LOCALAPPDATA) { "$env:LOCALAPPDATA\Android\Sdk" } else { $null }
    if ($sdkRoot -and (Test-Path "$sdkRoot\ndk")) {
        $candidates += (Get-ChildItem "$sdkRoot\ndk" -Directory | Sort-Object Name -Descending | ForEach-Object { $_.FullName })
    }
    foreach ($c in $candidates) {
        if (Test-Path "$c\build\cmake\android.toolchain.cmake") { return $c }
    }
    throw "Android NDK not found. Set ANDROID_NDK_HOME or ANDROID_HOME."
}

function Find-CmakeTools {
    $cmakeCmd = Get-Command cmake.exe -ErrorAction SilentlyContinue
    $ninjaCmd = Get-Command ninja.exe -ErrorAction SilentlyContinue
    if ($cmakeCmd -and $ninjaCmd) {
        return @{ CMake = $cmakeCmd.Source; Ninja = $ninjaCmd.Source }
    }
    $sdkRoot = if ($env:ANDROID_HOME) { $env:ANDROID_HOME } elseif ($env:ANDROID_SDK_ROOT) { $env:ANDROID_SDK_ROOT } elseif ($env:LOCALAPPDATA) { "$env:LOCALAPPDATA\Android\Sdk" } else { $null }
    if ($sdkRoot -and (Test-Path "$sdkRoot\cmake")) {
        $dirs = Get-ChildItem "$sdkRoot\cmake" -Directory | Sort-Object Name -Descending
        foreach ($d in $dirs) {
            $cm = Join-Path $d.FullName "bin\cmake.exe"
            $nj = Join-Path $d.FullName "bin\ninja.exe"
            if ((Test-Path $cm) -and (Test-Path $nj)) {
                return @{ CMake = $cm; Ninja = $nj }
            }
        }
    }
    throw "cmake.exe and ninja.exe not found in PATH or Android SDK cmake folder."
}

$ndk = Find-NdkRoot
$tools = Find-CmakeTools
$ndkBin = "$ndk\toolchains\llvm\prebuilt\windows-x86_64\bin"

if ($AndroidApi -le 0) {
    $AndroidApi = switch ($Profile) {
        "generic"   { 28 }
        "mtk-armv9" { 31 }
        "mtk-9300"  { 34 }
        default     { 35 }
    }
}

$cmakeArgs = @(
    "-G", "Ninja",
    "-DCMAKE_MAKE_PROGRAM=$($tools.Ninja)",
    "-DCMAKE_TOOLCHAIN_FILE=$ndk\build\cmake\android.toolchain.cmake",
    "-DANDROID_ABI=arm64-v8a",
    "-DANDROID_PLATFORM=android-$AndroidApi",
    "-DCMAKE_BUILD_TYPE=Release",
    "-DBUILD_SHARED_LIBS=ON",
    "-DZLIB_COMPAT=ON",
    "-DBUILD_TESTING=OFF",
    "-DWITH_GZFILEOP=ON",
    "-DWITH_OPTIM=ON",
    "-DWITH_ARMV8=ON",
    "-DWITH_NEON=ON",
    "-DWITH_CRC32_CHORBA=ON"
)

switch ($Profile) {
    "generic" {
        $cmakeArgs += @(
            "-DWITH_NATIVE_INSTRUCTIONS=OFF",
            "-DWITH_RUNTIME_CPU_DETECTION=ON",
            "-DZNG_LTO=OFF"
        )
    }
    "oryon" {
        $cmakeArgs += @(
            "-DWITH_NATIVE_INSTRUCTIONS=ON",
            "-DNATIVE_ARCH_OVERRIDE=-mcpu=oryon-1",
            "-DZNG_LTO=ON",
            "-DZNG_EXTRA_CFLAGS=-falign-functions=32;-falign-loops=16"
        )
    }
    "oryon-sve" {
        $cmakeArgs += @(
            "-DWITH_NATIVE_INSTRUCTIONS=ON",
            "-DNATIVE_ARCH_OVERRIDE=-march=armv9.2-a+aes+sha2+sha3 -mtune=oryon-1",
            "-DZNG_LTO=ON",
            "-DZNG_EXTRA_CFLAGS=-falign-functions=32;-falign-loops=16"
        )
    }
    "mtk-9400" {
        $cmakeArgs += @(
            "-DWITH_NATIVE_INSTRUCTIONS=ON",
            "-DNATIVE_ARCH_OVERRIDE=-march=armv9.2-a+aes+sha2+sha3+nosve+nosve2 -mtune=cortex-x925",
            "-DZNG_LTO=ON",
            "-DZNG_EXTRA_CFLAGS=-falign-functions=32;-falign-loops=16"
        )
    }
    "mtk-9300" {
        $cmakeArgs += @(
            "-DWITH_NATIVE_INSTRUCTIONS=ON",
            "-DNATIVE_ARCH_OVERRIDE=-march=armv9.2-a+aes+sha2+sha3+nosve+nosve2 -mtune=cortex-x4",
            "-DZNG_LTO=ON",
            "-DZNG_EXTRA_CFLAGS=-falign-functions=32;-falign-loops=16"
        )
    }
    "mtk-armv9" {
        $cmakeArgs += @(
            "-DWITH_NATIVE_INSTRUCTIONS=ON",
            "-DNATIVE_ARCH_OVERRIDE=-march=armv9-a+aes+sha2+nosve+nosve2 -mtune=cortex-x3",
            "-DZNG_LTO=ON",
            "-DZNG_EXTRA_CFLAGS=-falign-functions=32;-falign-loops=16"
        )
    }
    "custom" {
        if (-not $ArchFlags) { throw "-Profile custom requires -ArchFlags" }
        $cmakeArgs += @(
            "-DWITH_NATIVE_INSTRUCTIONS=ON",
            "-DNATIVE_ARCH_OVERRIDE=$ArchFlags",
            "-DZNG_LTO=ON",
            "-DZNG_EXTRA_CFLAGS=-falign-functions=32;-falign-loops=16"
        )
    }
}

if ($ProfdataPath) {
    $cmakeArgs += @("-DZNG_PGO_MODE=USE", "-DZNG_PROFDATA_PATH=$($ProfdataPath -replace '\\','/')")
}

if ($EnableZcache) {
    $cmakeArgs += @("-DZNG_ENABLE_ZCACHE=ON", "-DZNG_ZCACHE_ROOT=$($root -replace '\\','/')")
}

if (Test-Path $buildDir) { Remove-Item $buildDir -Recurse -Force }
& $tools.CMake -S $src -B $buildDir @cmakeArgs
if ($LASTEXITCODE) { throw "cmake configure failed" }

& $tools.CMake --build $buildDir --target zlib-ng --parallel
if ($LASTEXITCODE) { throw "cmake build failed" }

$incOut = Join-Path $OutDir "include"
New-Item -ItemType Directory -Force $incOut | Out-Null
Copy-Item "$buildDir\libz.so" "$OutDir\libz.unstripped.so" -Force
Copy-Item "$buildDir\libz.so" "$OutDir\libz.so" -Force
& "$ndkBin\llvm-strip.exe" --strip-unneeded "$OutDir\libz.so"
if ($LASTEXITCODE) { throw "llvm-strip failed" }
foreach ($h in "zlib.h", "zconf.h", "zlib_name_mangling.h") {
    Copy-Item "$buildDir\$h" "$incOut\$h" -Force
}

$sz = (Get-Item "$OutDir\libz.so").Length
Write-Host "Built zlib-ng ($Profile, android-$AndroidApi) -> $OutDir\libz.so ($sz bytes)"
