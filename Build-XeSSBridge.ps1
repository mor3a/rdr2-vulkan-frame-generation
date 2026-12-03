param(
  [string]$ZigPath=(Join-Path $PSScriptRoot '..\toolchain\ziglang\zig.exe'),
  [string]$DependencyRoot=(Join-Path $PSScriptRoot '..')
)
$ErrorActionPreference='Stop'
$buildRoot=Join-Path $DependencyRoot 'rdr2-fg-0.60-xess-bridge-build'
New-Item -ItemType Directory -Path $buildRoot -Force | Out-Null
$flags=@('c++','-std=c++17','-O2','-fms-extensions','-DWIN32_LEAN_AND_MEAN','-DNOMINMAX','-DVK_NO_PROTOTYPES',"-I$(Join-Path $DependencyRoot 'Vulkan-Headers/include')")
$objects=@()
foreach($name in @('device','runtime','plan','snapshot','handoff')){
  $object=Join-Path $buildRoot "xess_bridge_$name.obj"
  & $ZigPath @flags '-c' (Join-Path $PSScriptRoot "src/xess_bridge_$name.cpp") '-o' $object *> (Join-Path $buildRoot "xess-bridge-$name-build.log")
  if($LASTEXITCODE -ne 0){Get-Content -LiteralPath (Join-Path $buildRoot "xess-bridge-$name-build.log") -Tail 25;throw "XeSS bridge compilation failed: $name"}
  $objects+=$object
}
$archive=Join-Path $buildRoot 'xess_bridge_foundation.lib'
& $ZigPath ar rcs $archive @objects
if($LASTEXITCODE -ne 0){throw 'XeSS foundation archive failed.'}
# Link every object to catch unresolved D3D12/SDK imports, without executing it.
# This internal link-check DLL is not an ASI or a functional XeSS provider.
& $ZigPath c++ '-shared' @objects '-ld3d12' '-ldxgi' '-o' (Join-Path $buildRoot 'xess_bridge_link_check.dll') *> (Join-Path $buildRoot 'xess-bridge-link.log')
if($LASTEXITCODE -ne 0){Get-Content -LiteralPath (Join-Path $buildRoot 'xess-bridge-link.log') -Tail 25;throw 'XeSS bridge link check failed.'}
Get-FileHash -LiteralPath $archive -Algorithm SHA256
Write-Host 'Bridge foundation compiled and linked. No mod integration or runtime/game test has been performed.'
