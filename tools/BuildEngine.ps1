param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Debug",
    [ValidateSet("x64")]
    [string]$Platform = "x64",
    [switch]$Clean,
    [switch]$EnableDX12,
    [switch]$EnableOpenGL,
    [switch]$EnableVulkan,
    [string]$VulkanSDK = $env:VULKAN_SDK
)

$ErrorActionPreference = "Stop"
$useSdk = $EnableVulkan -or !$PSBoundParameters.ContainsKey('EnableVulkan')
if ($useSdk -and ($EnableVulkan -or $PSBoundParameters.ContainsKey('VulkanSDK'))) {
    # SDK 누락은 컴파일을 시작하기 전에 알린다. DX11/12와 OpenGL만 빌드할 때는 SDK가 필요 없다.
    if ([string]::IsNullOrWhiteSpace($VulkanSDK)) {
        throw "Vulkan 빌드에는 -VulkanSDK 경로 또는 VULKAN_SDK 환경 변수가 필요합니다."
    }
    $VulkanSDK = [System.IO.Path]::GetFullPath($VulkanSDK)
    if ($VulkanSDK.IndexOfAny([char[]]';",') -ge 0) {
        throw "Vulkan SDK 경로에 MSBuild 속성 구분 문자를 사용할 수 없습니다."
    }
    foreach ($requiredFile in @('Include\vulkan\vulkan.h', 'Lib\vulkan-1.lib')) {
        if (-not (Test-Path -LiteralPath (Join-Path $VulkanSDK $requiredFile) -PathType Leaf)) {
            throw "Vulkan SDK 필수 파일이 없습니다: $requiredFile ($VulkanSDK)"
        }
    }
}
$repoRoot = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
$solution = Join-Path $repoRoot "CCEngine.sln"
$reportRoot = Join-Path $repoRoot "local\build-reports"
New-Item -ItemType Directory -Force -Path $reportRoot | Out-Null

function Find-MSBuild {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $installations = @()
    if (Test-Path -LiteralPath $vswhere) {
        # 설치가 한 건이면 PowerShell은 문자열을 반환한다. 배열로 받아야 아래 경로가 이어 붙지 않는다.
        $installations = @(& $vswhere -products * -requires Microsoft.Component.MSBuild -property installationPath)
    }

    # vswhere가 없는 개발 PC도 지원하되, x86 Host MSBuild로 조용히 후퇴하지 않는다.
    $installations += Get-ChildItem "$env:ProgramFiles\Microsoft Visual Studio" -Directory -ErrorAction SilentlyContinue |
        Sort-Object Name -Descending |
        ForEach-Object { Get-ChildItem -LiteralPath $_.FullName -Directory | Select-Object -ExpandProperty FullName }

    $candidates = @()
    foreach ($installation in $installations | Select-Object -Unique) {
        $candidate = Join-Path $installation "MSBuild\Current\Bin\amd64\MSBuild.exe"
        if (Test-Path -LiteralPath $candidate) {
            $versionText = (& $candidate -version -nologo | Select-Object -Last 1).Trim()
            $versionMatch = [regex]::Match($versionText, '^\d+(\.\d+){1,3}')
            if ($versionMatch.Success) {
                $candidates += [pscustomobject]@{
                    Path = [System.IO.Path]::GetFullPath($candidate)
                    Version = [version]$versionMatch.Value
                }
            }
        }
    }
    if ($candidates.Count -gt 0) {
        return ($candidates | Sort-Object Version -Descending | Select-Object -First 1).Path
    }
    throw "amd64 MSBuild를 찾지 못했습니다. Visual Studio C++ 빌드 도구를 설치해야 합니다."
}

$msbuild = Find-MSBuild
$version = (& $msbuild -version -nologo | Select-Object -Last 1).Trim()
$properties = @("/p:Configuration=$Configuration", "/p:Platform=$Platform", "/p:PreferredToolArchitecture=x64")
foreach ($option in 'EnableDX12','EnableOpenGL','EnableVulkan') {
    if ($PSBoundParameters.ContainsKey($option)) {
        $properties += "/p:CC$option=$(([bool]$PSBoundParameters[$option]).ToString().ToLowerInvariant())"
    }
}
if ($useSdk -and $PSBoundParameters.ContainsKey('VulkanSDK')) {
    $properties += "/p:CCVulkanSDK=$VulkanSDK"
}
# IDE와 CLI가 같은 판정을 쓰도록 Directory.Build.targets의 평가 결과를 읽는다.
$evaluation = & $msbuild (Join-Path $repoRoot 'CCEngine/CCEngine.vcxproj') @properties '/getProperty:CCEnableDX12,CCEnableOpenGL,CCEnableVulkan,CCVulkanSDK'
if ($LASTEXITCODE) { throw "RHI SDK detection failed (MSBuild 17.8+ required): $evaluation" }
$rhi = (($evaluation -join "`n") | ConvertFrom-Json).Properties
$dx12 = [bool]::Parse($rhi.CCEnableDX12)
$gl = [bool]::Parse($rhi.CCEnableOpenGL)
$vk = [bool]::Parse($rhi.CCEnableVulkan)
Write-Host "[RHI] DirectX11=True DirectX12=$dx12 OpenGL=$gl Vulkan=$vk"
foreach ($api in 'DX12','OpenGL','Vulkan') {
    if ($rhi."CCEnable$api" -eq 'false') {
        $reason = if ($PSBoundParameters.ContainsKey("Enable$api")) { 'disabled by option' }
                  elseif ($api -eq 'Vulkan') { 'VULKAN_SDK missing or incomplete' }
                  else { 'Windows SDK headers or x64 libraries missing' }
        Write-Host "[RHI] $api skipped: $reason"
    }
}
$toolchainReport = [ordered]@{
    TimestampUtc = [DateTime]::UtcNow.ToString("o")
    MSBuild = $msbuild
    MSBuildVersion = $version
    Configuration = $Configuration
    Platform = $Platform
    EnableDX12 = $dx12
    EnableOpenGL = $gl
    EnableVulkan = $vk
    VulkanSDK = if ($vk) { $rhi.CCVulkanSDK } else { $null }
    ProcessArchitecture = [System.Runtime.InteropServices.RuntimeInformation]::ProcessArchitecture.ToString()
}
$toolchainReport | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $reportRoot "toolchain-$Configuration.json") -Encoding UTF8

$target = if ($Clean) { "Rebuild" } else { "Build" }
$buildArguments = @($solution, "/t:$target", "/m:1", "/v:minimal") + $properties
& $msbuild @buildArguments
if ($LASTEXITCODE -ne 0) {
    throw "CCEngine $Configuration $Platform 빌드 실패: exit $LASTEXITCODE"
}

Write-Host "[PASS] $Configuration $Platform - $msbuild ($version)"
