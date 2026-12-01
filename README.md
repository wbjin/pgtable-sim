# pgtable-sim

`pgtable-sim` is a simulation tool I built for studying the IOMMU and DMA APIs.
It contains a C++ simulation tool that implements the `iommu_map` and
`iommu_unmap` APIs as well as higher level DMA APIs such as `dma_map_pages` and
`dma_unmap_pages`. There is an implementation of the physical page frame buddy
allocator (`alloc_pages`, `__free_pages`) as well as the IOVA allocator
(`allocate`, `release`).

The purpose of this tool is to study how IOMMU mapping workloads affect the
underlying multilevel page table (radix-tree) state and to illustrate the
importance of understanding how address translation works for efficient, low
overhead, memory mappings. I believe that the study done here also translates
to userspace program address translation.

The tool is split into two components. The first is the C++ simulation in
`code/`, which implements the simulation APIs and records traces of mapping
operations and page-table statistics. The second is a set of Python programs in
`code/python/` for analyzing those traces. These tools visualize the underlying
multilevel page table as mappings are created and removed, animate changes over
time, and compare mapped memory, page-table memory usage, and leaf mapping counts
across different workloads and mapping configurations. The animations can also
be exported as GIFs or MP4s for presentations.

Various example simulation workloads exist in `code/sims`. Below is an example
of the visualization of the trace generated with
`code/sims/page_table_churn.cpp`

![Page-table mapping sizes and retained empty tables](assets/page_table_churn.gif)

## Compile the simulator and workloads

Building requires `make`, `ar`, and a compiler that supports C++23.

Build the command-line simulator and every standalone workload:

```sh
make -C code all
```

Or build only the targets you need:

```sh
# Command-line simulator: code/sim.out
make -C code sim.out

# All standalone programs in code/sims/
make -C code sims

# One standalone program
make -C code sims/page_table_churn.out
```

Each `code/sims/*.cpp` builds into its own `.out` executable and links against
`code/build/libpgtable_sim.a`. Object files and dependency files also go into
`code/build/`. New `.cpp` files in `code/sims/` are picked up automatically.

The Makefile uses `CXX` to select the compiler. For example, to use an installed
C++23-capable `g++`:

```sh
make -C code all CXX=g++
```

### Run

The command-line simulator replays commands from a file, stdin, or an input
directory. Show its input syntax and available commands with:

```sh
./code/sim.out --help
```

Standalone workloads call the simulation APIs directly. Pass a trace filename
to choose where their JSONL output is written:

```sh
mkdir -p code/output
./code/sims/page_table_churn.out code/output/page_table_churn.jsonl
```

Use JSONL traces with the Python plotting and animation tools below. The main
simulator also supports a text trace format through `--format text`.

To remove compiled executables, objects, dependency files, and the static library:

```sh
make -C code clean
```

## Plotting and animation setup

The scripts run on Python 3.9 or newer. Python packages are declared in
[`code/python/requirements.txt`](code/python/requirements.txt); FFmpeg and
interactive GUI support are installed separately.

| Feature | Python dependencies | Additional requirements |
| --- | --- | --- |
| Trace summaries and page-table replay state | Standard library only | None |
| Workload comparison figures (PNG, SVG, PDF) | Matplotlib and its dependencies | None |
| Page-table viewer PNG export | Matplotlib and Pillow | None |
| Page-table viewer GIF export | Matplotlib and Pillow | None |
| Page-table viewer MP4 export | Matplotlib and Pillow | FFmpeg on `PATH`, with an H.264 encoder |
| Interactive page-table viewer | Matplotlib and Pillow | A GUI backend such as Tkinter, plus a graphical display |

Matplotlib's dependencies, including NumPy, are installed automatically by pip.
There is no separate Manim or Python FFmpeg package dependency.

From the repository root:

```sh
python3 -m venv .env
source .env/bin/activate
python3 -m pip install -r code/python/requirements.txt
```

For MP4 export on Debian/Ubuntu:

```sh
sudo apt-get update
sudo apt-get install ffmpeg
```

On macOS with Homebrew, install FFmpeg with:

```sh
brew install ffmpeg
```
FFmpeg must provide an H.264 encoder, such as `libx264`, for the default MP4
configuration. Check that the executable is available with `ffmpeg -version`.
Installing a pip package named `ffmpeg` does not supply the executable this
viewer invokes.

The paths below assume the shell is in the repository root and the virtual
environment is active. Substitute an existing trace where needed.

```sh
# Interactive viewer: requires a GUI backend and display.
python3 code/python/page_table_viewer.py code/output/kv_cache_offload_2MiB.jsonl --domain 0

# PNG and GIF exports: no GUI or FFmpeg required.
python3 code/python/page_table_viewer.py code/output/kv_cache_offload_2MiB.jsonl --domain 0 \
  --output code/output/tree.png
python3 code/python/page_table_viewer.py code/output/kv_cache_offload_2MiB.jsonl --domain 0 \
  --output code/output/replay.gif

# MP4 export: requires FFmpeg, but no GUI.
python3 code/python/page_table_viewer.py code/output/kv_cache_offload_2MiB.jsonl --domain 0 --fps 30 \
  --output code/output/replay.mp4

# Comparison figures: no GUI or FFmpeg required.
python3 code/python/compare_workloads.py \
  --run '1 MiB chunks=code/output/kv_cache_offload_1MiB.jsonl' \
  --run '2 MiB chunks=code/output/kv_cache_offload_2MiB.jsonl' \
  --x-axis dma-ops --log-y --output code/output/comparison-dma
```
