param(
    [ValidateSet('DirectX11','DirectX12','OpenGL','Vulkan')][string]$GraphicsAPI='DirectX11',
    [string]$Destination='outputs/Alpha',
    [string]$PythonExecutable='python.exe',
    [string]$VulkanSDK=$env:VULKAN_SDK,
    [switch]$SkipPlayerFrame
)
$ErrorActionPreference='Stop'
$repo=Split-Path $PSScriptRoot -Parent
$bin=Join-Path $repo 'bin/Release-windows-x86_64'
$root=Join-Path ([IO.Path]::GetFullPath($Destination)) $GraphicsAPI
$project=Join-Path $root Project
$output=Join-Path $root Player
if (Test-Path $root) { throw "Choose a new destination to preserve earlier evidence: $root" }
# 작업 중인 Sandbox의 씬 선택, 캐시, 진단 스크립트가 배포본으로 섞이지 않게 입력을 한정한다.
$inputs=@('scenes/AlphaMinimal.ccscene','Scripts/BuildScripts.ps1','Scripts/ScriptCore/ScriptCore.cs',
    'Scripts/Game/AlphaMovementTrigger.cs','fonts/NotoSansKR-VariableFont_wght.ttf',
    'shaders/Base3D.hlsl','shaders/ErrorShader.hlsl','shaders/Renderer2D.hlsl','shaders/ToneMap.hlsl')
foreach ($file in $inputs) {
    $dest=Join-Path $project "assets/$file"
    New-Item -ItemType Directory -Force -Path (Split-Path $dest) | Out-Null
    Copy-Item -LiteralPath "$repo/Sandbox/assets/$file" -Destination $dest
}
$config=Get-Content "$repo/Sandbox/project.ccproject" -Raw | ConvertFrom-Json
$config.StartScenePath='assets/scenes/AlphaMinimal.ccscene'
$config.StartSceneGuid='1edfa20a6cef43f1b1433276d701f7d1'
$config.ProjectName='CCEngine Alpha Minimal'
$config | ConvertTo-Json -Depth 20 | Set-Content "$project/project.ccproject" -Encoding utf8NoBOM
@{guid=$config.StartSceneGuid;sourcePath=$config.StartScenePath;version=1;type='Scene';importer='SceneImporter'} |
    ConvertTo-Json | Set-Content "$project/assets/scenes/AlphaMinimal.ccscene.meta" -Encoding utf8NoBOM
$profile=[ordered]@{
    Version=1;ProductName=$config.ProjectName;ProductVersion='0.1.0';UpdateChannel='Alpha'
    ExecutableName='AlphaMinimal';GraphicsAPI=$GraphicsAPI;Configuration='Release';WindowMode='Windowed'
    OutputDirectory='Build/Windows';ManagedRuntime='SelfContained';IncludeDebugSymbols=$false
    ExcludeLicensedSampleAssets=$true;VerifyPlayerFrame=!$SkipPlayerFrame
    AllowDevelopmentShaderFallback=$false;AlwaysIncludeAssets=@()
}
$dotnet=Split-Path (Get-Command dotnet.exe -CommandType Application | Select-Object -First 1).Source
$notices=@{
    'ThirdPartyNotices.txt'="$PSScriptRoot/alpha/ThirdPartyNotices.txt"
    'miniaudio.txt'="$repo/CCEngine/vendor/audio-codecs/LICENSE.miniaudio"
    'stb.txt'="$repo/CCEngine/vendor/audio-codecs/LICENSE.stb"
    'dotnet.txt'="$dotnet/LICENSE.txt"
    'dotnet-notices.txt'="$dotnet/ThirdPartyNotices.txt"
}
New-Item -ItemType Directory -Path "$project/assets/notices" | Out-Null
foreach ($name in ($notices.Keys | Sort-Object)) {
    $relative="assets/notices/$name"
    Copy-Item -LiteralPath $notices[$name] -Destination "$project/$relative"
    $profile.AlwaysIncludeAssets+=$relative
}
if ($GraphicsAPI -ne 'DirectX11') {
    $profile.ShaderCompilerScript="$repo/tools/CompileShaderBackends.py"
    $profile.PythonExecutable=$PythonExecutable
    $profile.DXCExecutable=Join-Path $VulkanSDK 'Bin/dxc.exe'
    $profile.SpirvCrossExecutable=Join-Path $VulkanSDK 'Bin/spirv-cross.exe'
}
$profile | ConvertTo-Json | Set-Content "$project/BuildProfile.ccbuildprofile" -Encoding utf8NoBOM
& "$bin/CCBuild.exe" "--project=$project" "--binaries=$bin" "--profile=$project/BuildProfile.ccbuildprofile" "--output=$output"
if ($LASTEXITCODE) {throw "CCBuild failed ($GraphicsAPI): $LASTEXITCODE"}
$classes=(Get-Content "$output/assets/Scripts/Build/GameScripts.manifest.json" -Raw | ConvertFrom-Json).Classes
if (@($classes).Count -ne 1 -or $classes[0].ClassName -ne 'Game.AlphaMovementTrigger') {throw 'Unexpected scripts'}
& "$PSScriptRoot/New-ReleasePackage.ps1" -BuildRoot $output -OutputDirectory "$root/packages"
$zip=Get-Item "$root/packages/*.zip"
if ((Get-FileHash $zip.FullName).Hash -ne ((Get-Content "$($zip.FullName).sha256" -Raw) -split '\s+')[0]) {throw 'ZIP hash mismatch'}
$unpacked=Join-Path $root '이동 검증/Alpha Player'
Expand-Archive -LiteralPath $zip.FullName -DestinationPath $unpacked
& "$PSScriptRoot/VerifyReleaseCandidate.ps1" -BuildRoot $unpacked
foreach ($name in $notices.Keys) {
    if ((Get-FileHash "$unpacked/assets/notices/$name").Hash -ne (Get-FileHash $notices[$name]).Hash) {
        throw "Notice missing or changed: $name"
    }
}
$runtime=Get-Content "$unpacked/GameProject.json" -Raw | ConvertFrom-Json
if ($runtime.GraphicsAPI -ne $GraphicsAPI -or $runtime.DevelopmentBuild -or $runtime.StartScenePath -ne $config.StartScenePath) {
    throw 'Unexpected runtime API, build mode or scene'
}
if (!$SkipPlayerFrame) {
    $report=Join-Path $root 'relocated-smoke.json'
    $player=Start-Process -FilePath "$unpacked/AlphaMinimal.exe" -WorkingDirectory $root -ArgumentList ('--smoke-report="'+$report+'"') -WindowStyle Hidden -PassThru
    if (!$player.WaitForExit(30000)) { $player.Kill(); throw 'Relocated Player timed out' }
    $frame=Get-Content $report -Raw | ConvertFrom-Json
    if ($player.ExitCode -or !$frame.Success -or !$frame.SceneLoaded -or !$frame.Readback) {throw 'Relocated Player smoke failed'}
    Write-Host "[PASS] $GraphicsAPI relocated Player frame"
}
