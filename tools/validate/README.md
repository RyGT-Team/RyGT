# Checking a build's use of Vulkan

Two checks anyone can run on their own PC. They find **wrong use of Vulkan**, which can work on one card
and hang or draw garbage on another. A clean result does not show that a build is stable.

Your card decides what gets checked: an RX 6000, an RX 9000, a GTX 10 and an RTX 40 take different paths
through the renderer. A result from a card nobody else has tried is worth the most.

## 1. `check-vulkan.ps1`: play with the checker on

You need:

- a build that starts the game from its launcher, with your own game set up;
- the [Vulkan SDK](https://vulkan.lunarg.com/) (it has the checker, the "validation layer").

Close the launcher and the game (the launcher may stay open after a run), open PowerShell in this folder and run:

```powershell
powershell -ExecutionPolicy Bypass -File .\check-vulkan.ps1 -Build "D:\RyGT" -Game gt7
```

`-Game gts` is GT Sport. The game starts by itself. It is slow, and the first time it builds all its shaders.
Open a few menus, load a race, drive for a minute or two, then close the game. The report appears in the
window and is saved with the full log; paste it into the pull request or issue.

- **New** messages are the interesting ones. Known ones are listed apart, from `known-messages.txt`.
- It changes no settings. It keeps its shaders in stores with `vkcheck` in their name, which you can delete.
  The game saves as it always does, and small cache files in `shaders` may be updated.
- If the checker itself crashes (seen on cards that can't use bindless mode), add `-NoPush`.
- For the card and driver in the report, set the launcher's log level to Info.
- `-Log <file>` only sorts a log made before.

## 2. `check-shaders.py`: compare the shaders with the cards' limits

Reads the shaders a build has already made. No game and no graphics card needed, and it takes seconds to
a few minutes. It needs Python 3.14, or an older one with `python -m pip install zstandard`.

```powershell
python .\check-shaders.py "D:\RyGT"
python .\check-shaders.py "D:\RyGT" --only vkcheck
```

- The shaders are the ones made for the card the build ran on. Those of an NVIDIA card don't show an AMD
  card's mistakes.
- `--card pascal` also lists what NVIDIA cards before the RTX 20 series have no support for. Use it with a
  build that ran with `SHADGT_SIMULATE_GPU=pascal`; other stores use these features on purpose.
- `--val` also runs the SDK's `spirv-val` on every shader, which is slow.

## When a message is fixed

Take its line out of `known-messages.txt` in the same pull request, so that it counts as new if it comes back.
