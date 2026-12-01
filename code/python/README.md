# Plotting and animation setup

The scripts run on Python 3.9 or newer. Python packages are declared in
`requirements.txt`; FFmpeg and interactive GUI support are installed separately.

| Feature | Python dependencies | Additional requirements |
| --- | --- | --- |
| Trace summaries and page-table replay state | Standard library only | None |
| Workload comparison figures (PNG, SVG, PDF) | Matplotlib and its dependencies | None |
| Page-table viewer PNG export | Matplotlib and Pillow | None |
| Page-table viewer GIF export | Matplotlib and Pillow | None |
| Page-table viewer MP4 export | Matplotlib and Pillow | FFmpeg on `PATH`, with an H.264 encoder |
| Interactive page-table viewer | Matplotlib and Pillow | A GUI backend such as Tkinter, plus a graphical display |

Matplotlib's dependencies, including NumPy, are installed automatically by pip.
There is no separate Manim or Python FFmpeg package dependency. The simulator
must produce the input JSONL trace, but rendering an existing trace does not
require rebuilding or running the C++ simulator.

## Python packages

From the repository's `code/` directory:

```sh
python3 -m venv .env
source .env/bin/activate
python3 -m pip install -r python/requirements.txt
```

The requirements specify minimum versions rather than a frozen environment.
Pip selects package versions compatible with the Python interpreter in use.

## System dependencies

For MP4 export on Debian/Ubuntu:

```sh
sudo apt-get update
sudo apt-get install ffmpeg
```

If creating the virtual environment fails because `venv` is missing, install
`python3-venv` for the distribution's Python. For the interactive viewer with
that Python, install `python3-tk` if Tkinter is unavailable. A desktop display or
working display forwarding is also needed to open a window.

On macOS with Homebrew, install FFmpeg with:

```sh
brew install ffmpeg
```

For interactive viewing on macOS, use a Python installation with a working
Matplotlib GUI backend. Tkinter is one option; its installation depends on the
Python distribution. GUI packages are unnecessary for file export.

FFmpeg must provide an H.264 encoder, such as `libx264`, for the default MP4
configuration. Check that the executable is available with `ffmpeg -version`.
Installing a pip package named `ffmpeg` does not supply the executable this
viewer invokes.

## Run the tools

The paths below assume the shell is in `code/` and the virtual environment is
active. Substitute an existing trace where needed.

```sh
# Interactive viewer: requires a GUI backend and display.
python3 python/page_table_viewer.py output/kv_cache_offload_2MiB.jsonl --domain 0

# PNG and GIF exports: no GUI or FFmpeg required.
python3 python/page_table_viewer.py output/kv_cache_offload_2MiB.jsonl --domain 0 --output tree.png
python3 python/page_table_viewer.py output/kv_cache_offload_2MiB.jsonl --domain 0 --output replay.gif

# MP4 export: requires FFmpeg, but no GUI.
python3 python/page_table_viewer.py output/kv_cache_offload_2MiB.jsonl --domain 0 --fps 30 --output replay.mp4

# Comparison figures: no GUI or FFmpeg required.
python3 python/compare_workloads.py \
  --run '1 MiB chunks=output/kv_cache_offload_1MiB.jsonl' \
  --run '2 MiB chunks=output/kv_cache_offload_2MiB.jsonl' \
  --x-axis dma-ops --log-y --output output/comparison-dma
```

The export commands select Matplotlib's noninteractive Agg backend, so they can
run on a remote machine without a desktop session.

## References

- [Matplotlib dependencies](https://matplotlib.org/stable/install/dependencies.html)
- [Interactive and noninteractive backends](https://matplotlib.org/stable/users/explain/figure/backends.html)
- [Pillow animation writer](https://matplotlib.org/stable/api/_as_gen/matplotlib.animation.PillowWriter.html)
- [FFmpeg animation writer](https://matplotlib.org/stable/api/_as_gen/matplotlib.animation.FFMpegWriter.html)
