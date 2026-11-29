# The renderer moved into RyGT (FEAT-RT-058)

The renderer's source (shadGT, branch `ryty-gpu`) is now in this repository, under `renderer/`, with
its whole history. CI builds it from there, at the same commit as the runtime and the launcher. This
page says what that changes for players, for working copies and for shadGT branches.

## Players: nothing to do

- **Nightlies keep their artifact name,** `ci-<commit>-renderer-<renderer commit>`. Both commits are now
  the same RyGT commit. Every launcher from 0.2.x on finds them by the `ci-<commit>` prefix, so
  installed launchers keep updating, with no bridge build.
- **An installed folder updates as usual.** Its `BUILD_INFO.txt` still names the shadGT commit it was
  built from; the next nightly is another commit, so it is offered. **Roll back** restores what the
  update replaced, as before.
- **The package is the same:** `libs\libSceVideoOut.prx` and the renderer's runtime libraries are in it,
  as they were.

## Working copies

- After pulling, fetch the renderer's submodules too:

  ```
  git submodule update --init --recursive
  ```

  They are under `renderer/externals/`; RyGT's own stay under `3rdparty/`.
- Build the renderer from `renderer/`, with the same options as in shadGT (its README), for example
  `cmake -S renderer -B renderer/Build/rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DSHADGT_RYTY_GPU=ON ...`.
  CI does it in `ci/build-windows.ps1 -Target Renderer`.
- Renderer work keeps the `SGT` ticket IDs and their count (`renderer/AGENTS.md`).

## shadGT branches and pull requests

A branch made in shadGT merges into RyGT. Git applies its changes to the moved files; new files need
directory-rename detection, so pass it on:

```
git fetch https://github.com/RyGT-Team/shadGT.git <branch>
git switch -c <branch> github/development
git -c merge.directoryRenames=true merge FETCH_HEAD
```

- Changes to existing files land in `renderer/...`, and files the branch adds land under `renderer/`
  too. Without `merge.directoryRenames=true`, git stops at each new file with a "file location"
  conflict (it suggests the right `renderer/` path; `git add` it to accept).
- This works for branches from any shadGT `ryty-gpu` commit, before or after `735800360` (shadGT
  #148), the commit the move starts from.
- Then open the pull request here, against `development`. An open shadGT pull request is moved this
  way and closed in shadGT with a link to the new one.

## shadGT after the move

- `ryty-gpu` takes no new changes; renderer changes are made here.
- shadGT's `ci-package.yml` still calls this repository's package workflows with its own commit as
  the renderer. Those runs now build nothing: the run summary says the renderer moved
  (`registry_ci.py`, `renderer_moved`), instead of the run failing. Remove that workflow from shadGT
  and point its README here, in one last shadGT commit that is not merged here (its README notice
  would land in `renderer/README.md`); then archive the shadGT repository on GitHub.
- A commit that lands on `ryty-gpu` anyway is brought over the same way: merge `ryty-gpu` here with
  `merge.directoryRenames=true`.

## Where things are now

| Was (shadGT) | Is (RyGT) |
|---|---|
| `src/`, `ryty_gpu/`, `externals/`, `tools/`, `CMakeLists.txt`, ... | `renderer/src/`, `renderer/ryty_gpu/`, `renderer/externals/`, ... |
| `AGENTS.md`, `README.md` | `renderer/AGENTS.md`, `renderer/README.md` |
| `.github/workflows/compile-check.yml` | the "Compile Vulkan renderer" job in `.github/workflows/pr-compile.yml` |
| RyGT's `renderer/README.md` (patch-series notes) | `renderer/PATCH-HISTORY.md` |
| `renderer/source.json` pinning shadGT `ryty-gpu` | `renderer/source.json` naming this repository's `renderer/` |
