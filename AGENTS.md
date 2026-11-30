# nvtop (Finter copy) instructions

This is a private copy of [Syllo/nvtop](https://github.com/Syllo/nvtop) with a backend for NVIDIA Tegra. Read the
[company instructions](https://github.com/fintermobilityas/company/blob/main/AGENTS.md).

- `master` is upstream, unchanged. `tegra-backend` is upstream plus our commits and is the default branch.
- The backend is `src/extract_gpuinfo_tegra.c` and its CMake option `TEGRA_SUPPORT`. Keep it one file plus wiring,
  in upstream's style, so that it can be offered upstream as it is. This file is not part of such an offer.
- It reads sysfs only. It shows no value that the board does not report: no GPU load per process, no encode or
  decode load, and GPU memory per process only as root.
- Build for arm64 in a container, never on a board. Try a build on the lab board first, as an ordinary user.
- nvtop is under GPL-3.0; whoever gets a binary from here is entitled to its source.
- No assistant, tool or vendor names in branch, commit or pull request text.
