# nvtop (Finter fork) instructions

This is Finter's public fork of [Syllo/nvtop](https://github.com/Syllo/nvtop) with a backend for NVIDIA Tegra.

- `master` is upstream, unchanged. `tegra-backend` is upstream plus our commits and is the default branch.
- The backend is `src/extract_gpuinfo_tegra.c` and its CMake option `TEGRA_SUPPORT`. Keep it one file plus wiring,
  in upstream's style, with its test in `tests/`, so that it can be offered upstream as it is. This file is not part of such an offer.
- It reads sysfs only. It shows no value that the board does not report: no GPU load per process, and power and
  GPU memory per process only as root.
- Build for arm64 in a container, never on a board. Try a build on the lab board first, as an ordinary user.
- nvtop is under GPL-3.0; whoever gets a binary from here is entitled to its source.
- No assistant, tool or vendor names in branch, commit or pull request text.

## Worktrees and cleanup

Follow [Task cleanup](https://github.com/fintermobilityas/company/blob/main/AGENTS.md#task-cleanup) in the company instructions. An agent always cleans up after itself: a task is not complete while its worktree, its build output or a process that it started remains.

- Make a task worktree from a freshly fetched default branch in `../nvtop-wt/<task>` beside the checkout, unless this file names another place. Do not change the shared checkout, and do not put a worktree in a scratchpad, `/tmp` or `/var/tmp`.
- When the pull request merges, or the task ends without one, remove the worktree with `git worktree remove` (without `--force`), its build output (`build/`, `cmake-build-*/`) and the local branch, in the same run. First check that the work is merged or pushed and that no build, app or check still uses it.
- Before you hand back, run `git worktree list` and `git worktree prune`, and remove each of your worktrees that is done.
- Stop each process that you started: a dev server, a browser, a test container or a local service.
- Ask the person before you delete anything that holds data, such as a database volume or a cache with real data.
