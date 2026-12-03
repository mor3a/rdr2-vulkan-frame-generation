param(
  [string]$DependencyRoot = (Split-Path (Split-Path (Split-Path $PSScriptRoot)))
)

$ErrorActionPreference = 'Stop'

function Resolve-Dep([string]$Relative) {
  $candidate = Join-Path $DependencyRoot $Relative
  if (Test-Path $candidate) { return $candidate }
  throw "Missing dependency '$Relative' under '$DependencyRoot'"
}

$msvcEnv = Resolve-Dep 'toolchain\portable-msvc\msvc\setup_x64.bat'
$slInc = Resolve-Dep 'Streamline-2.14.1\include'
$ngxInc = Resolve-Dep 'Streamline-2.14.1\external\ngx-sdk\include'
$vkInc = Resolve-Dep 'Vulkan-Headers\include'

$objDir = Join-Path $PSScriptRoot '_build_obj'
if (Test-Path $objDir) { Remove-Item $objDir -Recurse -Force }
New-Item -ItemType Directory -Path $objDir -Force | Out-Null

$cppSources = @(
  'ampere_backend.cpp',
  'ampere_cuda_program.cpp',
  'ampere_flip_metering.cpp',
  'ampere_gpu.cpp',
  'ampere_mask_transform.cpp',
  'ampere_native_cache.cpp',
  'ampere_provider_arch.cpp',
  'ampere_wrapper_capacity.cpp',
  'blackwell_gpu.cpp',
  'dlssg_preset.cpp',
  'dlssg_provider_policy.cpp',
  'dlssg_provider_selection.cpp',
  'dlss_sr.cpp',
  'entry_detour.cpp',
  'fault_capture.cpp',
  'gpu_dispatch.cpp',
  'latency_probe.cpp',
  'midpoint_fix.cpp',
  'nvidia_mfg_policy.cpp',
  'optiscaler_host.cpp',
  'optiscaler_menu_tab.cpp',
  'patcher.cpp',
  'reflex_control.cpp',
  'temporal_interval_trace.cpp',
  'vsync_control.cpp',
  'headless_stubs.cpp'
)

$cSources = @(
  'third_party\minhook\src\buffer.c',
  'third_party\minhook\src\hook.c',
  'third_party\minhook\src\trampoline.c',
  'third_party\minhook\src\hde\hde64.c'
)

$commonCxxFlags = "/nologo /c /std:c++20 /O2 /EHsc /MT /W1 /permissive- /Zc:__cplusplus " +
  "/DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN " +
  "/DMFG_UNLOCK_UNIVERSAL_CONFIG=1 /DMFG_AMPERE_KERNEL_IMAGE=0 /DMFG_AMPERE_NATIVE_CACHE=0 " +
  "/DMFG_AMPERE_EMBEDDED_KERNELS=0 /DMFG_UNLOCK_XESS=0 /DMFG_STANDALONE_XEMFG=0 " +
  "/I`"$PSScriptRoot`" /I`"$PSScriptRoot\third_party\minhook\include`" " +
  "/I`"$slInc`" /I`"$ngxInc`" /I`"$vkInc`""

$commonCFlags = "/nologo /c /O2 /MT /W1 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN " +
  "/I`"$PSScriptRoot\third_party\minhook\include`" /I`"$PSScriptRoot\third_party\minhook\src`""

$cmds = [System.Collections.Generic.List[string]]::new()
$cmds.Add("call `"$msvcEnv`" >nul")
$cmds.Add("ml64 /nologo /c /Fo`"$objDir\entry_detour_asm.obj`" `"$PSScriptRoot\entry_detour.asm`" || exit /b 1")
$cmds.Add("rc /nologo /fo`"$objDir\v1_2_core.res`" `"$PSScriptRoot\v1_2_core.rc`" || exit /b 1")

$objs = [System.Collections.Generic.List[string]]::new()
$objs.Add("`"$objDir\entry_detour_asm.obj`"")
$objs.Add("`"$objDir\v1_2_core.res`"")

foreach ($s in $cSources) {
  $full = Join-Path $PSScriptRoot $s
  $base = [System.IO.Path]::GetFileNameWithoutExtension($s)
  $obj = Join-Path $objDir "$base.obj"
  $objs.Add("`"$obj`"")
  $cmds.Add("cl $commonCFlags /Fo`"$obj`" `"$full`" || exit /b 1")
}

# Batch C++ compilation for speed via parallel /MP
$cppFull = ($cppSources | ForEach-Object { "`"$(Join-Path $PSScriptRoot $_)`"" }) -join ' '
$cmds.Add("cl $commonCxxFlags /MP /Fo`"$objDir\\`" $cppFull || exit /b 1")
foreach ($s in $cppSources) {
  $base = [System.IO.Path]::GetFileNameWithoutExtension($s)
  $objs.Add("`"" + (Join-Path $objDir "$base.obj") + "`"")
}

$outDll = Join-Path $PSScriptRoot 'RTX40MFGCore.dll'
$objList = $objs -join ' '
$cmds.Add("link /nologo /DLL /OUT:`"$outDll`" /DEF:`"$PSScriptRoot\exports.def`" /IMPLIB:`"$objDir\RTX40MFGCore.lib`" $objList bcrypt.lib dxgi.lib version.lib wintrust.lib crypt32.lib advapi32.lib user32.lib gdi32.lib || exit /b 1")

$batPath = Join-Path $objDir 'build_core.bat'
Set-Content -Path $batPath -Value ($cmds -join "`r`n") -Encoding Ascii
& cmd /c "`"$batPath`""
if ($LASTEXITCODE -ne 0) { throw "Build-Core failed with exit code $LASTEXITCODE" }

$bundled = Join-Path (Split-Path (Split-Path $PSScriptRoot)) 'RDR2VulkanFG\Ampere\RTX40MFGCore.dll'
New-Item -ItemType Directory -Path (Split-Path $bundled) -Force | Out-Null
Copy-Item $outDll $bundled -Force
Remove-Item $objDir -Recurse -Force
Write-Host "Built and staged RTX40MFGCore.dll (MFG-Unlocker v1.7.1) -> $bundled"
