param(
    [Parameter(Mandatory=$true)][string]$Ndk,
    [int]$Api = 30,
    [string]$OutDir = "$PSScriptRoot/out",
    [int]$Jobs = 8
)
$ErrorActionPreference = 'Stop'
$sourceDir = $PSScriptRoot
$ndkDir = (Resolve-Path -LiteralPath $Ndk).Path.Replace('\','/')
$buildDir = Join-Path $OutDir 'android-build'
foreach ($tool in @('git','cmake','ninja','glslangValidator')) {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) { throw "Required host tool missing from PATH: $tool" }
}
git -C $sourceDir submodule update --init -- thirdparty/pe-parse thirdparty/volk
if ($LASTEXITCODE -ne 0) { throw 'Submodule checkout failed' }
cmake -S $sourceDir -B $buildDir -G Ninja -DBLOODFRAME=ON -DBUILD_TESTING=OFF -DBLOODFRAME_BUILD_SMOKE=ON `
    "-DCMAKE_TOOLCHAIN_FILE=$ndkDir/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a `
    "-DANDROID_PLATFORM=android-$Api" -DANDROID_STL=c++_shared -DCMAKE_BUILD_TYPE=Release
if ($LASTEXITCODE -ne 0) { throw 'CMake configuration failed' }
cmake --build $buildDir --target bloodframe bloodframe-mako-smoke -j $Jobs
if ($LASTEXITCODE -ne 0) { throw 'Bloodframe build failed' }
Write-Output "Built $buildDir/android/libbloodframe.so and bloodframe-mako-smoke"
Write-Output 'See docs/MAKO_FG_ANDROID.md for model download, packaging and on-device verification.'
