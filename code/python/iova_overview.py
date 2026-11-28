"""Address-space overview drawn from the current page-table replay tree."""

from __future__ import annotations

import re

from matplotlib.collections import PolyCollection
from matplotlib.ticker import FixedFormatter, FixedLocator

if __package__:
    from .page_table_replay import PageTableReplay
else:
    from page_table_replay import PageTableReplay


USED_COLOR = "#29965f"
BACKGROUND_COLOR = "#edf1f5"
FOCUS_COLOR = "#2563eb"
TEXT_COLOR = "#172b40"
UNITS = (("TiB", 1 << 40), ("GiB", 1 << 30), ("MiB", 1 << 20), ("KiB", 1 << 10), ("B", 1))


def parse_address(value: str) -> int:
    """Accept byte counts, hexadecimal addresses, or sizes such as 2GiB."""
    try:
        return int(value, 0)
    except ValueError:
        match = re.fullmatch(r"(\d+)\s*(TiB|GiB|MiB|KiB|B)", value, flags=re.IGNORECASE)
        if match is None:
            raise ValueError("expected bytes, a hexadecimal address, or a size such as 2GiB")
        units = {name.lower(): scale for name, scale in UNITS}
        return int(match[1]) * units[match[2].lower()]


def address_label(address: int) -> str:
    """Show an exact address as readable offsets instead of hexadecimal."""
    parts = []
    for unit, scale in UNITS:
        count, address = divmod(address, scale)
        if count:
            parts.append(f"{count:,} {unit}")
    return " + ".join(parts) or "0 B"


def integer_size_label(size: int) -> str:
    """Choose a binary unit that expresses the byte count as a whole number."""
    if size == 0:
        return "0 B"
    for unit, scale in UNITS:
        if size >= scale and size % scale == 0:
            return f"{size // scale:,} {unit}"
    return f"{size:,} B"


