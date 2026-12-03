param(
  [string]$ZigPath=(Join-Path $PSScriptRoot '..\..\work\toolchain\ziglang\zig.exe'),
  [string]$DependencyRoot=(Join-Path $PSScriptRoot '..\..\work'),
  [switch]$RunChecks,
  [switch]$OfflineSourceSnapshot,
  [switch]$TraceFPS
)
$ErrorActionPreference='Stop'
if(!(Test-Path -LiteralPath $ZigPath)){throw 'Zig 0.16.0 not found. Pass -ZigPath with the path to zig.exe.'}
$deps=@(
  @{Name='Detours';Url='https://github.com/microsoft/Detours.git';Commit='1dbd4ea281d73d478aa8d09a8b83fbd265f715f7'},
  @{Name='Vulkan-Headers';Url='https://github.com/KhronosGroup/Vulkan-Headers.git';Commit='c46850864f4661461b0f6cb9922c058ffea4915e'}

)
New-Item -ItemType Directory -Force $DependencyRoot | Out-Null
foreach($dep in $deps){
  $depPath=Join-Path $DependencyRoot $dep.Name
  if($OfflineSourceSnapshot -and !(Test-Path (Join-Path $depPath '.git'))){
    if(!(Test-Path $depPath -PathType Container)){throw "Missing offline dependency: $depPath"}
    Write-Warning "Using local source snapshot without commit metadata: $depPath"
    continue
  }
  if(!(Test-Path -LiteralPath $depPath)){
    & git clone --filter=blob:none --no-checkout $dep.Url $depPath
    if($LASTEXITCODE -ne 0){throw "Dependency download failed: $($dep.Name)"}
    & git -C $depPath checkout --detach $dep.Commit
    if($LASTEXITCODE -ne 0){throw "Pinned checkout failed: $($dep.Name)"}
  }
  $head=(& git -C $depPath rev-parse HEAD).Trim()
  if($head -ne $dep.Commit){throw "Dependency revision differs; existing checkout preserved: $depPath"}
}
$buildRoot=Join-Path $DependencyRoot 'rdr2-fg-0.83-build'
New-Item -ItemType Directory -Force $buildRoot | Out-Null
$flags=@('c++','-std=c++17','-O2','-march=x86_64',"-ffile-prefix-map=$PSScriptRoot=.","-ffile-prefix-map=$DependencyRoot=dependencies",'-fms-extensions','-Wno-macro-redefined','-Wno-nullability-completeness',
  '-DVK_NO_PROTOTYPES','-DWIN32_LEAN_AND_MEAN','-DNOMINMAX','-DDETOURS_X64',
  "-I$(Join-Path $DependencyRoot 'Vulkan-Headers/include')",
  "-I$(Join-Path $DependencyRoot 'Streamline-2.14.1/include')",
  "-I$(Join-Path $DependencyRoot 'Detours/src')","-I$(Join-Path $PSScriptRoot 'src')")
