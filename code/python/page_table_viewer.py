"""Interactive page-table tree replay and PNG/GIF/MP4 rendering.

Examples:
    python3 page_table_viewer.py trace.jsonl
    python3 page_table_viewer.py trace.jsonl --iova-range 0 2GiB
    python3 page_table_viewer.py trace.jsonl --sequence 100 --output tree.png
    python3 page_table_viewer.py trace.jsonl --domain 0 --output replay.gif
"""

from __future__ import annotations

import argparse
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
from math import log2
from pathlib import Path
import sys
from typing import Any

from matplotlib import animation
from matplotlib import pyplot as plt
from matplotlib.collections import LineCollection, PolyCollection
from matplotlib.colors import to_rgb
from matplotlib.patches import Patch
from matplotlib.widgets import Button, RadioButtons, Slider

if __package__:
    from .iova_overview import IOVAOverview, parse_address
    from .page_table_replay import PageTableReplay
    from .tree_compression import CompressedTree
    from .trace_reader import TraceFile, TraceFormatError, read_trace
else:
    from iova_overview import IOVAOverview, parse_address
    from page_table_replay import PageTableReplay
    from tree_compression import CompressedTree
    from trace_reader import TraceFile, TraceFormatError, read_trace


TABLE_COLOR = "#29965f"
EMPTY_COLOR = "#d65b59"
EDGE_COLOR = "#94a3b8"
TEXT_COLOR = "#172b40"


def size_label(size: int) -> str:
    for unit, divisor in (("TiB", 1 << 40), ("GiB", 1 << 30), ("MiB", 1 << 20), ("KiB", 1 << 10)):
        if size >= divisor:
            return f"{size / divisor:g} {unit}"
    return f"{size} B"


