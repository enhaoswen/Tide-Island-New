# Live RAM Monitor

A small tool for watching how much memory Tide Island uses while it runs, and finding out where that memory goes.

We built it because we care about keeping Tide Island light, and we'd rather show you real numbers from your own
machine than make promises in a README.

## Quick start

You'll need **Python 3.10 or newer**.

```sh
python3 tools/memory_monitor.py -- ./build/release-gcc/Tide-Island
```

Everything after `--` is the command used to launch Tide Island, so you can point it at any build.

When you're done, press `q` (or `Ctrl+C`). The monitor stops and saves a full report
([see below](#where-the-results-go)).

## What you'll see

The dashboard updates every second and shows:

- **Current memory usage** as RSS, PSS, and USS ([what these mean](#understanding-the-numbers))
- **Peak usage**: the highest point reached during the run
- **A history graph** of usage over time
- **A breakdown by source**: which libraries, files, and regions the memory belongs to

### Controls

| Key              | Action                                   |
|------------------|------------------------------------------|
| `r` / `p` / `u`  | Sort by RSS, PSS, or USS                 |
| `↑` / `↓`        | Select a memory source                   |
| `Enter`          | Show the files mapped by that source     |
| `q` / `Ctrl+C`   | Stop and save the report                 |

### Options

| Option            | What it does                                              |
|-------------------|-----------------------------------------------------------|
| `--interval <s>`  | Seconds between updates (default: `1`)                    |
| `--plain`         | Plain text output instead of the dashboard (handy for logs or SSH) |
| `--deep`          | Also record heap allocations with Heaptrack ([see below](#deep-analysis)) |

For example, to update every two seconds:

```sh
python3 tools/memory_monitor.py --interval 2 -- ./build/release-gcc/Tide-Island
```

## Deep analysis

The normal mode tells you **how much** memory is used. Deep mode helps you find out **which code** allocated it.

```sh
python3 tools/memory_monitor.py --deep -- ./build/release-gcc/Tide-Island
```

It uses [Heaptrack](https://github.com/KDE/heaptrack) to record heap allocations, then shows which parts of the code
were holding memory at the heap's peak.

Before you start:

- Install `heaptrack` and `heaptrack_print` (usually both come in your distro's `heaptrack` package).
- Build with debug symbols (`RelWithDebInfo`). Without them, the results show raw addresses instead of function
  names, which aren't much use.

> [!NOTE]
> Deep mode adds noticeable RAM and CPU overhead of its own. Use **normal mode to measure** memory usage, and
> **deep mode to investigate** where it comes from. Numbers taken in deep mode won't reflect normal usage.

## Where the results go

Each run saves its report in its own folder:

```
build/memory-monitor/<timestamp>-<monitor-pid>/
```

| File               | Contents                                  |
|--------------------|-------------------------------------------|
| `report.txt`       | Readable summary: usage and memory sources |
| `summary.json`     | The same results, as JSON                 |
| `samples.csv`      | Memory usage over time                    |
| `categories.csv`   | Memory usage by category                  |
| `application.log`  | Everything Tide Island printed during the run |

Deep mode also saves the Heaptrack data in the same folder.

If you're reporting a memory problem, attaching `report.txt` (and `samples.csv` if the problem builds up over time)
helps a lot.

## Understanding the numbers

Linux reports memory in a few different ways, because some memory, like shared libraries, is used by several
processes at once.

| Metric  | What it counts | When it's useful |
|---------|----------------|------------------|
| **RSS** | All RAM the process is using, including memory shared with other processes | The number most tools show; tends to overstate |
| **PSS** | Like RSS, but shared memory is split fairly between the processes that share it | The fairest "how much does this cost my system" number |
| **USS** | Only memory that belongs to this process alone | How much RAM you'd get back if you closed it |

### What this tool doesn't measure

It only looks at the Tide Island process itself. It does **not** include:

- GPU memory (VRAM)
- Memory used by your compositor (e.g. Hyprland)
- Driver memory that lives outside the process

### A few things that are easy to misread

- **Don't add Heaptrack results to RSS.** They measure different things and overlap, so the sum means nothing.
- **High usage is not the same as a leak.** A leak shows up as memory that keeps climbing over time and never comes
  back down. Check the history graph or `samples.csv` for that pattern before drawing conclusions.