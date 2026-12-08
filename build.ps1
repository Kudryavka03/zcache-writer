param(
    [string]$Profile = "oryon",
    [string]$ProfdataPath = "",
    [int]$AndroidApi = 0,
    [string]$OutZip = ""
)

$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
$out = "$root\out"
New-Item -ItemType Directory -Force $out | Out-Null

function Find-NdkBin {
    $candidates = @()
    if ($env:ANDROID_NDK_HOME) { $candidates += $env:ANDROID_NDK_HOME }
    if ($env:ANDROID_NDK_ROOT) { $candidates += $env:ANDROID_NDK_ROOT }
    $sdkRoot = if ($env:ANDROID_HOME) { $env:ANDROID_HOME } elseif ($env:ANDROID_SDK_ROOT) { $env:ANDROID_SDK_ROOT } elseif ($env:LOCALAPPDATA) { "$env:LOCALAPPDATA\Android\Sdk" } else { $null }
    if ($sdkRoot -and (Test-Path "$sdkRoot\ndk")) {
        $candidates += (Get-ChildItem "$sdkRoot\ndk" -Directory | Sort-Object Name -Descending | ForEach-Object { $_.FullName })
    }
    foreach ($ndkRoot in $candidates) {
        $bin = "$ndkRoot\toolchains\llvm\prebuilt\windows-x86_64\bin"
        if (Test-Path "$bin\aarch64-linux-android28-clang.cmd") {
            return $bin
        }
    }
    throw "Android NDK (API 28 clang) not found. Set ANDROID_NDK_HOME or ANDROID_HOME."
}

$ndk = Find-NdkBin
$cc = "$ndk\aarch64-linux-android28-clang.cmd"

if (-not $ProfdataPath -and $Profile -eq "oryon") {
    $defaultProf = "C:\Users\Kanata\.gemini\antigravity\brain\b43bbb0f-da0d-4100-9dd3-430cc74f59a8\scratch\zlib-ng-oryon\cspgo.profdata"
    if (Test-Path $defaultProf) { $ProfdataPath = $defaultProf }
}

function Invoke-ZngBuild {
    param([string]$OutDir, [switch]$EnableZcache, [string]$Pgo)
    $params = @{
        Profile = $Profile
        OutDir  = $OutDir
    }
    if ($AndroidApi -gt 0) { $params.AndroidApi = $AndroidApi }
    if ($EnableZcache) { $params.EnableZcache = $true }
    if ($Pgo) { $params.ProfdataPath = $Pgo }
    try {
        & "$root\scripts\build_zlib_ng.ps1" @params
    } catch {
        if ($Pgo) {
            Write-Warning "Build with ProfdataPath failed ($_); retrying without PGO profdata."
            $params.Remove("ProfdataPath")
            & "$root\scripts\build_zlib_ng.ps1" @params
        } else {
            throw
        }
    }
}

# 1. merged zlib-ng + zcache (single libz.so, no background writer thread)
$zcacheOut = "$out\zlib-ng-$Profile-zcache"
Invoke-ZngBuild -OutDir $zcacheOut -EnableZcache -Pgo $ProfdataPath
Copy-Item "$zcacheOut\libz.so" "$out\libz_zcache.so" -Force
Copy-Item "$zcacheOut\libz.unstripped.so" "$out\libz_zcache.unstripped.so" -Force

# 2. plain zlib-ng for /vendor/lib64/libz.so
$vendorOut = "$out\zlib-ng-$Profile"
Invoke-ZngBuild -OutDir $vendorOut -Pgo $ProfdataPath
Copy-Item "$vendorOut\libz.so" "$out\libz_vendor.so" -Force

# 3. zcheck (on-device compatibility probe)
$inc = @("-I$zcacheOut\include", "-I$root\third_party", "-I$root")
$argsCheck = @("-O2", "-march=armv8-a", "-fPIE", "-pie", "-DNDEBUG", "-Wall", "-Wextra", "-Wno-unused-parameter") + $inc + @(
    "$root\zcheck.c", "-Wl,-z,max-page-size=16384", "-Wl,--gc-sections", "-ldl", "-o", "$out\zcheck")
& $cc @argsCheck
if ($LASTEXITCODE) { throw "zcheck build failed" }
& "$ndk\llvm-strip.exe" --strip-unneeded "$out\zcheck"
if ($LASTEXITCODE) { throw "strip zcheck failed" }

# 4. test binary
$argsTest = @("-O2", "-march=armv8-a", "-fPIE", "-pie", "-DXXH_NAMESPACE=ZT_") + $inc + @(
    "$root\zcache_test.c", "$root\third_party\xxhash.c", "-Wl,-z,max-page-size=16384", "-ldl", "-o", "$out\zcache_test")
& $cc @argsTest
if ($LASTEXITCODE) { throw "test build failed" }

# 5. package + verify
if (-not $OutZip) { $OutZip = "$out\zlib_ng_zcache_merged_${Profile}_ksu_v2.1.zip" }
python "$root\scripts\package.py" $OutZip --zcache "$out\libz_zcache.so" --zcheck "$out\zcheck" --vendor "$out\libz_vendor.so"
if ($LASTEXITCODE) { throw "package failed" }
python "$root\scripts\verify_release.py" $OutZip
if ($LASTEXITCODE) { throw "verify_release failed" }

Get-ChildItem $out -File | Select-Object Name, Length | Format-Table -AutoSize
