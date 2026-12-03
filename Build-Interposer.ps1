$ErrorActionPreference='Stop'
$sdk=Join-Path $PSScriptRoot '..\Streamline-2.14.1-queuefix'
$tools=Join-Path $PSScriptRoot '..\toolchain\portable-msvc\msvc'
$vc=Join-Path $tools 'VC\Tools\MSVC\14.44.35207'
$win=Join-Path $tools 'Windows Kits\10'
$env:PATH="$vc\bin\Hostx64\x64;$win\bin\10.0.26100.0\x64;$env:PATH"
$env:INCLUDE="$vc\include;$win\Include\10.0.26100.0\ucrt;$win\Include\10.0.26100.0\shared;$win\Include\10.0.26100.0\um;$win\Include\10.0.26100.0\winrt"
$env:LIB="$vc\lib\x64;$win\Lib\10.0.26100.0\ucrt\x64;$win\Lib\10.0.26100.0\um\x64"
$build=Join-Path $sdk '_artifacts\queuefix-build'
New-Item -ItemType Directory -Path $build -Force | Out-Null
@'
#define GIT_LAST_COMMIT_SHORT "queuefix1"
#define GIT_LAST_COMMIT "RDR2VulkanFG queuefix1"
#define GIT_LAST_COMMIT_TAG "v2.14.1"
'@ | Set-Content -LiteralPath (Join-Path $sdk '_artifacts\gitVersion.h')
$dirs=@('sl.interposer','sl.api','sl.param','sl.log','sl.exception','sl.ota','sl.security','sl.plugin-manager')
$src=foreach($dir in $dirs){Get-ChildItem (Join-Path $sdk "source\core\$dir") -Recurse -Filter '*.cpp' | Where-Object {$_.Name -ne 'pluginManagerEntry.cpp'} | ForEach-Object {$_.FullName}}
$flags=@('/nologo','/std:c++20','/O2','/MD','/EHsc','/MP4','/DWIN32','/DWIN64','/DNOMINMAX','/DSL_SDK','/DSL_INTERPOSER','/DNDEBUG','/DSL_PRODUCTION','/DSL_ENABLE_TIMING=0','/DSL_ENABLE_PROFILING=0','/DVK_USE_PLATFORM_WIN32_KHR','/DSL_ENABLE_EXCEPTION_HANDLING',"/I$sdk","/I$sdk\external\json\include","/I$sdk\external\nvapi","/I$sdk\external\vulkan\include")
Push-Location $build
try {
  & cl.exe @flags /c @src *> compile.log
  if($LASTEXITCODE -ne 0){Get-Content compile.log -Tail 50;throw 'Interposer compile failed'}
  & rc.exe /nologo /DSL_PRODUCTION "/I$sdk" /fointerposer.res "$sdk\source\core\sl.interposer\interposer.rc" *> resource.log
  if($LASTEXITCODE -ne 0){Get-Content resource.log;throw 'Interposer resources failed'}
  $objects=Get-ChildItem -Filter '*.obj' | ForEach-Object {$_.FullName}
  & link.exe /nologo /DLL /OPT:REF /OPT:ICF /DYNAMICBASE /NXCOMPAT /OUT:sl.interposer.dll "/DEF:$sdk\source\core\sl.interposer\exports.def" @objects interposer.res "$sdk\external\nvapi\amd64\nvapi64.lib" dbghelp.lib user32.lib advapi32.lib ole32.lib shell32.lib version.lib wintrust.lib crypt32.lib *> link.log
  if($LASTEXITCODE -ne 0){Get-Content link.log -Tail 40;throw 'Interposer link failed'}
  Get-Item sl.interposer.dll | Select-Object FullName,Length
} finally {Pop-Location}