def iova_ticks(start: int, end: int, round_bounds: bool):
    """Choose integer ticks before converting their positions to plot fractions."""
    target_step = max(1, (end - start + 3) // 4)
    step = 1 << (target_step - 1).bit_length()
    if round_bounds:
        start = start // step * step
        end = (end + step - 1) // step * step
    ticks = list(range(start, end + 1, step))
    if ticks[-1] != end and 2 * (end - ticks[-1]) >= step:
        ticks.append(end)
    labels = [("+" if start else "") + integer_size_label(value - start) for value in ticks]
    return start, end, ticks, labels


def merge_ranges(ranges):
    """Coalesce adjacent mapped intervals for drawing, without changing state."""
    merged = []
    for start, end in sorted(ranges):
        if merged and start <= merged[-1][1]:
            merged[-1] = (merged[-1][0], max(end, merged[-1][1]))
        else:
            merged.append((start, end))
    return merged


class IOVAOverview:
    """Show currently mapped IOVA ranges on a fixed address ruler.

    Existing traces omit allocator bounds. The automatic extent includes all
    mapping ranges seen in the trace, rounded outward to whole tick intervals.
    It stays fixed during replay. Explicit bounds keep their exact endpoints.
    """

    def __init__(self, axes, playback, format_size, bounds=None) -> None:
        self.axes = axes
        self.playback = playback
        self.format_size = format_size
        self.explicit_bounds = bounds
        self.extents = {}
        self.start, self.end = 0, 1
        geometry = PageTableReplay(playback.replay.page_size, playback.replay.levels)
        for event in playback.events:
            name = event["event"]
            if name == "iommu_config":
                geometry.apply(event)
            elif name in ("mapping_added", "mapping_removed"):
                self._include(event["domain"], event["iova"], event["iova"] + event["span_bytes"])
        self.page_size = geometry.page_size or 1
        self._domain = object()
        self._mapping_signature = None
        self._mapped_ranges = []
        self._mapped_bytes = 0
        axes.set_xlim(0, 1)
        axes.set_ylim(0, 1)
        axes.set_yticks([])
        axes.tick_params(axis="x", labelsize=9, colors="#526579", length=3)
        for name, spine in axes.spines.items():
            spine.set_visible(name == "bottom")
            spine.set_color("#cbd5e1")
        axes.xaxis.set_major_locator(FixedLocator([0, 1]))
        axes.xaxis.set_major_formatter(FixedFormatter(["0 B", "1 B"]))
        axes.set_axisbelow(True)
        axes.grid(axis="x", color="#dbe3eb", linewidth=0.6)
        self.background = PolyCollection(
            [self._rectangle(0, 1, 0.1, 0.9)],
            facecolors=BACKGROUND_COLOR, edgecolors="none", zorder=0,
        )
        self.mapped = PolyCollection(
            [], facecolors=USED_COLOR, edgecolors=USED_COLOR, linewidths=3,
            antialiaseds=False, zorder=2,
        )
        for collection in (self.background, self.mapped):
            axes.add_collection(collection)
        self.cursor = axes.axvline(0, color=FOCUS_COLOR, linewidth=1.2, zorder=4)
        self.marker, = axes.plot(0, 1.035, marker="v", markersize=6, color=FOCUS_COLOR, clip_on=False, zorder=5)
        self.title = axes.text(
            -0.165, 1.36, "IOVA overview", transform=axes.transAxes,
            fontsize=12, weight="bold", color=TEXT_COLOR,
        )
        self.extent_text = axes.text(
            1, 1.36, "", transform=axes.transAxes, ha="right", fontsize=9, color="#526579",
        )
        axes.text(-0.015, 0.5, "Mapped IOVA", transform=axes.transAxes, ha="right", va="center", fontsize=10, color=TEXT_COLOR)
        self.detail = axes.text(-0.165, -0.65, "", transform=axes.transAxes, va="top", fontsize=9, color="#526579", linespacing=1.5)

    def _include(self, domain, start, end):
        low, high = self.extents.get(domain, (start, end))
        self.extents[domain] = min(low, start), max(high, end)

    @staticmethod
    def _rectangle(start, end, low, high):
        return [(start, low), (end, low), (end, high), (start, high)]

    def address_at(self, fraction):
        address = self.start + int(max(0, min(1, fraction)) * (self.end - self.start))
        address = min(address, self.end - 1)
        return max(self.start, address // self.page_size * self.page_size)

    def _band(self, start, end, low, high):
        start, end = max(start, self.start), min(end, self.end)
        if start >= end:
            return None
        span = self.end - self.start
        return self._rectangle((start - self.start) / span, (end - self.start) / span, low, high)

    def draw(self, domain, hover_iova=None):
        if domain != self._domain:
            start, end = self.explicit_bounds or self.extents.get(domain, (0, self.page_size))
            self.start, self.end, self.tick_values, labels = iova_ticks(
                start, end, round_bounds=self.explicit_bounds is None,
            )
            positions = [(value - self.start) / (self.end - self.start) for value in self.tick_values]
            self.axes.xaxis.set_major_locator(FixedLocator(positions))
            self.axes.xaxis.set_major_formatter(FixedFormatter(labels))
            self._domain = domain
            origin = "Selected range" if self.explicit_bounds else "Display range"
            label = f"{origin}: {integer_size_label(self.end - self.start)}"
            if self.start:
                label += f" · offsets from {address_label(self.start)}"
            else:
                label += " · starts at 0"
            if not self.explicit_bounds and domain not in self.extents:
                label = "No address activity in trace"
            self.extent_text.set_text(label)
        state = self.playback.replay.domains.get(domain)
        event = self.playback.mapping_events.get(domain)
        signature = (domain, id(state), event["sequence"] if event else -1)
        if signature != self._mapping_signature:
            # Do not scan retained empty page tables to find one live mapping.
            self._mapped_ranges = merge_ranges(
                (mapping.iova, mapping.iova + mapping.span_bytes)
                for mapping in state.mappings.values()
            ) if state is not None else []
            mapped_bands = [self._band(start, end, 0.1, 0.9) for start, end in self._mapped_ranges]
            self.mapped.set_verts([band for band in mapped_bands if band is not None])
            self._mapped_bytes = sum(end - start for start, end in self._mapped_ranges)
            self._mapping_signature = signature
        visible = hover_iova is not None and self.start <= hover_iova < self.end
        self.cursor.set_visible(visible)
        self.marker.set_visible(visible)
        if visible:
            x = (hover_iova - self.start) / (self.end - self.start)
            self.cursor.set_xdata([x, x])
            self.marker.set_data([x], [1.035])
        message = f"Mapped: {self.format_size(self._mapped_bytes)}. Very narrow ranges use a visible green outline."
        if hover_iova is not None:
            status = "mapped" if any(start <= hover_iova < end for start, end in self._mapped_ranges) else "unmapped"
            message = f"IOVA: {address_label(hover_iova)} · {status}\n" + message
        self.detail.set_text(message)
