# GT7 Hybrid HDR compatibility

Upstream RyGT (`9ee6c0a87`) uses native Vulkan presentation. On the test laptop in Auto display mode, the RTX 5090 Laptop rendered the game, but the Vulkan window did not expose HDR10 while the internal panel was driven through the integrated GPU. The change adds DXGI HDR10 presentation for that case. GT7 still renders on the selected Vulkan GPU.

The tables assume Windows HDR is on for the target display, GT7 HDR is enabled where indicated, and the necessary feature libraries are installed. GT7 selects the route automatically from normal graphics settings. When the window supports native Vulkan HDR10, the renderer keeps the native route regardless of whether the display mode is Auto or NVIDIA-only. Selection happens at game startup.

**Evidence.** “Race” and “Menu” refer to GT7 tests of this implementation. “Code” means the route was checked in source and the exact combination has no recorded game test. The upstream column describes the upstream code, with the original Auto HDR limitation also observed on the test laptop. FSR SR covers the launcher’s FSR 1 and FSR 3.1 choices. Game tests with FSR SR used FSR 3.1.

## Native Vulkan HDR10 available

This includes the test laptop in NVIDIA-only mode and a desktop whose discrete GPU exposes native Vulkan HDR10 on the target monitor. Presentation, SR and FG remain on the original Vulkan paths.

| Use case | Upstream behaviour | Updated behaviour | Evidence |
| --- | --- | --- | --- |
| HDR only | Vulkan HDR10 | Same Vulkan HDR10 | Menu |
| HDR + DLSS SR | Vulkan HDR10 + Vulkan DLSS SR via Streamline | Same; launcher forwards the selected SR quality | Menu |
| HDR + FSR SR | Vulkan HDR10 + Vulkan FSR SR | Same; launcher forwards the selected SR quality | Code |
| HDR + FSR FG | Vulkan HDR10 + FidelityFX Vulkan FG | Same | Code |
| HDR + DLSS FG / MFG | Vulkan HDR10 + Vulkan Streamline FG | Same; launcher forwards the selected multiplier | Code |
| HDR + DLSS SR + FSR FG | Vulkan DLSS SR via Streamline + FidelityFX Vulkan FG | Same | Code |
| HDR + DLSS SR + DLSS FG / MFG | SR and FG via Vulkan Streamline on the native HDR10 swapchain | Same; the selected Quality and multiplier reach the renderer | 2× and 3× menus on final build; 2× race on preceding build |
| HDR + FSR SR + FSR FG | Vulkan FSR SR + FidelityFX Vulkan FG | Same | Menu |
| HDR + FSR SR + DLSS FG / MFG | Vulkan FSR SR + Vulkan Streamline FG | Same | Code |

## Auto display mode without Vulkan HDR10

These rows describe a working Windows HDR10 output for which the selected Vulkan adapter lacks the required HDR10 surface format. The new route transfers the finished Vulkan image to DXGI. Under DLSS FG, the frame inputs are shared with D3D12, and Vulkan keeps SR on its own device.

| Use case | Upstream behaviour | Updated behaviour | Evidence |
| --- | --- | --- | --- |
| HDR only | Vulkan SDR | DXGI HDR10 on D3D11 | Menu |
| HDR + DLSS SR | Vulkan SDR + Vulkan DLSS SR via Streamline | DXGI HDR10 on D3D11 + the existing Vulkan Streamline SR path | Menu |
| HDR + FSR SR | Vulkan SDR + Vulkan FSR SR | DXGI HDR10 on D3D11 + Vulkan FSR SR | Menu |
| HDR + FSR FG | Vulkan SDR + FidelityFX Vulkan FG | Vulkan FidelityFX manual FG + DXGI HDR10 on D3D11 | Code |
| HDR + DLSS FG / MFG | Vulkan SDR + the native Vulkan Streamline FG path | DXGI HDR10 and FG/MFG via D3D12 Streamline | 2× menu; 2× race on the earlier Hybrid build |
| HDR + DLSS SR + FSR FG | Vulkan SDR + Vulkan Streamline SR + FidelityFX Vulkan FG | Vulkan Streamline SR + Vulkan FidelityFX manual FG + DXGI HDR10 on D3D11 | Menu |
| HDR + DLSS SR + DLSS FG / MFG | Vulkan SDR + both DLSS features via Vulkan Streamline | Vulkan DLSS SR via the bundled `ryGT_dlss.dll` NGX bridge + D3D12 Streamline FG/MFG and DXGI HDR10 | 2× race, 3× menu; 3× race on the preceding build |
| HDR + FSR SR + FSR FG | Vulkan SDR + Vulkan FSR SR and FG | Vulkan FSR SR and FidelityFX manual FG + DXGI HDR10 on D3D11 | Menu |
| HDR + FSR SR + DLSS FG / MFG | Vulkan SDR + Vulkan FSR SR + Vulkan Streamline FG | Vulkan FSR SR + D3D12 Streamline FG/MFG and DXGI HDR10 | 2× menu |

## SDR in either display mode

