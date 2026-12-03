# RDR2 Vulkan Frame Generation

Version 2.3NR source for Red Dead Redemption 2. DLSS-G uses Native Vulkan by default with an optional D3D12 bridge mode; XeSS FG uses a Vulkan/D3D12 bridge with optional NVIDIA RTX Tensor Core acceleration; DLSS 5 Neural Rendering controls are included in their own menu section.

[Downloads and installation package](https://www.nexusmods.com/reddeadredemption2/mods/10997)

## Requirements

Windows, Vulkan, in-game DLSS, a compatible NVIDIA RTX GPU, an ASI loader, and Hardware-accelerated GPU scheduling enabled. ScriptHookRDR2 is not required (optional camera features deactivate automatically when absent). FSR3 is currently disabled. AMD GPUs are not supported.

Extract the complete runtime package beside `RDR2.exe` with the game closed. Preserve your ASI loader and other mods. Remove an old `RDR2VulkanFGCamera.asi` if present. Source builds need the runtime files from the matching package.

## Controls

Insert opens the menu. Numpad `*` toggles frame generation. The menu key is configurable. Existing INI files retain their saved key.

DLSS-G uses Native Vulkan by default. `Use DX12 Bridge for DLSS-G` (`DLSSGBackend=Bridge`) selects the D3D12 presentation bridge on the next game launch. XeSS FG remains on its bridge path and supports optional Tensor Core acceleration on NVIDIA RTX GPUs. Multipliers depend on the provider and runtime-reported capacity.

`Restart FG / Apply changes` rebuilds generation resources for the active provider. Switching between Native and bridge presentation requires restarting the game.

## Source and validation

The current `src/`, `tests/` and `vendor/` files match the 2.3NR build source. The Nexus update checker and in-game changelog viewer are included. Runtime DLLs and compiled packages are distributed separately; building the ASI does not assemble a runtime installation.

[Build instructions](docs/BUILD.md) · [Architecture and current status](docs/MAINTAINER-NOTES.md) · [2.3NR changes](CHANGELOG-2.3NR.txt)

The FPS counter combines game-present and provider telemetry. An increased count alone does not prove uniform display cadence. Frame generation has GPU, memory and presentation overhead; performance varies by hardware, settings and provider.

## License

Original project code is MIT licensed. Third-party components retain their own terms; see `LICENSE.txt`, `ACKNOWLEDGEMENTS.txt`, `licenses/` and vendored notices.
