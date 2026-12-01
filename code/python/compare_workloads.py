"""Compare workload traces without constructing page-table trees.

Run with --help for examples. The X axis can count DMA completions, use reported
IOMMU operation counts, or show currently mapped memory.
"""

from __future__ import annotations

import argparse
from collections import Counter
import csv
from dataclasses import dataclass, replace
import json
from pathlib import Path
import sys

if __package__:
    from .trace_reader import TraceFormatError, read_trace
else:
    from trace_reader import TraceFormatError, read_trace


@dataclass(frozen=True)
class Sample:
    checkpoint: int
    sequence: int
    mapped_bytes: int
    tables: int
    empty_tables: int
    mappings: tuple[int, ...]
    dma_operations: int
    iommu_operations: int

    @property
    def leaf_mappings(self):
        # A terminal block entry at any level is a leaf mapping.
        return sum(self.mappings)

    def x_value(self, x_axis):
        if x_axis == "dma-ops":
            return self.dma_operations
        if x_axis == "iommu-ops":
            return self.iommu_operations
        return self.mapped_bytes


class PlotSamples:
    """Bound plot history while preserving its endpoints and extrema."""

    def __init__(self, budget):
        self.budget = budget
        self.stride = 1
        self.count = 0
        self.samples = []
        self.start = self.final = None
        self.peak_mapped = self.peak_tables = self.peak_leaves = None

    def add(self, point):
        self.count += 1
        item = (self.count, point)
        if self.start is None:
            self.start = self.peak_mapped = self.peak_tables = self.peak_leaves = item
        if (point.mapped_bytes, point.tables) > (self.peak_mapped[1].mapped_bytes, self.peak_mapped[1].tables):
            self.peak_mapped = item
        if point.tables > self.peak_tables[1].tables:
            self.peak_tables = item
        if point.leaf_mappings > self.peak_leaves[1].leaf_mappings:
            self.peak_leaves = item
        self.final = item
        if self.count == 1 or self.count % self.stride == 0:
            self.samples.append(item)
        if len(self.samples) > self.budget:
            self.stride *= 2
            self.samples = [item for item in self.samples
                            if item[0] == 1 or item[0] % self.stride == 0]

    def points(self):
        kept = dict(self.samples)
        for index, point in (self.start, self.final, self.peak_mapped, self.peak_tables, self.peak_leaves):
            kept[index] = point
        return [point for index, point in sorted(kept.items())]