SDR still uses the original Vulkan renderer and its native swapchain. The HDR interop path is bypassed when HDR is disabled. The launcher’s SR quality and MFG multiplier forwarding fixes also apply to SDR.

| Use case | Upstream behaviour | Updated behaviour | Evidence |
| --- | --- | --- | --- |
| SDR only | Vulkan SDR | Same | Menu in Auto and NVIDIA-only |
| SDR + DLSS SR | Vulkan SDR + Vulkan DLSS SR | Same | Code |
| SDR + FSR SR | Vulkan SDR + Vulkan FSR SR | Same | Code |
| SDR + FSR FG | Vulkan SDR + FidelityFX Vulkan FG | Same | Code |
| SDR + DLSS FG / MFG | Vulkan SDR + Vulkan Streamline FG | Same | Earlier Auto menu check for 2× |
| SDR + DLSS SR + FSR FG | Vulkan DLSS SR + FidelityFX Vulkan FG | Same | Code |
| SDR + DLSS SR + DLSS FG / MFG | Vulkan Streamline SR and FG | Same | Earlier Auto menu check for 2× |
| SDR + FSR SR + FSR FG | Vulkan FSR SR and FG | Same | Code |
| SDR + FSR SR + DLSS FG / MFG | Vulkan FSR SR + Vulkan Streamline FG | Same | Code |

## Differences and fallback

- The upstream GT7 launcher and direct-launch defaults write older names for the SR quality and MFG multiplier; the renderer reads `SHADGT_UPSCALE_QUALITY` and `SHADGT_DLSSG_FRAMES`. The change aligns the names and preserves explicit environment overrides.
- In Hybrid HDR with NVIDIA FG, D3D12 Streamline owns presentation and generation. Vulkan DLSS SR uses the packaged NGX bridge and the same SR target-size setting. The bridge and Vulkan Streamline select their internal NGX preset differently. Image equivalence and performance parity between these backends have no comparative measurement.
- Hybrid DLSS FG follows the game’s existing pattern of flat depth and motion when scene inputs are unavailable, including menus. When scene inputs are ready, it passes the captured depth, motion and HUD-less color. A 2× menu test confirmed recovery across resize and swapchain recreation.
- The multiplier setting defaults to 2×. The 3× selector was verified in GT7 in Auto and NVIDIA-only. 4×–6× were verified in the Vulkan-to-D3D12 HDR10 probe. The exact maximum depends on the NVIDIA runtime and GPU. The Hybrid backend falls back to 2× when MFG is refused.
- If the Hybrid D3D12 backend fails to initialize on the Auto route, it tries D3D11 HDR10. That fallback retains HDR and can run SR, with DLSS FG unavailable on the D3D11 swapchain. A forced Streamline load failure confirmed D3D11 HDR10 presentation. If DXGI HDR cannot initialize, presentation returns to Vulkan.
- HDR off and an available native Vulkan HDR10 surface both leave Streamline on the native Vulkan path.

## Environment overrides

GT7 needs no Advanced mode entries or user-set environment variables. Set Windows HDR as desired and use the launcher's normal graphics controls. The launcher passes quality and multiplier internally.

The final build was tested with the HDR overrides unset. In Auto, GT7 selected DXGI HDR10 and passed the menu checks for HDR alone, SDR, FSR SR + FSR FG, DLSS SR alone, FSR SR + DLSS FG, and DLSS SR + DLSS FG at 2× and 3×. In NVIDIA-only, the same build selected native Vulkan HDR10 and confirmed DLSS Quality and both multipliers from the launcher. The 2× run recorded 803 presentations across 417 queries. The 3× run recorded 1,200 presentations across 420 queries. The preceding build also passed 45-second 2× races in both display modes.

| Optional override | Default and effect |
| --- | --- |
| `SHADGT_HYBRID_HDR` | Automatic for GT7. `0` disables the DXGI HDR fallback. `1` allows the fallback when its display and Vulkan checks pass. The earlier experimental name `RYGT_HYBRID_HDR` is read only when the current name is unset. |
| `SHADGT_HYBRID_DLSSG` | Automatic when DLSS FG is selected. `0` disables D3D12 FG selection and leaves D3D11 HDR10 available when native Vulkan HDR10 is absent. |
| `SHADGT_DLSSG_FRAMES`, `SHADGT_UPSCALE_QUALITY` | Normal graphics settings provide both values. Explicit values can override them for scripted runs. |
| `RYGT_HYBRID_HDR_ASYNC`, `RYGT_HYBRID_HDR_PACING` | D3D11 tuning. `ASYNC=0` uses synchronous presentation. `PACING=1` enables DXGI waitable-object pacing. |
| `RYGT_HYBRID_FG_HUD`, `RYGT_HYBRID_SL_PRESENT` | Experimental controls. `FG_HUD=0` disables Hybrid HUD-less capture. `SL_PRESENT=0` disables the Hybrid D3D11 notifications used by Vulkan Streamline SR. |
| `RYGT_HYBRID_HDR_DIAG` | `1` logs detailed Vulkan surface formats and DXGI outputs. |
