# nvtop (Finter AS fork) instructions

This is the public fork of Finter AS of [Syllo/nvtop](https://github.com/Syllo/nvtop) with a backend for NVIDIA Tegra.

- `master` is upstream, unchanged. `tegra-backend` is upstream plus our commits and is the default branch.
- The backend is `src/extract_gpuinfo_tegra.c` and its CMake option `TEGRA_SUPPORT`. Keep it one file plus wiring,
  in upstream's style, with its test in `tests/`, so that it can be offered upstream as it is. This file is not part of such an offer.
- It reads sysfs, debugfs, and `/proc` only (no NVML). It shows no value that the board does not report: no GPU load per process, and power and
  GPU memory per process only as root.
- Build for arm64 in a container, not on a board. Run each new build on the lab board first, as an ordinary user, before it goes to another board.
- nvtop is under GPL-3.0; whoever gets a binary from here is entitled to its source.
- Follow [Workspaces and names](https://github.com/fintermobilityas/company/blob/main/AGENTS.md#workspaces-and-names) for naming branches, commits, and pull requests.

## Worktrees and cleanup

Follow [Task cleanup](https://github.com/fintermobilityas/company/blob/main/AGENTS.md#task-cleanup) in the company instructions.

- Task worktrees: `../nvtop-wt/<task>` beside the checkout.
- Build output: `build/`, `cmake-build-*/`.