@dataclass
class Run:
    label: str
    path: Path
    domain: int
    page_size: int
    levels: int
    samples: list[Sample]
    start: Sample
    final: Sample
    peak_mapped: Sample
    peak_tables: Sample
    peak_leaves: Sample
    peak_mappings_per_level: tuple[int, ...]
    events_scanned: int
    last_domain_sequence: int
    last_state_change_sequence: int
    x_axis: str
    dma_operations: int

    def mapping_size(self, level):
        return self.page_size * (self.page_size // 8) ** (self.levels - level - 1)

    def summary(self):
        peak = self.peak_mapped
        return {
            "label": self.label,
            "trace": str(self.path.resolve()),
            "domain": self.domain,
            "page_size": self.page_size,
            "levels": self.levels,
            "events_scanned": self.events_scanned,
            "reported_checkpoints": self.final.checkpoint,
            "plotted_samples": len(self.samples),
            "x_axis": self.x_axis,
            "completed_dma_operations": self.dma_operations,
            "reported_iommu_operations": self.final.iommu_operations,
            "last_plotted_report_sequence": self.samples[-1].sequence,
            "last_domain_sequence": self.last_domain_sequence,
            "last_state_change_sequence": self.last_state_change_sequence,
            "last_reported_sequence": self.final.sequence,
            "peak_mapped_bytes": peak.mapped_bytes,
            "peak_mapped_sequence": peak.sequence,
            "page_table_bytes_at_peak_mapped": peak.tables * self.page_size,
            "page_table_mib_per_mapped_gib_at_peak": (
                peak.tables * self.page_size / peak.mapped_bytes * 1024
                if peak.mapped_bytes else None
            ),
            "peak_page_table_bytes": self.peak_tables.tables * self.page_size,
            "peak_page_table_sequence": self.peak_tables.sequence,
            "peak_leaf_mappings": self.peak_leaves.leaf_mappings,
            "peak_leaf_sequence": self.peak_leaves.sequence,
            "peak_live_mappings_per_level": list(self.peak_mappings_per_level),
            "mapping_sizes_per_level": [self.mapping_size(i) for i in range(self.levels)],
            "final_mapped_bytes": self.final.mapped_bytes,
            "final_page_table_bytes": self.final.tables * self.page_size,
            "final_empty_page_table_bytes": self.final.empty_tables * self.page_size,
            "final_leaf_mappings": self.final.leaf_mappings,
        }


def read_run(label, path, domain=0, max_points=2000, x_axis="dma-ops"):
    """Stream one trace, keeping bounded plot samples and exact report extrema.

    Counts come from mapping events; mapped bytes and table totals come from
    C++ reports. DMA plots sample the latest report when a DMA call completes;
    the other modes sample reports directly. Summaries always use every report.
    No tree, address ranges, or individual mappings are stored.
    """
    if max_points < 4:
        raise ValueError("max_points must be at least 4")
    if x_axis not in ("dma-ops", "iommu-ops", "mapped-memory"):
        raise ValueError(f"unknown X axis: {x_axis}")
    path = Path(path)
    geometry = None
    counts = Counter()
    plot_samples = PlotSamples(max_points)
    dma_operations = 0
    checkpoint = 0
    start = final = peak_mapped = peak_tables = peak_leaves = None
    peak_per_level = []
    events_scanned = 0
    last_domain_sequence = -1
    last_state_change_sequence = -1
    seen_root = False
    for event in read_trace(path):
        events_scanned += 1
        name = event["event"]
        if name == "iommu_config":
            new_geometry = (event["page_size"], event["levels"])
            if geometry is not None and new_geometry != geometry:
                raise ValueError(f"{path}: changing IOMMU geometry within one run is unsupported")
            geometry = new_geometry
            continue
        if event.get("domain") != domain:
            continue
        last_domain_sequence = event["sequence"]
        if name in ("table_alloc", "mapping_added", "mapping_removed"):
            last_state_change_sequence = event["sequence"]
        if name == "table_alloc" and event["level"] == 0:
            counts.clear()
            seen_root = True
        elif name in ("mapping_added", "mapping_removed"):
            counts[event["level"]] += 1 if name == "mapping_added" else -1
        elif name in ("op_complete", "iommu_stats") and seen_root:
            if geometry is None:
                raise ValueError(f"{path}: missing iommu_config; regenerate the JSONL trace")
            page_size, levels = geometry
            per_level = event.get("per_level")
            tables = (sum(item["num_pgtables"] for item in per_level)
                      if per_level is not None else event["num_pgtables"])
            empty = (sum(item["num_empty_pgtables"] for item in per_level)
                     if per_level is not None else event["num_empty_pgtables"])
            checkpoint += 1
            current = Sample(checkpoint, event["sequence"], event["mapping_size"],
                             tables, empty, tuple(counts[i] for i in range(levels)),
                             dma_operations, event["num_maps"] + event["num_unmaps"])
            if start is None:
                start = peak_mapped = peak_tables = peak_leaves = current
                peak_per_level = list(current.mappings)
            # Among equal mapped-memory peaks, use the largest table footprint
            # actually reported at that same mapped-memory amount.
            if (current.mapped_bytes, current.tables) > (peak_mapped.mapped_bytes, peak_mapped.tables):
                peak_mapped = current
            if current.tables > peak_tables.tables:
                peak_tables = current
            if current.leaf_mappings > peak_leaves.leaf_mappings:
                peak_leaves = current
            peak_per_level = [max(a, b) for a, b in zip(peak_per_level, current.mappings)]
            final = current
            if x_axis != "dma-ops":
                plot_samples.add(current)
            elif plot_samples.start is None and current.iommu_operations == 0 and current.mapped_bytes == 0:
                # An initial C++ report supplies the state before DMA call 1.
                plot_samples.add(current)
        elif name in ("dma_map_pages_complete", "dma_unmap_pages_complete"):
            dma_operations += 1
            if x_axis == "dma-ops":
                if final is None or final.sequence < last_state_change_sequence:
                    raise ValueError(f"{path}: DMA completion has no matching C++ statistics report")
                # IOMMU reports are emitted inside the DMA call, before its
                # completion event. Advance the count here, rather than making
                # a mapping appear one API call early at its internal report.
                plot_samples.add(replace(final, dma_operations=dma_operations))

    if final is None:
        raise ValueError(f"{path}: no C++ statistics checkpoints for domain {domain}")
    if x_axis == "dma-ops" and dma_operations == 0:
        raise ValueError(f"{path}: no DMA completions for domain {domain}; use --x-axis iommu-ops or mapped-memory")
    return Run(label, path, domain, page_size, levels,
               plot_samples.points(),
               start, final, peak_mapped, peak_tables, peak_leaves,
               tuple(peak_per_level), events_scanned, last_domain_sequence,
               last_state_change_sequence, x_axis, dma_operations)


def size_label(value):
    for unit, divisor in (("TiB", 1 << 40), ("GiB", 1 << 30),
                          ("MiB", 1 << 20), ("KiB", 1 << 10)):
        if value >= divisor:
            return f"{value / divisor:g} {unit}"
    return f"{value} B"


def memory_unit(maximum):
    for name, divisor in (("GiB", 1 << 30), ("MiB", 1 << 20), ("KiB", 1 << 10)):
        if maximum >= divisor:
            return name, divisor
    return "B", 1


def write_data(runs, output):
    summary = {
        "measurement": "Live terminal entries at C++ op_complete / iommu_stats checkpoints",
        "sampling": "Plot paths are thinned; endpoints and global extrema are retained. Summary peaks use every report.",
        "peak_mapped_ties": "Use the largest page-table footprint reported at the peak mapped-memory amount.",
        "x_axis": runs[0].x_axis,
        "plot_checkpoints": ("Initial report and successful DMA completions" if runs[0].x_axis == "dma-ops"
                             else "C++ op_complete / iommu_stats reports"),
        "runs": [run.summary() for run in runs],
    }
    (output / "summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    with (output / "samples.csv").open("w", newline="", encoding="utf-8") as stream:
        writer = csv.writer(stream)
        writer.writerow(["run", "domain", "checkpoint", "sequence", "x_axis", "x_value",
                         "dma_operations", "iommu_operations", "mapped_bytes",
                         "page_table_bytes", "empty_page_table_bytes", "leaf_mappings",
                         "level", "mapping_size_bytes", "live_mappings"])
        for run in runs:
            for point in run.samples:
                for level, count in enumerate(point.mappings):
                    writer.writerow([run.label, run.domain, point.checkpoint, point.sequence,
                                     run.x_axis, point.x_value(run.x_axis), point.dma_operations,
                                     point.iommu_operations,
                                     point.mapped_bytes, point.tables * run.page_size,
                                     point.empty_tables * run.page_size, point.leaf_mappings,
                                     level, run.mapping_size(level), count])


def plot_runs(runs, output, extension="png", log_y=False):
    # Select a noninteractive backend before importing pyplot. The existing
    # tree viewer and its interactive backend are independent of this script.
    import matplotlib
    matplotlib.use("Agg")
    from matplotlib import pyplot as plt
    from matplotlib.lines import Line2D
    from matplotlib.ticker import MaxNLocator, StrMethodFormatter

    x_axis = runs[0].x_axis
    if any(run.x_axis != x_axis for run in runs):
        raise ValueError("all runs must use the same X axis")
    mapped_unit, mapped_divisor = memory_unit(max(run.peak_mapped.mapped_bytes for run in runs))
    if x_axis == "mapped-memory":
        x_divisor = mapped_divisor
        x_label = f"Currently mapped IOVA memory ({mapped_unit})"
    else:
        x_divisor = 1
        x_label = ("Completed DMA map / unmap operations" if x_axis == "dma-ops"
                   else "Reported IOMMU maps + unmaps")
    pt_unit, pt_divisor = memory_unit(max(run.peak_tables.tables * run.page_size for run in runs))
    palette = plt.get_cmap("tab10" if len(runs) <= 10 else "tab20")
    colors = [palette(i % palette.N) for i in range(len(runs))]
    labels = [run.label for run in runs]

    def x(point):
        return point.x_value(x_axis) / x_divisor

    def curve(axis, run, values, **kwargs):
        xs = [x(p) for p in run.samples]
        if x_axis == "mapped-memory":
            axis.plot(xs, values, **kwargs)
        else:
            axis.step(xs, values, where="post", **kwargs)

    def style(axis, ylabel, logarithmic=log_y):
        axis.set_xlabel(x_label)
        axis.set_ylabel(ylabel)
        axis.grid(alpha=0.2)
        axis.set_xlim(left=0)
        if x_axis != "mapped-memory":
            axis.xaxis.set_major_locator(MaxNLocator(integer=True))
            axis.xaxis.set_major_formatter(StrMethodFormatter("{x:,.0f}"))
        if logarithmic:
            axis.set_yscale("symlog", linthresh=1)
        axis.set_ylim(bottom=0)

    def finish(figure, name):
        figure.savefig(output / f"{name}.{extension}", dpi=160, bbox_inches="tight")
        plt.close(figure)

    if x_axis == "mapped-memory":
        fig, axis = plt.subplots(figsize=(11, 6), layout="constrained")
        mapped_axis = None
    else:
        fig, (mapped_axis, axis) = plt.subplots(2, 1, figsize=(11, 8), sharex=True, layout="constrained")
        mapped_axis.set_title("Mapped memory and page-table footprint over API activity")
    for run, color in zip(runs, colors):
        curve(axis, run, [p.tables * run.page_size / pt_divisor for p in run.samples],
              color=color, label=run.label, linewidth=1.8)
        if mapped_axis is not None:
            curve(mapped_axis, run, [p.mapped_bytes / mapped_divisor for p in run.samples],
                  color=color, label=run.label, linewidth=1.8)
        peak = max(run.samples, key=lambda p: (p.mapped_bytes, p.tables))
        for point, marker in ((run.samples[0], "o"), (peak, "^"), (run.samples[-1], "s")):
            axis.scatter(x(point), point.tables * run.page_size / pt_divisor,
                         color=color, marker=marker, s=55, edgecolors="white", linewidths=0.7, zorder=3)
    if mapped_axis is not None:
        style(mapped_axis, f"Mapped IOVA memory ({mapped_unit})", logarithmic=False)
    style(axis, f"Allocated page-table memory ({pt_unit})")
    if mapped_axis is None:
        axis.set_title("Page-table memory cost as mappings grow and shrink")
        run_legend = axis.legend(loc="upper left", title="Run")
        axis.add_artist(run_legend)
    else:
        mapped_axis.legend(loc="upper left", title="Run")
    point_label = "report" if x_axis != "dma-ops" else "sample"
    axis.legend(handles=[Line2D([], [], color="#475569", marker=marker, linestyle="None", label=label)
                         for marker, label in (("o", f"First {point_label}"), ("^", "Peak mapped"), ("s", f"Final {point_label}"))],
                loc="lower right")
    finish(fig, "memory_cost")

    keys = sorted({(level, run.mapping_size(level)) for run in runs for level in range(run.levels)})
    panels = [None] + keys
    rows = (len(panels) + 1) // 2
    fig, axes = plt.subplots(rows, 2, figsize=(12, 3.2 * rows), squeeze=False,
                             sharex=True, layout="constrained")
    for axis, key in zip(axes.flat, panels):
        title = "All live leaf mappings" if key is None else f"L{key[0]} · {size_label(key[1])} terminal mappings"
        maximum = 0
        for run, color in zip(runs, colors):
            if key is not None and (key[0] >= run.levels or run.mapping_size(key[0]) != key[1]):
                continue
            counts = [p.leaf_mappings if key is None else p.mappings[key[0]] for p in run.samples]
            maximum = max(maximum, max(counts))
            curve(axis, run, counts, color=color, linewidth=1.6)
        style(axis, "Live mapping entries")
        if not log_y:
            axis.yaxis.set_major_locator(MaxNLocator(integer=True))
        if maximum == 0:
            axis.set_ylim(0, 1)
            axis.text(0.5, 0.5, "No live terminal mappings", transform=axis.transAxes,
                      ha="center", color="#64748b")
        axis.set_title(title)
    for axis in list(axes.flat)[len(panels):]:
        axis.set_visible(False)
    fig.suptitle("Leaf mappings by level and mapping size · entries pointing to physical memory")
    fig.legend(handles=[Line2D([], [], color=c, label=l) for c, l in zip(colors, labels)],
               loc="outside lower center", ncols=min(4, len(runs)))
    finish(fig, "mapping_counts")

    # Each panel uses its own units: raw mapped memory and table memory differ
    # by orders of magnitude and should not share a bar-chart value axis.
    summaries = [run.summary() for run in runs]
    empty_unit, empty_divisor = memory_unit(max(s["final_empty_page_table_bytes"] for s in summaries))
    metrics = (
        ("peak_page_table_bytes", f"Peak page-table memory ({pt_unit})", pt_divisor),
        ("final_empty_page_table_bytes", f"Final empty-table memory ({empty_unit})", empty_divisor),
        ("peak_leaf_mappings", "Peak live leaf mappings", 1),
        ("page_table_mib_per_mapped_gib_at_peak", "PT MiB per mapped GiB at peak mapped memory", 1),
    )
    fig, axes = plt.subplots(2, 2, figsize=(12, max(7, 4 + len(runs) * 0.45)), layout="constrained")
    for axis, (key, title, divisor) in zip(axes.flat, metrics):
        values = [s[key] / divisor if s[key] is not None else 0 for s in summaries]
        bars = axis.barh(labels, values, color=colors)
        axis.invert_yaxis()
        axis.set_title(title)
        axis.set_xlim(0, max(values, default=0) * 1.25 or 1)
        axis.xaxis.set_major_formatter(StrMethodFormatter("{x:,.4g}"))
        axis.grid(axis="x", alpha=0.2)
        axis.set_axisbelow(True)
        axis.bar_label(bars, labels=[f"{v:,.4g}" if s[key] is not None else "N/A"
                                    for v, s in zip(values, summaries)], padding=4)
    fig.suptitle("Workload comparison · exact extrema across all C++ reports")
    finish(fig, "summary")


def main():
    parser = argparse.ArgumentParser(
        description="Compare page-table costs and live mappings across JSONL workload traces.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""Example:
  python3 python/compare_workloads.py \\
    --run 'KV 1 MiB=output/kv_1m.jsonl' \\
    --run 'KV 2 MiB=output/kv_2m.jsonl' --output output/comparison

Outputs: memory_cost, mapping_counts, summary figures; summary.json; samples.csv.
The default X axis counts successful DMA completions. Use --x-axis iommu-ops
for direct IOMMU workloads or --x-axis mapped-memory for footprint comparisons.
""",
    )
    parser.add_argument("--run", action="append", required=True, metavar="LABEL=TRACE",
                        help="repeat for each workload/configuration; paths may contain '='")
    parser.add_argument("--domain", type=int, default=0, help="domain to compare in every trace (default: 0)")
    parser.add_argument("--x-axis", choices=("dma-ops", "iommu-ops", "mapped-memory"), default="dma-ops",
                        help="curve X axis (default: dma-ops); iommu-ops uses reported num_maps + num_unmaps")
    parser.add_argument("--output", type=Path, default=Path("workload-comparison"), help="output directory")
    parser.add_argument("--format", choices=("png", "svg", "pdf"), default="png", help="figure format")
    parser.add_argument("--max-points", type=int, default=2000,
                        help="plot sample budget per run, plus up to five extrema/endpoints (default: 2000)")
    parser.add_argument("--log-y", action="store_true", help="log-scale curves above 1; retain zero values")
    args = parser.parse_args()
    if args.max_points < 4:
        parser.error("--max-points must be at least 4")
    specs = []
    for item in args.run:
        label, separator, path = item.partition("=")
        if not separator or not label.strip() or not path:
            parser.error("each --run must be LABEL=TRACE")
        if any(label == previous[0] for previous in specs):
            parser.error(f"duplicate run label: {label}")
        specs.append((label, Path(path)))
    try:
        runs = []
        for label, path in specs:
            print(f"Reading {label}: {path}", file=sys.stderr, flush=True)
            run = read_run(label, path, args.domain, args.max_points, args.x_axis)
            runs.append(run)
            print(f"  {run.final.checkpoint:,} reports; {run.dma_operations:,} DMA completions; "
                  f"{len(run.samples):,} plot samples", file=sys.stderr)
            if run.last_state_change_sequence > run.samples[-1].sequence:
                boundary = "DMA completion" if args.x_axis == "dma-ops" else "C++ report"
                print(f"  Curves end at the last {boundary}; later state changes are excluded. "
                      "Summaries still use every C++ report.", file=sys.stderr)
        args.output.mkdir(parents=True, exist_ok=True)
        write_data(runs, args.output)
        plot_runs(runs, args.output, args.format, args.log_y)
    except (OSError, UnicodeError, ValueError, KeyError, ImportError) as error:
        print(f"Comparison failed: {error}", file=sys.stderr)
        return 1
    print(f"Saved comparison to {args.output.resolve()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
