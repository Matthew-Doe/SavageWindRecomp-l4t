# Contributing

This is the Switch version of [Savage Wind Recomp](https://github.com/Revivedx/SavageWindRecomp), called upstream below. It works together with [Landfall](https://github.com/Matthew-Doe/landfall-l4t).

| You have | It goes to |
| --- | --- |
| A problem on the Switch | [Landfall's issues](https://github.com/Matthew-Doe/landfall-l4t/issues) |
| A problem on a PC | upstream, with upstream's own version |
| A change only the Switch needs: Landfall mode, AArch64, the tools that build and copy the game library | a pull request here |
| A change that also helps on a PC | upstream first, by [upstream's rules](https://github.com/Revivedx/SavageWindRecomp/blob/main/CONTRIBUTING.md). Then we take it from there |

Never send a Switch problem to upstream. They don't make this version.

## No game files

Upstream's hard rule applies here too. None of this may be in a commit, an issue or a pull request:

- the game in any form, keys, firmware
- extracted files (`extracted/`), generated code (`generated/`), a built `swgame.so`, the game's fonts, textures, models, shaders, music or text
- links to any of these, or instructions for dumping or decrypting them
- code, headers or documentation from decompilation projects
- saves, logs and recordings, in commits

## Taking changes from upstream

**What to take from**

- Only from upstream's `test` or `main` branch. Code in someone's open pull request or fork is not upstream's yet: wait until it is merged, or ask its author.
- Fixes and speed-ups in the parts the Switch uses: the recompiler (`tools/`), the CPU, kernel, services, sound, input and saves in `runtime/`.
- Leave out what the Switch does not use: the Vulkan renderer, DLSS, FSR, XeSS and ray tracing, Windows and macOS code, the updater, and `.github/`. An exception is a small shared fix that would otherwise make later updates harder.
- Never take a compiler profile (`*.profdata`). It belongs to one processor and one compiler.

**How to take it**

1. Start a branch for this one upstream change. Don't mix it with changes of our own.
2. A whole commit: `git cherry-pick -x COMMIT`. This keeps the author and names the source. Never put someone else's work in under your own name.
3. A part of a commit: make a new commit that says `From upstream COMMIT by AUTHOR`, and what you left out and why. Add `Co-authored-by:` with the name and address from the original commit.
4. Everything since the last time: `git merge` upstream's `test`. Don't rebase, and don't squash: the next merge needs the shared history. The version we started from is `072b4ad`.
5. When there is a conflict, keep what Landfall needs. Look above all at `landfall_observe` and `landfall_forbidden_call` in `runtime/dispatch.c`, at pausing and preemption in `runtime/kernel.c`, and at every place that asks `landfall_graphics_active()`.

**What to check**

- **Licence.** New code in `third_party/`, or code that names another project: is its licence compatible with MIT, and is its text there? Then add it to `docs/third-party.md` here and to `package/THIRD_PARTY.md` in Landfall.
- **Game data.** Upstream has a few lists of places in the game's code and short patches. Take them unchanged with the change that needs them. Don't add any of our own to a commit from upstream.
- **Privacy and network.** Anything new that downloads, uploads or reports something stays off on the Switch.
- **The game library's id.** It changes with every edit to the generator's files, even to a comment, with its flags, and with a few headers (`GAMELIB_SRCS` in the `Makefile`). Compare `make ARCH=aarch64 switch-build-info` before and after. If it changed, every player has to build the game again: say so in the pull request, and collect such changes for one release.
- **Tests.** Without game files, on a PC: `test-landfall` below, the test of whatever else you touched, and for the generator `test_layout.py`, `test_locals.py`, `test_simd.py`, `test_cache_lift.py` and `test_dispatch_cache.py` in `tools/`. They need the Python modules lz4, capstone and unicorn.

  ```sh
  make ARCH=aarch64 LANDFALL_DIR=/path/to/landfall-l4t B=build/landfall-host-tests test-landfall
  ```

- **On the Switch.** The same save and the same place, before and after: picture, sound, input, saving, a clean end. For a speed-up, compare the frame times of at least two runs each. Upstream's numbers come from PCs and say little about the Switch. Leave out what brings nothing here.

## Changes of our own

- One change per commit, with its tests. Each commit builds.
- Match the code around it. Comments say why, not what.
- PC behaviour stays as it is upstream, unless the change is about the Switch. That keeps later merges small.
- If a change needs a matching one in Landfall, link the two pull requests. They go into the same release.
- No personal paths, addresses or names in code, comments or commit messages.

Upstream's guide has an overview of the [project layout](https://github.com/Revivedx/SavageWindRecomp/blob/main/CONTRIBUTING.md#project-layout). By contributing you agree that your work is under the [MIT licence](LICENSE).
