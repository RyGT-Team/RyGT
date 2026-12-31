# Experimental fixed 540p scenes

This is an opt-in experiment (patch 0088), not general resolution-preset or upscaler support. It does not change launcher defaults. (The lower-resolution composition of patch 0089, SHADGT_LOW_RES_COMPOSITION, went with PERF-SGT-592.) Use only the verified GT Sport executable and Native renderer; the helper refuses unsupported allocation signatures.

With Python3 installed, from the source checkout:

```powershell
python renderer/tools/run-experimental-540p.py "<portable-game-folder>" --verify-only
python renderer/tools/run-experimental-540p.py "<portable-game-folder>"
```

Close the game before changing the configuration. The helper sets startup-only SHADGT_PATCH edits for three verified scene allocation sites; it does not modify the executable on disk. It enables the previously validated fragment descriptor and bounded compute-prefix improvements. Rejected material/full-range compute/expanded-prefix experiments stay off. Exit and start normally to leave the test configuration.

Patch0088 uses SHADGT_EXPERIMENTAL_SCENE_VIEWPORT=1 to match the game's scoped scene viewport to960x540 while preserving1920x1080 output. A six-byte signature-checked hook preserves the original SysV argument list and adjusts only the verified target-size combination. In both prepared and recorder bindings, final composition resolves its locally copied sampled descriptor against a matching already-rendered960x540 target. Guest descriptors and registry identity are not rewritten. Preparing workers defer if the preceding target is not yet registered.

GPU dumps independently confirmed960x540 color, depth, motion and history, with1920x1080 output in the tested race. The user also checked3D showroom, Brand Central UI and return-to-track rendering. Existing AMD material defects are outside this change. Only this fixed resolution pair and the tested executable are validated; arbitrary presets, other game versions, DLSS/FSR integration and other GPUs are not claimed.

The candidate passed2893 import checks and the native image self-test. Runtime validation is limited to the tested workload; the standalone self-test does not exercise every experimental branch. The public patch excludes GPU timing instrumentation, texture-pointer tracing and failed shader-specialization changes.