$flags+=@("-I$(Join-Path $PSScriptRoot 'vendor/imgui')","-I$(Join-Path $PSScriptRoot 'vendor')")
if($TraceFPS){$flags+='-DFGVK_FPS_TRACE=1'}
# These regression cases are constexpr/static_assert checks. Compile them on
# every build without executing a test binary or launching the game.
& $ZigPath @flags '-c' (Join-Path $PSScriptRoot 'tests/frame_history.cpp') '-o' (Join-Path $buildRoot 'frame_history.obj') *> (Join-Path $buildRoot 'frame-history-check.log')
if($LASTEXITCODE -ne 0){Get-Content -LiteralPath (Join-Path $buildRoot 'frame-history-check.log') -Tail 25;throw 'Frame history regression checks failed.'}
& $ZigPath @flags '-c' (Join-Path $PSScriptRoot 'tests/xess_queues.cpp') '-o' (Join-Path $buildRoot 'xess_queues.obj') *> (Join-Path $buildRoot 'xess-queues-check.log')
if($LASTEXITCODE -ne 0){Get-Content -LiteralPath (Join-Path $buildRoot 'xess-queues-check.log') -Tail 25;throw 'XeSS queue regression checks failed.'}
& $ZigPath @flags '-c' (Join-Path $PSScriptRoot 'tests/gpu_guard.cpp') '-o' (Join-Path $buildRoot 'gpu_guard.obj') *> (Join-Path $buildRoot 'gpu-guard-check.log')
if($LASTEXITCODE -ne 0){Get-Content -LiteralPath (Join-Path $buildRoot 'gpu-guard-check.log') -Tail 20;throw 'GPU vendor guard regression checks failed.'}
& $ZigPath @flags '-c' (Join-Path $PSScriptRoot 'tests/bridge_recreation.cpp') '-o' (Join-Path $buildRoot 'bridge_recreation.obj') *> (Join-Path $buildRoot 'bridge-recreation-check.log')
if($LASTEXITCODE -ne 0){Get-Content -LiteralPath (Join-Path $buildRoot 'bridge-recreation-check.log') -Tail 25;throw 'Bridge format/lifecycle checks failed.'}
& $ZigPath @flags (Join-Path $PSScriptRoot 'tests/dynamic_fg.cpp') '-o' (Join-Path $buildRoot 'dynamic_fg_check.exe') *> (Join-Path $buildRoot 'dynamic-fg-check.log')
if($LASTEXITCODE -ne 0){Get-Content -LiteralPath (Join-Path $buildRoot 'dynamic-fg-check.log') -Tail 25;throw 'Dynamic FG test compile failed.'}
& (Join-Path $buildRoot 'dynamic_fg_check.exe')
if($LASTEXITCODE -ne 0){throw 'Dynamic FG runtime assertions failed.'}
$src=@('dllmain.cpp','log.cpp','config.cpp','vkhooks.cpp','slboot.cpp','inputs.cpp','render_reprojection.cpp','input_capture.cpp','ngx_capture.cpp','ngx_capture.S','ampere_boot.cpp','turing_unlock.cpp','gpu_guard.cpp','rdr_camera.cpp','menu.cpp','hud_capture.cpp','native_hud.cpp','hud_mask.cpp','performance_probe.cpp','fg_preset.cpp','camera_scan.cpp','frame_probe.cpp','ffx_upscaler.cpp','ngx_trace.cpp','ngx_standin.cpp','fsr_native.cpp','anr_provider.cpp','dlss_nr.cpp') | ForEach-Object {Join-Path $PSScriptRoot "src/$_"}
& $ZigPath @flags '-c' (Join-Path $PSScriptRoot 'tests/bridge_results.cpp') '-o' (Join-Path $buildRoot 'bridge_results.obj') *> (Join-Path $buildRoot 'bridge-results-check.log')
if($LASTEXITCODE -ne 0){Get-Content -LiteralPath (Join-Path $buildRoot 'bridge-results-check.log') -Tail 20;throw 'SL warning/error classification regression failed.'}
$src+=@('imgui.cpp','imgui_draw.cpp','imgui_tables.cpp','imgui_widgets.cpp','imgui_impl_win32.cpp','imgui_impl_dx11.cpp') | ForEach-Object {Join-Path $PSScriptRoot "vendor/imgui/$_"}
$src=$src | Where-Object {$_ -notlike '*imgui_impl_dx11.cpp'}
$src+=@(Join-Path $PSScriptRoot 'src/menu_vulkan.cpp'),(Join-Path $PSScriptRoot 'vendor/imgui/imgui_impl_vulkan.cpp')
$detours=@('detours.cpp','disasm.cpp','modules.cpp','image.cpp','creatwth.cpp') | ForEach-Object {Join-Path $DependencyRoot "Detours/src/$_"}
$binary=Join-Path $buildRoot 'RDR2VulkanFG.asi'
$log=Join-Path $buildRoot 'build.log'
$src+=@(Join-Path $PSScriptRoot 'src/update_check.cpp'),(Join-Path $PSScriptRoot 'vendor/xemfg-reference/host_unlock.cpp')
$src+=@('xess_bridge_device','dlssg_bridge_runtime','xess_bridge_runtime','xess_output_pacing','xess_bridge_plan','xess_bridge_snapshot','xess_bridge_handoff','xess_provider','camera_frame','experiment_metrics','core_diagnostics') | ForEach-Object {Join-Path $PSScriptRoot "src/$_.cpp"}
$buildArgs=$flags+@('-shared')+$src+$detours+@((Join-Path $PSScriptRoot 'vendor/d3dcompiler.lib'),'-o',$binary,'-lbcrypt','-lcfgmgr32','-luser32','-ladvapi32','-ld3d11','-lgdi32','-ldwmapi','-lcomctl32','-limm32','-lwinhttp','-lshell32','-lole32','-lversion','-Wl,--dynamicbase','-Wl,--nxcompat')
& $ZigPath @buildArgs *> $log
if($LASTEXITCODE -ne 0){Get-Content -LiteralPath $log -Tail 30;throw 'ASI build failed.'}
$diagnosticBinary=Join-Path $buildRoot 'RDR2VulkanFGDiagnostics.dll'
& $ZigPath c++ -std=c++17 -O2 -march=x86_64 -shared -DFGVK_COLLECTOR_DLL -DWIN32_LEAN_AND_MEAN "-I$(Join-Path $PSScriptRoot 'src')" (Join-Path $PSScriptRoot 'src/tools/fgvk-stack.cpp') -o $diagnosticBinary -ldbghelp -lshell32 *> (Join-Path $buildRoot 'diagnostics-helper-build.log')
if($LASTEXITCODE -ne 0){Get-Content (Join-Path $buildRoot 'diagnostics-helper-build.log') -Tail 25;throw 'Diagnostic collector build failed.'}
New-Item -ItemType Directory -Path (Join-Path $PSScriptRoot 'RDR2VulkanFG') -Force | Out-Null
Copy-Item -LiteralPath $diagnosticBinary -Destination (Join-Path $PSScriptRoot 'RDR2VulkanFG/RDR2VulkanFGDiagnostics.dll') -Force
New-Item -ItemType Directory -Path (Join-Path $buildRoot 'RDR2VulkanFG') -Force | Out-Null
Copy-Item -LiteralPath $diagnosticBinary -Destination (Join-Path $buildRoot 'RDR2VulkanFG/RDR2VulkanFGDiagnostics.dll') -Force
$dlssNrBridge=Join-Path $buildRoot 'nvngx.dll_fgvk.dll'
& $ZigPath c++ -std=c++17 -O2 -march=x86_64 -fno-optimize-sibling-calls -shared -DWIN32_LEAN_AND_MEAN (Join-Path $PSScriptRoot 'src/tools/dlss_nr_bridge.cpp') -o $dlssNrBridge -lkernel32 '-Wl,--dynamicbase' '-Wl,--nxcompat' *> (Join-Path $buildRoot 'dlssnr-bridge-build.log')
if($LASTEXITCODE -ne 0){Get-Content (Join-Path $buildRoot 'dlssnr-bridge-build.log') -Tail 25;throw 'DLSS-NR bridge build failed.'}
New-Item -ItemType Directory -Path (Join-Path $PSScriptRoot 'RDR2VulkanFG/DLSSNR') -Force | Out-Null
Copy-Item -LiteralPath $dlssNrBridge -Destination (Join-Path $PSScriptRoot 'RDR2VulkanFG/DLSSNR/nvngx.dll_fgvk.dll') -Force
New-Item -ItemType Directory -Path (Join-Path $buildRoot 'RDR2VulkanFG/DLSSNR') -Force | Out-Null
Copy-Item -LiteralPath $dlssNrBridge -Destination (Join-Path $buildRoot 'RDR2VulkanFG/DLSSNR/nvngx.dll_fgvk.dll') -Force
if($RunChecks){
  & python (Join-Path $PSScriptRoot 'tests/cutscene_gate.py') --zig $ZigPath --output (Join-Path $buildRoot 'cutscene-gate-fixture')
  if($LASTEXITCODE -ne 0){throw 'Production cutscene gate regression failed.'}
  & python (Join-Path $PSScriptRoot 'tests/run_present_markers_fixture.py') --zig $ZigPath --deps $DependencyRoot --build-dir (Join-Path $buildRoot 'present-markers-fixture')
  if($LASTEXITCODE -ne 0){throw 'Production Reflex present marker regression failed.'}
  foreach($test in @('anr_pacing','dlss_nr_config','upscale_scale','native_hud_history','fsr2_abi','resource_state','fps_cap','native_restart','frame_association','runtime_errors','menu_preview','camera_reprojection','xess_history','fsr_color_space','fg_state','message_input','contracts','capture_abi','fps_meter','update_manifest','swapchain_lock','menu_startup','diagnostics','present_compat','present_route','latency_imports','vulkan_owner')){
    $exe=Join-Path $buildRoot "$test.exe"
    $argsTest=$flags+@(Join-Path $PSScriptRoot "tests/$test.cpp")
    if($test -eq 'capture_abi'){$argsTest+=@(Join-Path $PSScriptRoot 'src/ngx_capture.S')}
    if($test -eq 'diagnostics'){$argsTest+=@(Join-Path $PSScriptRoot 'src/log.cpp'),'-lversion'}
    if($test -eq 'message_input'){$argsTest+=@('-lbcrypt','-luser32')}
    $argsTest+=@('-o',$exe)
    & $ZigPath @argsTest *> (Join-Path $buildRoot "$test-build.log")
    if($LASTEXITCODE -ne 0){throw "Check build failed: $test"}
    & $exe
    if($LASTEXITCODE -ne 0){throw "Check failed: $test"}
  }
  $fatalRoot=Join-Path $buildRoot 'fatal-exception-check'
  New-Item -ItemType Directory -Path (Join-Path $fatalRoot 'RDR2VulkanFG') -Force | Out-Null
  Copy-Item -LiteralPath $diagnosticBinary -Destination (Join-Path $fatalRoot 'RDR2VulkanFG/RDR2VulkanFGDiagnostics.dll') -Force
  $fatalExe=Join-Path $fatalRoot 'diagnostic_crash.exe'
  & $ZigPath @flags (Join-Path $PSScriptRoot 'tests/diagnostic_crash.cpp') (Join-Path $PSScriptRoot 'src/log.cpp') -lversion -o $fatalExe *> (Join-Path $buildRoot 'fatal-check-build.log')
  if($LASTEXITCODE -ne 0){throw 'Fatal diagnostic fixture build failed.'}
  $fixtureProcess=Start-Process -FilePath $fatalExe -WindowStyle Hidden -PassThru
  if(!$fixtureProcess.WaitForExit(10000)){Stop-Process -Id $fixtureProcess.Id;throw 'Fatal fixture exceeded its timeout.'}
  $fixtureLog=Join-Path $fatalRoot 'RDR2VulkanFG.log'
  $record=''
  for($attempt=0;$attempt -lt 100;$attempt++){
    $record=Get-Content -LiteralPath $fixtureLog -Raw
    if($record -match 'process exit code=0xc06d007f'){break}
    Start-Sleep -Milliseconds 100
  }
  if($record -notmatch 'DLL=fatal-fixture.dll function=FatalMissingExport WindowsError=127' -or $record -notmatch 'threads dumped' -or $record -notmatch 'process exit code=0xc06d007f'){throw 'Fatal delay-load failure did not reach the unified log.'}
  $unexpected=Get-ChildItem -LiteralPath $fatalRoot -File | Where-Object {$_.Name -match '\.dmp$|\.stacks\.log$|\.exceptions\.log$'}
  if($unexpected){throw 'Diagnostic fixture generated separate diagnostic files.'}
  Write-Host 'Unhandled delay-load crash: missing DLL/export, external stacks and actual process exit captured in one log: PASS'
  $fixtureProcess=Start-Process -FilePath $fatalExe -ArgumentList '--fastfail' -WindowStyle Hidden -PassThru
  if(!$fixtureProcess.WaitForExit(10000)){Stop-Process -Id $fixtureProcess.Id;throw 'Fail-fast fixture exceeded its timeout.'}
  for($attempt=0;$attempt -lt 100;$attempt++){$record=Get-Content -LiteralPath $fixtureLog -Raw;if($record -match 'process exit code=0xc0000409'){break};Start-Sleep -Milliseconds 100}
  if($record -notmatch 'DEBUG EXCEPTION code=0xc0000409' -or $record -notmatch 'subcode=7' -or $record -notmatch 'threads dumped' -or $record -notmatch 'process exit code=0xc0000409'){throw 'Actual fail-fast context was not captured.'}
  Write-Host 'Actual __fastfail(7): final fault context, thread stacks and 0xC0000409 exit captured externally: PASS'
}
Copy-Item -LiteralPath $binary -Destination (Join-Path $PSScriptRoot 'RDR2VulkanFG.asi') -Force
# Sampled camera registration is owned by the main ASI in 0.80.
# Do not build or ship a second camera ASI.
Get-FileHash -LiteralPath $binary -Algorithm SHA256 | Select-Object Hash,Path
Write-Host 'Build complete. Compilation does not replace runtime validation.'