class TracePlayback:
    """Replay a trace list or disk-backed source, retaining only its current tree."""

    def __init__(self, events: list[dict[str, Any]] | TraceFile, page_size=None, levels=None) -> None:
        self.events = events
        self.sequences = None if isinstance(events, TraceFile) else [event["sequence"] for event in events]
        self.configuration = None
        self.table_allocations = []
        self.trace_extents = {}
        self.replay = PageTableReplay(page_size, levels)
        self.index = -1
        self.table_changes: dict[int, dict[tuple[int, int], int]] = defaultdict(dict)
        self.mapping_events: dict[int, dict[str, Any]] = {}
        self.mapping_counts: dict[int, Counter[int]] = defaultdict(Counter)
        self.table_versions: dict[int, dict[tuple[int, int], int]] = defaultdict(dict)
        self.domain_frames = self._tree_frames(page_size, levels)
        self.domains = sorted(domain for domain in self.domain_frames if domain is not None)

    def _tree_frames(self, page_size, levels):
        """Index visible table changes, coalescing each operation's trace records.

        Entry counts are used only to select drawing frames. The actual tree
        and statistics still come from replay and C++ reports respectively.
        """
        geometry = PageTableReplay(page_size, levels)
        entries = {}
        roots, dirty, pending, boundaries = set(), set(), set(), set()
        raw_changes, frames = defaultdict(list), defaultdict(list)
        last = {}
        for index, event in enumerate(self.events):
            name = event["event"]
            if name == "iommu_config":
                geometry.apply(event)
                self.configuration = event
            elif name == "table_alloc":
                self.table_allocations.append(event)
            elif name in ("mapping_added", "mapping_removed"):
                domain, start = event["domain"], event["iova"]
                end = start + event["span_bytes"]
                low, high = self.trace_extents.get(domain, (start, end))
                self.trace_extents[domain] = min(low, start), max(high, end)
            if "domain" not in event:
                continue
            domain = event["domain"]
            last[domain] = index
            changed = False
            if name in ("table_alloc", "mapping_added", "mapping_removed"):
                pending.discard(domain)
                level, iova = event["level"], event["iova"]
                span = geometry.table_span(level)
                key = (domain, level, iova // span * span)
                if name == "table_alloc":
                    entries[key] = 0
                    if level:
                        span = geometry.table_span(level - 1)
                        parent = (domain, level - 1, iova // span * span)
                        entries[parent] += 1
                    else:
                        roots.add(domain)
                    changed = True
                else:
                    before = entries[key]
                    after = before + (1 if name == "mapping_added" else -1)
                    entries[key] = after
                    # Full/partial transitions can change subtree compression,
                    # even when the table remains nonempty.
                    changed = before == 0 or after == 0 or (
                        before == geometry.entries_per_table or after == geometry.entries_per_table
                    )
                if changed:
                    raw_changes[domain].append(index)
                    if name == "table_alloc" and level == 0:
                        frames[domain].append(index)
                        pending.add(domain)
                    else:
                        dirty.add(domain)
            elif name in ("op_complete", "iommu_stats"):
                boundaries.add(domain)
                if domain in dirty:
                    frames[domain].append(index)
                    dirty.discard(domain)
                    pending.add(domain)
                elif domain in pending:
                    frames[domain][-1] = index
            elif domain in pending:
                frames[domain][-1] = index
        result = {}
        for domain in roots:
            if domain not in boundaries:
                result[domain] = raw_changes[domain]
            else:
                result[domain] = frames[domain]
                if domain in dirty:
                    result[domain].append(last[domain])
            if result[domain]:
                result[domain][-1] = last[domain]
        return result or {None: [len(self.events) - 1] if self.events else []}

    def step_index(self, domain):
        return bisect_right(self.domain_frames.get(domain, []), self.index) - 1

    def auto_stride(self, domain, start, end, fps):
        frames = self.domain_frames.get(domain, [])
        steps = bisect_right(frames, end) - bisect_right(frames, start)
        stride = max(1, (steps + fps * 60 - 1) // (fps * 60))
        # Avoid always sampling the unmapped half of alternating probe pairs.
        return stride + 1 if stride > 1 and stride % 2 == 0 else stride

    def seek(self, index: int) -> None:
        index = max(-1, min(index, len(self.events) - 1))
        if index < self.index:
            self.replay.reset()
            self.table_changes.clear()
            self.mapping_events.clear()
            self.mapping_counts.clear()
            self.table_versions.clear()
            self.index = -1
        for position in range(self.index + 1, index + 1):
            event = self.events[position]
            self.replay.apply(event)
            name = event["event"]
            if name == "table_alloc" and event["level"] == 0:
                self.mapping_counts.pop(event["domain"], None)
            if name in ("table_alloc", "mapping_added", "mapping_removed"):
                for level in range(event["level"] + 1):
                    span = self.replay.table_span(level)
                    key = level, event["iova"] // span * span
                    self.table_versions[event["domain"]][key] = position
            if name in ("mapping_added", "mapping_removed"):
                self.mapping_events[event["domain"]] = event
                delta = 1 if name == "mapping_added" else -1
                self.mapping_counts[event["domain"]][event["span_bytes"]] += delta
            if name in ("table_alloc", "mapping_added"):
                domain, level, iova = event["domain"], event["level"], event["iova"]
                span = self.replay.table_span(level)
                self.table_changes[domain][(level, iova // span * span)] = position
                if name == "table_alloc" and level:
                    parent_span = self.replay.table_span(level - 1)
                    parent = (level - 1, iova // parent_span * parent_span)
                    self.table_changes[domain][parent] = position
        self.index = index

    def sequence_index(self, sequence: int) -> int:
        if isinstance(self.events, TraceFile):
            return self.events.sequence_index(sequence)
        return bisect_right(self.sequences, sequence) - 1

    def next_index(self, domain: int, stride: int = 1) -> int:
        frames = self.domain_frames.get(domain, [])
        position = bisect_right(frames, self.index)
        if position == len(frames):
            return self.index
        return frames[min(position + stride - 1, len(frames) - 1)]

    def previous_index(self, domain: int) -> int:
        frames = self.domain_frames.get(domain, [])
        position = bisect_left(frames, self.index) - 1
        return frames[position] if position >= 0 else -1

    def frame_indices(self, domain: int, start: int, end: int, stride: int) -> list[int]:
        frames = self.domain_frames.get(domain, [])
        candidates = frames[bisect_right(frames, start):bisect_right(frames, end)]
        result = [start] + candidates[stride - 1::stride]
        if result[-1] != end:
            result.append(end)
        return result


class TreeRenderer:
    """Draw permanent, growing leaf-table bars without usage-driven layout changes."""

    TABLE_WIDTH = 0.38
    COLUMN_SPACING = 1.4
    GROUP_WIDTH = 1.0

    def __init__(self, figure, tree_axes, info_axes, playback: TracePlayback, compress=True) -> None:
        self.figure = figure
        self.axes = tree_axes
        self.info_axes = info_axes
        self.playback = playback
        self.highlight_window = 3
        self.model = CompressedTree(playback)
        self.compress = compress
        self.view_root = None
        self.view_nodes = []
        self.positions = {}
        self.bounds = {}
        self.group_texts = {}
        self.fit_all = True
        self._view_domain = None
        self.viewport_note = self.axes.text(
            1, -0.035, "", transform=self.axes.transAxes, ha="right", va="top",
            fontsize=8, color="#526579",
        )
        self._info_signature = None
        self.stats_table = None
        self.mapping_table = None

        geometry = PageTableReplay(playback.replay.page_size, playback.replay.levels)
        config = playback.configuration
        if config is not None:
            geometry.apply(config)
        self.levels = geometry.levels or 0
        self.entries_per_table = geometry.entries_per_table
        self.group_rows = 1 + log2(self.entries_per_table) + 3.2 if self.entries_per_table else 2
        self.final_rows = self._measure_trace(geometry)

        self.axes.set_axis_off()
        self.info_axes.set_axis_off()
        self.edges = LineCollection([], colors=EDGE_COLOR, linewidths=0.65, zorder=1)
        self.tables = PolyCollection([], antialiaseds=False, edgecolors="none", zorder=3)
        self.groups = PolyCollection([], antialiaseds=False, edgecolors="none", zorder=3)
        for collection in (self.edges, self.tables, self.groups):
            self.axes.add_collection(collection)
        self.status_text = self.axes.text(
            0.5, 0.5, "", ha="center", va="center", color=TEXT_COLOR,
            transform=self.axes.transAxes,
        )
        self.info_axes.text(
            0, 1.045, "Simulation statistics", fontsize=14, weight="bold",
            color=TEXT_COLOR, transform=self.info_axes.transAxes,
        )
        for level in range(self.levels):
            name = "L0 · Root" if level == 0 else f"L{level}"
            kind = "page" if level == self.levels - 1 else "block"
            mapping_size = size_label(geometry.block_size(level))
            self.axes.text(
                level * self.COLUMN_SPACING, 1.025,
                f"{name}\n{mapping_size} {kind}",
                transform=self.axes.get_xaxis_transform(), ha="center", va="bottom",
                fontsize=11, weight="bold", color=TEXT_COLOR,
            )

        self.stats_labels = (
            "Domain", "Page size", "Levels", "Mapped memory", "Total page tables",
            "Page table memory", "Leaf mappings", "Empty tables", "Empty table memory",
            "Map calls", "Unmap calls", "Report sequence",
        )
        self.stats_table = self._make_table(
            [[label, "—"] for label in self.stats_labels],
            ["Statistic", "Value"], [0, 0.33, 1, 0.67], [0.66, 0.34],
        )
        self.mapping_sizes = [geometry.block_size(level) for level in reversed(range(self.levels))]
        if self.mapping_sizes:
            self.mapping_table = self._make_table(
                [[size_label(size), "—"] for size in self.mapping_sizes],
                ["Mapping size", "Current count"], [0, 0.01, 1, 0.25], [0.52, 0.48],
            )
        self.info_axes.text(
            0, 0.285, "Leaf mappings to physical pages", transform=self.info_axes.transAxes,
            va="center", fontsize=9, color="#526579",
        )

    @staticmethod
    def _rectangle(x, y, width, height):
        return [
            (x - width / 2, y - height / 2), (x + width / 2, y - height / 2),
            (x + width / 2, y + height / 2), (x - width / 2, y + height / 2),
        ]

    def fit(self, domain: int | None) -> None:
        """Restore the fixed view that fits every table allocated in this trace."""
        self.fit_all = True
        self._view_domain = None

    def _place(self, node, first=0):
        row = first
        for child in node.children:
            self._place(child, row)
            row += child.rows
        # Reserve room for a full bar immediately. Growing a partially filled
        # parent changes the bar, not the positions of neighboring branches.
        own_rows = self.group_rows if node.aggregate else 2
        node.rows = max(own_rows, row - first)
        node.x = node.level * self.COLUMN_SPACING
        node.top, node.bottom = -first, -(first + node.rows)
        node.y = (node.top + node.bottom) / 2

    def _measure_trace(self, geometry):
        """Measure final drawing rows from allocations without replaying mappings.

        Tables are retained after unmap, so their final allocation layout also
        bounds every earlier frame. Leaf bars reserve their full growth space.
        """
        children, leaf_counts, roots = defaultdict(list), defaultdict(int), {}
        for event in self.playback.table_allocations:
            domain, level, base = event["domain"], event["level"], event["iova"]
            key = domain, level, base
            if level == 0:
                roots[domain] = key
            else:
                parent_span = geometry.table_span(level - 1)
                parent = domain, level - 1, base // parent_span * parent_span
                if level == geometry.levels - 1:
                    leaf_counts[parent] += 1
                else:
                    children[parent].append(key)

        def measure(key):
            grouped, individual = 0, 0
            for child in children[key]:
                child_grouped, child_individual = measure(child)
                grouped += child_grouped
                individual += child_individual
            if leaf_counts[key]:
                grouped += self.group_rows
                individual += 2 * leaf_counts[key]
            return max(2, grouped), max(2, individual)

        result = {}
        for domain, root in roots.items():
            result[domain, True], result[domain, False] = measure(root)
        return result

    def _viewport(self, domain):
        xlim, (bottom, top) = self.bounds[domain]
        if self.fit_all or self._view_domain != domain:
            self.axes.set_ylim(bottom, top)
            self.axes.set_xlim(*xlim)
        else:
            low, high = self.axes.get_ylim()
            span = min(top - bottom, high - low)
            low = min(top - span, max(bottom, low))
            self.axes.set_ylim(low, low + span)
        self._view_domain = domain
        low, high = self.axes.get_ylim()
        clipped = low > bottom + 0.01 or high < top - 0.01
        self.viewport_note.set_text("Partial tree view · use vertical navigation" if clipped else "")

    def view_fraction(self, domain):
        if self.view_root is None or domain not in self.bounds:
            return None
        bottom, top = self.bounds[domain][1]
        low, high = self.axes.get_ylim()
        travel = top - bottom - (high - low)
        if travel <= 0.01:
            return None
        return min(1, max(0, (low - bottom) / travel))

    def pan_to(self, domain, fraction):
        bottom, top = self.bounds[domain][1]
        low, high = self.axes.get_ylim()
        span = min(high - low, top - bottom)
        low = bottom + fraction * (top - bottom - span)
        self.fit_all = False
        self.axes.set_ylim(low, low + span)

    @staticmethod
    def _bar_width(count):
        growth = log2(count + 1)
        return 0.18 + 0.82 * growth / (growth + 3)

    def draw(self, domain: int | None) -> None:
        self.view_root = self.model.build(domain, compress=self.compress)
        self.view_nodes = []

        def collect(node):
            self.view_nodes.append(node)
            for child in node.children:
                collect(child)

        if self.view_root is not None:
            self._place(self.view_root)
            collect(self.view_root)
            self.positions[domain] = {node.key: (node.x, node.y) for node in self.view_nodes}
        if self.view_root is not None or (domain, self.compress) in self.final_rows:
            # Fit the trace's final allocation layout from the first frame and
            # keep that scale throughout playback, regardless of current growth.
            current_rows = self.view_root.rows if self.view_root else 0
            rows = max(current_rows, self.final_rows.get((domain, self.compress), 0))
            margin = max(2, rows * 0.015)
            span = max(rows + 2 * margin, 12)
            center = -rows / 2
            self.bounds[domain] = (
                (-0.55, max(0, self.levels - 1) * self.COLUMN_SPACING + 0.85),
                (center - span / 2, center + span / 2),
            )
            self._viewport(domain)
        else:
            self.viewport_note.set_text("")
        self.status_text.set_text("" if self.view_root else "The selected domain has no table at this sequence.")
        low, high = self.axes.get_ylim()
        pixels_per_row = self.axes.bbox.height / max(1, high - low)
        polygons, colors, group_polygons, group_colors, segments = [], [], [], [], []
        visible_labels, left_edges, right_edges = set(), {}, {}
        cutoff = max(0, self.playback.index - self.highlight_window + 1)

        def tint(color, changed):
            pulse = max(0, 1 - (self.playback.index - changed) / self.highlight_window) if changed >= cutoff else 0
            return tuple(c + (1 - c) * 0.35 * pulse for c in to_rgb(color))

        # Keep ancestors in view while their visible descendants are scrolled.
        drawn_y = {}
        visible_nodes = [node for node in self.view_nodes if node.top >= low and node.bottom <= high]
        for node in visible_nodes:
            # Retain at least one pixel of color in a very large overview.
            height = max(0.55 * node.weight, 1 / pixels_per_row)
            inset = min((high - low) / 3, height / 2 + 0.5)
            x = node.x
            y = min(high - inset, max(low + inset, node.y)) if node.children else node.y
            drawn_y[node.key] = y
            if node.aggregate:
                group_height = height
                width = self._bar_width(node.count)
                left = x - self.GROUP_WIDTH / 2
                used_width = width * node.used / node.count
                for count, start, span, color in (
                    (node.used, left, used_width, TABLE_COLOR),
                    (node.empty, left + used_width, width - used_width, EMPTY_COLOR),
                ):
                    if count:
                        group_polygons.append(self._rectangle(start + span / 2, y, span, group_height))
                        # The fill already reports activity. Pulsing an entire count
                        # bar would flash hundreds of unchanged empty tables.
                        group_colors.append(to_rgb(color))
                left_edges[node.key], right_edges[node.key] = left, left + width
                label_key = (domain, *node.key)
                visible_labels.add(label_key)
                if label_key not in self.group_texts:
                    self.group_texts[label_key] = self.axes.text(
                        0, 0, "", ha="left", va="bottom", fontsize=10,
                        color=TEXT_COLOR, linespacing=1.4, zorder=4, clip_on=True,
                    )
                label = self.group_texts[label_key]
                label.set_position((left, y + group_height / 2 + 0.25))
                noun = "table" if node.count == 1 else "tables"
                label.set_text(f"{node.count:,} L{node.level} {noun}\n{node.used:,} used · {node.empty:,} empty")
                label.set_visible(pixels_per_row >= 8)
            else:
                polygons.append(self._rectangle(x, y, self.TABLE_WIDTH, height))
                colors.append(tint(EMPTY_COLOR if node.empty else TABLE_COLOR, node.changed))
                left_edges[node.key], right_edges[node.key] = x - self.TABLE_WIDTH / 2, x + self.TABLE_WIDTH / 2
        for node in visible_nodes:
            children = [child for child in node.children if child.key in drawn_y]
            y = drawn_y[node.key]
            if len(children) == 1:
                child = children[0]
                segments.append([(right_edges[node.key], y), (left_edges[child.key], drawn_y[child.key])])
            elif children:
                joint_x = node.x + self.COLUMN_SPACING * 0.52
                child_ys = [drawn_y[child.key] for child in children]
                segments.append([(right_edges[node.key], y), (joint_x, y)])
                segments.append([(joint_x, min([y] + child_ys)), (joint_x, max([y] + child_ys))])
                segments.extend([(joint_x, drawn_y[child.key]), (left_edges[child.key], drawn_y[child.key])] for child in children)
        for key in list(self.group_texts):
            if key not in visible_labels:
                self.group_texts.pop(key).remove()
        self.tables.set_verts(polygons)
        self.tables.set_facecolors(colors)
        self.groups.set_verts(group_polygons)
        self.groups.set_facecolors(group_colors)
        self.edges.set_segments(segments)
        self.edges.set_linewidth(min(0.65, pixels_per_row * 72 / self.figure.dpi * 0.35))
        self._draw_info(domain)
        sequence = self.playback.replay.sequence
        label = "Before trace" if sequence < 0 else f"Sequence {sequence:,}"
        self.figure.suptitle(
            f"Page-table trace replay   |   {label}", x=0.04, ha="left",
            fontsize=16, color=TEXT_COLOR, weight="bold",
        )

    def _make_table(self, rows, columns, bbox, widths):
        table = self.info_axes.table(
            cellText=rows, colLabels=columns, colWidths=widths, cellLoc="left", bbox=bbox,
        )
        table.auto_set_font_size(False)
        table.set_fontsize(11)
        for (row, column), cell in table.get_celld().items():
            cell.PAD = 0.10
            cell.set_edgecolor("#e1e7ec")
            cell.set_linewidth(0.7)
            text = cell.get_text()
            text.set_color(TEXT_COLOR)
            if row == 0:
                cell.set_facecolor("#e9eff4")
                text.set_weight("bold")
            else:
                cell.set_facecolor("#f5f8fa" if row % 2 else "white")
            if column:
                text.set_ha("right")
                if row:
                    text.set_fontfamily("monospace")
            else:
                text.set_ha("left")
        return table

    @staticmethod
    def _set_cell(table, row, column, value):
        text = table[row, column].get_text()
        if text.get_text() != value:
            text.set_text(value)

    def _draw_info(self, domain: int | None) -> None:
        replay = self.playback.replay
        stats = replay.stats(domain) if domain in replay.domains else {}
        counts = self.playback.mapping_counts.get(domain, {})
        signature = (domain, replay.page_size, replay.levels, stats, tuple(sorted(counts.items())))
        if signature == self._info_signature:
            return
        self._info_signature = signature
        values = [
            str(domain) if domain is not None else "—",
            size_label(replay.page_size) if replay.page_size else "—",
            str(replay.levels) if replay.levels else "—",
        ]
        per_level = stats.get("per_level")
        if stats:
            total = sum(level["num_pgtables"] for level in per_level) if per_level is not None else stats["num_pgtables"]
            empty = sum(level["num_empty_pgtables"] for level in per_level) if per_level is not None else stats["num_empty_pgtables"]
            values += [
                size_label(stats["mapping_size"]), f"{total:,}", size_label(total * replay.page_size),
                "—", f"{empty:,}",
                size_label(empty * replay.page_size), f"{stats['num_maps']:,}",
                f"{stats['num_unmaps']:,}", f"{stats['sequence']:,}",
            ]
        else:
            values += ["—"] * 9
        values[6] = f"{sum(counts.values()):,}" if domain in replay.domains else "—"
        for row, value in enumerate(values, 1):
            self._set_cell(self.stats_table, row, 1, value)
        if self.mapping_table is not None:
            for row, size in enumerate(self.mapping_sizes, 1):
                value = f"{counts.get(size, 0):,}" if domain in replay.domains else "—"
                self._set_cell(self.mapping_table, row, 1, value)


class PageTableViewer:
    def __init__(
        self, playback: TracePlayback, domain: int | None, stride=1, fps=10, interactive=True,
        iova_range=None, compress=True,
    ) -> None:
        self.playback = playback
        self.domain = domain
        self.stride = stride
        self.playing = False
        self.hover_iova = None
        self._draw_index = None
        self.figure = plt.figure(figsize=(16, 10), facecolor="white")
        tree_rect = [0.035, 0.445, 0.65, 0.385] if interactive else [0.035, 0.34, 0.65, 0.49]
        info_rect = [0.72, 0.30, 0.26, 0.55] if interactive else [0.72, 0.15, 0.26, 0.70]
        overview_rect = [0.125, 0.30, 0.55, 0.045] if interactive else [0.125, 0.18, 0.55, 0.045]
        self.renderer = TreeRenderer(
            self.figure, self.figure.add_axes(tree_rect), self.figure.add_axes(info_rect),
            playback, compress=compress,
        )
        self.overview = IOVAOverview(
            self.figure.add_axes(overview_rect), playback, size_label, bounds=iova_range,
        )
        self.renderer.highlight_window = max(3, stride)
        self.figure.legend(
            handles=[
                Patch(facecolor=TABLE_COLOR, label="Used table"),
                Patch(facecolor=EMPTY_COLOR, label="Empty table"),
                Patch(facecolor="#edf1f5", label="Unmapped IOVA"),
            ],
            loc="lower left", bbox_to_anchor=(0.035, 0.405 if interactive else 0.30),
            ncol=3, frameon=False, fontsize=9, columnspacing=1.2,
        )
        self.view_hint = "   ·   Scroll to zoom; Shift+scroll to pan" if interactive else ""
        self.tree_caption = self.figure.text(
            0.04, 0.915 if interactive else 0.035, "",
            fontsize=9, color="#526579",
        )
        self.widgets = []
        self.slider = None
        self.tree_scroll = None
        if interactive:
            self._add_controls(fps)
            self.figure.canvas.mpl_connect("motion_notify_event", self._motion)
            self.figure.canvas.mpl_connect("scroll_event", self._scroll)
            self.figure.canvas.mpl_connect("button_press_event", self._click)
            self.figure.canvas.mpl_connect("key_press_event", self._key)
            self.figure.canvas.mpl_connect("close_event", lambda event: self.timer.stop())
        self._draw()

    def _draw(self) -> None:
        if self._draw_index is not None:
            if self.playback.index > self._draw_index:
                self.renderer.highlight_window = max(3, self.playback.index - self._draw_index)
            elif self.playback.index < self._draw_index:
                self.renderer.highlight_window = 3
        self._draw_index = self.playback.index
        caption = (
            "Each parent has one growing leaf-table bar; green = used, red = empty · logarithmic size"
            if self.renderer.compress else "Individual page tables; green = used, red = empty"
        ) + self.view_hint
        if self.tree_caption.get_text() != caption:
            self.tree_caption.set_text(caption)
        self.renderer.draw(self.domain)
        self.overview.draw(self.domain, self.hover_iova)
        if self.tree_scroll is not None:
            fraction = self.renderer.view_fraction(self.domain)
            self.tree_scroll.ax.set_visible(fraction is not None)
            if fraction is not None:
                self.tree_scroll.eventson = False
                self.tree_scroll.set_val(fraction)
                self.tree_scroll.eventson = True

    def _add_controls(self, fps: int) -> None:
        self.tree_scroll = Slider(
            self.figure.add_axes([0.693, 0.445, 0.009, 0.385]), "", 0, 1,
            valinit=1, orientation="vertical",
        )
        self.tree_scroll.valtext.set_visible(False)
        self.tree_scroll.drawon = False
        self.tree_scroll.on_changed(self._pan_tree)
        self.widgets.append(self.tree_scroll)
        for x, label, callback in [
            (0.04, "Restart", lambda event: self.seek(-1)),
            (0.16, "Previous", lambda event: self.previous()),
            (0.28, "Play", lambda event: self.toggle_play()),
            (0.40, "Next", lambda event: self.next()),
            (0.53, "Reset view", lambda event: self.reset_view()),
            (0.65, "Individual" if self.renderer.compress else "Count bars", lambda event: self.toggle_compression()),
        ]:
            button = Button(self.figure.add_axes([x, 0.09, 0.10, 0.045]), label)
            button.on_clicked(callback)
            self.widgets.append(button)
            if label == "Play":
                self.play_button = button
            elif label in ("Individual", "Count bars"):
                self.compression_button = button
        self.slider = Slider(
            self.figure.add_axes([0.10, 0.18, 0.59, 0.025]), "Tree step",
            -1, max(0, len(self.playback.domain_frames.get(self.domain, [])) - 1),
            valinit=self.playback.step_index(self.domain), valstep=1,
        )
        self.slider.drawon = False
        self.slider.on_changed(self._seek_step)
        speed = Slider(
            self.figure.add_axes([0.13, 0.04, 0.34, 0.02]), "Changes/frame",
            1, max(100, self.stride * 10), valinit=self.stride, valstep=1,
        )
        speed.on_changed(self._speed)
        self.widgets += [self.slider, speed]
        if self.playback.domains:
            labels = [str(domain) for domain in self.playback.domains]
            radios = RadioButtons(
                self.figure.add_axes([0.79, 0.06, 0.17, 0.21]), labels,
                active=self.playback.domains.index(self.domain),
            )
            radios.ax.set_title("Domain", fontsize=10)
            radios.on_clicked(self._domain)
            self.widgets.append(radios)
        self.timer = self.figure.canvas.new_timer(interval=max(1, round(1000 / fps)))
        self.timer.add_callback(self._tick)

    def redraw(self) -> None:
        self._draw()
        if self.slider is not None:
            maximum = max(0, len(self.playback.domain_frames.get(self.domain, [])) - 1)
            if self.slider.valmax != maximum:
                self.slider.valmax = maximum
                self.slider.ax.set_xlim(-1, maximum)
            step = self.playback.step_index(self.domain)
            if self.slider.val != step:
                self.slider.eventson = False
                self.slider.set_val(step)
                self.slider.eventson = True
        self.figure.canvas.draw_idle()

    def _seek_step(self, value) -> None:
        frames = self.playback.domain_frames.get(self.domain, [])
        step = int(value)
        self.seek(frames[step] if 0 <= step < len(frames) else -1)

    def seek(self, index: int) -> None:
        self.pause()
        self.playback.seek(index)
        self.redraw()

    def _speed(self, value) -> None:
        self.stride = int(value)
        self.renderer.highlight_window = max(3, self.stride)

    def next(self) -> None:
        self.seek(self.playback.next_index(self.domain))

    def previous(self) -> None:
        self.seek(self.playback.previous_index(self.domain))

    def pause(self) -> None:
        self.playing = False
        if hasattr(self, "timer"):
            self.timer.stop()
            self.play_button.label.set_text("Play")

    def toggle_play(self) -> None:
        if self.playing:
            self.pause()
        else:
            self.playing = True
            self.play_button.label.set_text("Pause")
            self.timer.start()
        self.figure.canvas.draw_idle()

    def _tick(self) -> None:
        target = self.playback.next_index(self.domain, self.stride)
        if target == self.playback.index:
            self.pause()
        else:
            self.playback.seek(target)
        self.redraw()

    def _domain(self, label: str) -> None:
        self.pause()
        self.domain = int(label)
        self.renderer.fit(self.domain)
        self.hover_iova = None
        self.redraw()

    def toggle_compression(self) -> None:
        self.pause()
        self.renderer.compress = not self.renderer.compress
        self.renderer.fit(self.domain)
        if hasattr(self, "compression_button"):
            self.compression_button.label.set_text("Individual" if self.renderer.compress else "Count bars")
        self.redraw()

    def _pan_tree(self, value) -> None:
        self.pause()
        self.renderer.pan_to(self.domain, value)
        self.redraw()

    def reset_view(self) -> None:
        self.renderer.fit(self.domain)
        self.redraw()

    def _motion(self, event) -> None:
        address = None
        if event.inaxes is self.overview.axes and event.xdata is not None:
            address = self.overview.address_at(event.xdata)
        if address != self.hover_iova:
            self.hover_iova = address
            self.overview.draw(self.domain, self.hover_iova)
            self.figure.canvas.draw_idle()

    def _scroll(self, event) -> None:
        if event.inaxes is not self.renderer.axes or event.ydata is None or self.renderer.view_root is None:
            return
        self.pause()
        low, high = self.renderer.axes.get_ylim()
        if event.key == "shift":
            fraction = self.renderer.view_fraction(self.domain)
            if fraction is not None:
                bottom, top = self.renderer.bounds[self.domain][1]
                delta = (high - low) * 0.2 / max(1, top - bottom - (high - low))
                self.renderer.pan_to(self.domain, min(1, max(0, fraction + (delta if event.button == "up" else -delta))))
        else:
            factor = 0.75 if event.button == "up" else 1 / 0.75
            bottom, top = self.renderer.bounds[self.domain][1]
            span = min(top - bottom, max(4, (high - low) * factor))
            anchor = event.ydata
            new_low = anchor - (anchor - low) * span / (high - low)
            new_low = min(top - span, max(bottom, new_low))
            self.renderer.fit_all = False
            self.renderer.axes.set_ylim(new_low, new_low + span)
        self.redraw()

    def _click(self, event) -> None:
        if event.inaxes is self.renderer.axes and event.dblclick:
            self.reset_view()

    def _key(self, event) -> None:
        if event.key == "right":
            self.next()
        elif event.key == "left":
            self.previous()
        elif event.key == " ":
            self.toggle_play()
        elif event.key == "home":
            self.seek(-1)
        elif event.key == "f":
            self.reset_view()

    def save(self, path: Path, end_index: int, fps: int, dpi: int) -> None:
        if path.suffix.lower() == ".png":
            self.figure.savefig(path, dpi=dpi, facecolor="white")
            return
        writer = animation.PillowWriter(fps=fps)
        if path.suffix.lower() == ".mp4":
            if not animation.writers.is_available("ffmpeg"):
                raise RuntimeError("MP4 export requires FFmpeg on PATH")
            writer = animation.FFMpegWriter(fps=fps)
            # Keep every table discrete and fit the complete trace from frame one.
            self.renderer.compress = False
            self.renderer.fit(self.domain)
        frames = self.playback.frame_indices(
            self.domain, self.playback.index, end_index, self.stride,
        )
        with writer.saving(self.figure, str(path), dpi=dpi):
            for index in frames:
                self.playback.seek(index)
                self._draw()
                writer.grab_frame(facecolor="white")


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "Each parent has one continuous leaf-table bar, growing as leaf tables are allocated.\n"
            "The IOVA strip shows currently mapped address ranges.\n"
            "Map/unmap changes the green/red fill without regrouping; intermediate branches stay separate.\n"
            "Use Individual/Count bars to switch representations manually.\n"
            "Hover over IOVA for address details; automatic bounds use trace extents.\n"
            "Scroll to zoom; Shift+scroll or the vertical slider pans through tall trees.\n"
            "The initial view fits the whole trace; playback keeps this scale as the tree grows.\n"
            "MP4 exports use individual tables fitted to the complete trace.\n"
            "Double-click the tree or press F to restore the whole-tree view.\n"
            "Left/Right step through tree changes, Space toggles play, Home restarts.\n"
            "Metadata-only records are applied without creating animation frames.\n"
            "Playback reads trace events from disk. MP4 export requires FFmpeg on PATH.\n"
            "Default batching targets about one minute; --stride 1 shows every tree change."
        ),
    )
    parser.add_argument("trace", type=Path)
    parser.add_argument("--domain", type=int, help="domain to display; defaults to the first")
    parser.add_argument("--sequence", type=int, help="initial trace sequence")
    parser.add_argument("--end-sequence", type=int, help="last sequence for animation export")
    parser.add_argument("--stride", type=int, help="tree changes per frame; default targets about 60 seconds")
    parser.add_argument("--fps", type=int, default=10)
    parser.add_argument("--no-compress", action="store_true", help="show every table separately instead of leaf-table count bars")
    parser.add_argument(
        "--iova-range", nargs=2, type=parse_address, metavar=("START", "END"),
        help="fixed IOVA range, end exclusive; accepts bytes, hex, or sizes, e.g. 0 2GiB",
    )
    parser.add_argument("--output", type=Path, help="save .png, .gif, or .mp4 instead of opening a window")
    parser.add_argument("--dpi", type=int, default=120)
    parser.add_argument("--page-size", type=int, choices=(4096, 16384), help="for older traces")
    parser.add_argument("--levels", type=int, choices=range(1, 5), help="for older traces")
    args = parser.parse_args()
    if min(args.fps, args.dpi) < 1 or (args.stride is not None and args.stride < 1):
        parser.error("stride, fps, and dpi must be positive")
    if args.iova_range and (args.iova_range[0] < 0 or args.iova_range[1] <= args.iova_range[0]):
        parser.error("--iova-range requires 0 <= START < END")
    if (args.page_size is None) != (args.levels is None):
        parser.error("--page-size and --levels must be provided together")
    if args.output and args.output.suffix.lower() not in (".png", ".gif", ".mp4"):
        parser.error("--output must end in .png, .gif, or .mp4")
    if args.output:
        plt.switch_backend("Agg")
    events = None
    try:
        events = TraceFile(args.trace)
        config = next((event for event in events if event["event"] == "iommu_config"), None)
        if events and config is None and args.page_size is None:
            parser.error("older traces require --page-size and --levels")
        playback = TracePlayback(events, args.page_size, args.levels)
        domain = args.domain
        if domain is None:
            domain = playback.domains[0] if playback.domains else None
        if domain is not None and domain not in playback.domains:
            parser.error(f"domain {domain} is absent from the trace")
        frames = playback.domain_frames.get(domain, [])
        start = playback.sequence_index(args.sequence) if args.sequence is not None else (frames[0] if frames else -1)
        end = playback.sequence_index(args.end_sequence) if args.end_sequence is not None else len(events) - 1
        if end < start:
            parser.error("--end-sequence precedes the starting sequence")
        stride = args.stride if args.stride is not None else playback.auto_stride(domain, start, end, args.fps)
        playback.seek(start)
        viewer = PageTableViewer(
            playback, domain, stride, args.fps,
            interactive=args.output is None, iova_range=args.iova_range, compress=not args.no_compress,
        )
        if args.output:
            viewer.save(args.output, end, args.fps, args.dpi)
            plt.close(viewer.figure)
            print(f"Saved {args.output}")
        else:
            plt.show()
    except (OSError, UnicodeError, TraceFormatError, RuntimeError) as error:
        print(error, file=sys.stderr)
        return 1
    finally:
        if events is not None:
            events.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
