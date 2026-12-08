param(
    [string]$CoreLib = "",
    [string]$VendorLib = "",
    [string]$IncludeDir = ""
)

$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
$out = "$root\out"
New-Item -ItemType Directory -Force $out | Out-Null

if (-not $CoreLib) { $CoreLib = "$root\prebuilt\libz_plain.so" }
if (-not $VendorLib) { $VendorLib = "$root\prebuilt\libz_vendor.so" }
if (-not $IncludeDir) { $IncludeDir = "$root\include" }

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
$env:LLVM_READELF = "$ndk\llvm-readelf.exe"

# 1. core = zlib-ng binary with SONAME patched to avoid a duplicate "libz.so"
Copy-Item $CoreLib "$out\libzcore.so" -Force
python "$root\scripts\patch_soname.py" "$out\libzcore.so" "libzcor"
if ($LASTEXITCODE) { throw "patch soname failed" }
Copy-Item $VendorLib "$out\libz_vendor.so" -Force

# 2. trampolines / map
python "$root\scripts\gen_tramp.py" "$out\libzcore.so" "$root"
if ($LASTEXITCODE) { throw "gen_tramp failed" }

# 3. shim (universal ARMv8-A + Android API 28 + 16 KiB page support)
$inc = @("-I$IncludeDir", "-I$root\third_party", "-I$root")
$args1 = @("-O3", "-march=armv8-a", "-fPIC", "-shared", "-fvisibility=hidden", "-fno-semantic-interposition",
    "-DXXH_NAMESPACE=ZS_", "-DNDEBUG", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-sign-compare") + $inc + @(
    "$root\zshim.c", "$root\third_party\xxhash.c", "$root\tramp.S",
    "-Wl,--version-script=$root\libz.map", "-Wl,-soname,libz.so", "-Wl,-z,max-page-size=16384", "-Wl,-z,now",
    "-Wl,--no-undefined", "-Wl,--gc-sections", "-Wl,--build-id=sha1", "-ldl", "-o", "$out\libz.so")
& $cc @args1
if ($LASTEXITCODE) { throw "shim build failed" }
Copy-Item "$out\libz.so" "$out\libz.unstripped.so" -Force
& "$ndk\llvm-strip.exe" --strip-unneeded "$out\libz.so"
if ($LASTEXITCODE) { throw "strip shim failed" }
python "$root\scripts\embed.py" "$out\libz.so" "$out\libzcore.so" "$out\libz.so"
if ($LASTEXITCODE) { throw "embed failed" }

# 4. zcheck (on-device probe / stock extractor / core embedder)
$argsCheck = @("-O2", "-march=armv8-a", "-fPIE", "-pie", "-DNDEBUG", "-Wall", "-Wextra", "-Wno-unused-parameter") + $inc + @(
    "$root\zcheck.c", "-Wl,-z,max-page-size=16384", "-Wl,--gc-sections", "-ldl", "-o", "$out\zcheck")
& $cc @argsCheck
if ($LASTEXITCODE) { throw "zcheck build failed" }
& "$ndk\llvm-strip.exe" --strip-unneeded "$out\zcheck"
if ($LASTEXITCODE) { throw "strip zcheck failed" }

# 5. test
$args2 = @("-O2", "-march=armv8-a", "-fPIE", "-pie", "-DXXH_NAMESPACE=ZT_") + $inc + @(
    "$root\zcache_test.c", "$root\third_party\xxhash.c", "-Wl,-z,max-page-size=16384", "-ldl", "-o", "$out\zcache_test")
& $cc @args2
if ($LASTEXITCODE) { throw "test build failed" }

Get-ChildItem $out -File | Select-Object Name, Length | Format-Table -AutoSize
