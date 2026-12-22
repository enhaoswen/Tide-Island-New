# Contributing to Tide Island

Contributions of all sizes are welcome: bug reports, testing, documentation, design feedback, and code.
This document explains how to get involved and what the project expects from changes.

## Project principles

Tide Island is meant to stay small and efficient. Changes are reviewed with these principles in mind:

- **Memory efficiency.** Avoid unnecessary allocations and copies. If memory can be saved, it should be,
  even a few KB.
- **Near-zero idle cost.** When the island is idle, it should do almost no work. Avoid adding polling, timers,
  or redraws to the idle path.
- **Minimal dependencies.** New libraries must be discussed in an issue before being added.
- **Respectful collaboration.** Keep discussions constructive and patient, especially with newcomers.

## Reporting bugs

[Open an issue](https://github.com/enhaoswen/Tide-Island-New/issues) and include as much of the following as
you can:

- GPU model and active backend (Vulkan or OpenGL ES)
- Compositor or window manager (e.g. Hyprland, Sway, niri)
- Expected behavior and actual behavior
- Steps to reproduce
- Relevant terminal output
- For memory issues: `report.txt` from the [RAM monitor](tools/README.md)

Partial reports are still useful. Submit what you have.

## Before writing code

For anything beyond a small fix, open an issue first and describe the proposed change. This lets us agree on
the approach before you invest time in an implementation.

Typos, broken links, and clear bug fixes can be submitted directly as a pull request.

## Development setup

```bash
git clone https://github.com/enhaoswen/Tide-Island-New.git
cd Tide-Island-New
cmake --preset debug-clang
cmake --build --preset debug-clang
./build/debug-clang/tide-island-new
```

To test a specific graphics backend:

```bash
TIDE_GFX_BACKEND=vulkan ./build/debug-clang/tide-island-new
TIDE_GFX_BACKEND=gles   ./build/debug-clang/tide-island-new
```

For changes that may affect memory usage, compare results from the [RAM monitor](tools/README.md) before and
after your change.

## Code style

Format your changes with the project's `.clang-format` before committing:

```bash
clang-format -i <changed files>
```

For anything clang-format doesn't cover, follow the conventions of the surrounding code.

## Pull requests

- Keep each PR to a single topic.
- Link the related issue, if there is one.
- The project has no automated tests yet. Build and run Tide Island with your change, and describe what you
  tested and on which setup.
- Fill in the PR template.

Reviewers may request changes before merging.

## AI-assisted contributions

AI tools may be used for small, well-scoped coding tasks. They should not be used to generate large parts of
the project or to make design decisions.

All AI-generated code must be reviewed, understood, and tested by the contributor before submission. You should
be able to explain any line you submit.
