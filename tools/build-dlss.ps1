<#
.SYNOPSIS
  Builds d3_dlss.dll, the optional NVIDIA DLSS bridge (gpu/dlss_bridge), and puts it next to d3-loader.exe with
  NVIDIA's nvngx_dlss.dll.
.DESCRIPTION
  The bridge is the only part that uses the NVIDIA DLSS SDK, whose libraries are MSVC only: it is built with
  Visual Studio (Build Tools) 2022, apart from the MSYS2 build, and loaded by the port at run time. Without the two
  DLLs, or on a GPU without DLSS, DCP_TEMPORAL=dlss falls back to FSR 3.1.
  The SDK is NVIDIA's (github.com/NVIDIA/DLSS, its own licence); it is not in this repository: clone it once, for
  example into build\ref\NVIDIA_DLSS (git-ignored).
.EXAMPLE
  tools\build-dlss.ps1
  tools\build-dlss.ps1 -SdkRoot D:\sdk\DLSS -Output build\cmake\clang64\bin
#>
[CmdletBinding()]
param(
    [string]$SdkRoot = '',
    [string]$Output = '',
    [string]$VulkanInclude = ''
)
. (Join-Path $PSScriptRoot '_common.ps1')
$root = $script:RepoRoot
if (-not $SdkRoot) { $SdkRoot = Join-Path $root 'build\ref\NVIDIA_DLSS' }
if (-not $Output) { $Output = Join-Path $root 'build\cmake\clang64\bin' }
if (-not (Test-Path -LiteralPath (Join-Path $SdkRoot 'include\nvsdk_ngx_vk.h'))) {
    Stop-Tool "no DLSS SDK at $SdkRoot (git clone --depth 1 https://github.com/NVIDIA/DLSS.git there)"
}
if (-not $VulkanInclude) {
    if ($env:VULKAN_SDK) { $VulkanInclude = Join-Path $env:VULKAN_SDK 'Include' }
    else { $VulkanInclude = 'C:\msys64\clang64\include' }
}
if (-not (Test-Path -LiteralPath (Join-Path $VulkanInclude 'vulkan\vulkan.h'))) {
    Stop-Tool "no vulkan\vulkan.h under $VulkanInclude (pass -VulkanInclude)"
}

# Visual Studio's own CMake (the Visual Studio generator), else any on PATH.
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$cmake = $null
if (Test-Path -LiteralPath $vswhere) {
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($vs) {
        $candidate = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
        if (Test-Path -LiteralPath $candidate) { $cmake = $candidate }
    }
}
if (-not $cmake) { $cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source }
if (-not $cmake) { Stop-Tool 'no CMake (install Visual Studio Build Tools 2022 with C++)' }

$buildDir = Join-Path $root 'build\dlss-bridge'
Write-Step "Configuring the DLSS bridge ($cmake)"
& $cmake -S (Join-Path $root 'gpu\dlss_bridge') -B $buildDir -G 'Visual Studio 17 2022' -A x64 `
    "-DDLSS_SDK_ROOT=$SdkRoot" "-DVULKAN_INCLUDE=$VulkanInclude" | Out-Host
if ($LASTEXITCODE) { Stop-Tool 'configuration failed' }
Write-Step 'Building'
& $cmake --build $buildDir --config Release | Out-Host
if ($LASTEXITCODE) { Stop-Tool 'build failed' }

New-Item -ItemType Directory -Force $Output | Out-Null
Copy-Item -Force (Join-Path $buildDir 'Release\d3_dlss.dll') $Output
Copy-Item -Force (Join-Path $SdkRoot 'lib\Windows_x86_64\rel\nvngx_dlss.dll') $Output
Write-Ok "d3_dlss.dll and nvngx_dlss.dll in $Output"
