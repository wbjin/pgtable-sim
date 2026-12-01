"""Maintain the tree needed to draw simulator trace events.

Statistics are taken directly from C++ op_complete and iommu_stats records.
Removing a mapping retains its allocated table for subsequent frames.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass, field
from pathlib import Path
import sys
from typing import Any

if __package__:
    from .trace_reader import TraceFormatError, read_trace
else:
    from trace_reader import TraceFormatError, read_trace


@dataclass(frozen=True)
class Mapping:
    """One contiguous mapped run, possibly covering several table entries."""

    iova: int
    paddr: int
    span_bytes: int


@dataclass
class PageTable:
    level: int
    base_iova: int
    entries: dict[int, PageTable | Mapping] = field(default_factory=dict)

    @property
    def empty(self) -> bool:
        return not self.entries


@dataclass
class DomainState:
    root: PageTable
    tables: dict[tuple[int, int], PageTable]
    reported_stats: dict[str, Any] = field(default_factory=dict)
    # Rendering index: these are the same Mapping objects held by table entries.
    mappings: dict[int, Mapping] = field(default_factory=dict)


class PageTableReplay:
    """Apply C++ events and expose each domain's tree for rendering.

    Geometry comes from iommu_config. Explicit geometry supports older traces.
    DMA completion events remain available through last_event for playback.
    """

    def __init__(self, page_size: int | None = None, levels: int | None = None) -> None:
        self._fallback_geometry = (page_size, levels)
        self.reset()

    def _set_geometry(self, page_size: int, levels: int) -> None:
        self.page_size = page_size
        self.levels = levels
        self.entries_per_table = page_size // 8

    def reset(self) -> None:
        """Return to the initial frame so events can be replayed again."""
        self.page_size, self.levels = self._fallback_geometry
        self.entries_per_table = None
        if self.page_size is not None:
            self._set_geometry(self.page_size, self.levels)
        self.domains: dict[int, DomainState] = {}
        self.sequence = -1
        self.last_event: dict[str, Any] | None = None

    def block_size(self, level: int) -> int:
        return self.page_size * self.entries_per_table ** (self.levels - level - 1)

    def table_span(self, level: int) -> int:
        return self.block_size(level) * self.entries_per_table

    def stats(self, domain_id: int) -> dict[str, Any]:
        """Return the latest C++ statistics event, or {} before the first report.

        sequence identifies when these statistics were reported. Per-level
        counts are present when the latest report is an iommu_stats event.
        """
        return self.domains[domain_id].reported_stats

    def apply(self, event: dict[str, Any]) -> None:
        """Advance the drawing state using an event from the C++ trace."""
        event_name = event["event"]
        if event_name == "iommu_config":
            self._set_geometry(event["page_size"], event["levels"])
        elif event_name == "table_alloc":
            self._allocate_table(event)
        elif event_name in ("mapping_added", "mapping_removed"):
            self._change_mapping(event)
        elif event_name in ("op_complete", "iommu_stats"):
            # Failed calls can report a domain that has no allocated root.
            domain = self.domains.get(event["domain"])
            if domain is not None:
                domain.reported_stats = event
        self.sequence = event["sequence"]
        self.last_event = event

    def _table(self, domain: DomainState, level: int, iova: int) -> PageTable:
        span = self.table_span(level)
        return domain.tables[(level, iova // span * span)]

    def _allocate_table(self, event: dict[str, Any]) -> None:
        domain_id, level, base = event["domain"], event["level"], event["iova"]
        table = PageTable(level, base)
        if level == 0:
            self.domains[domain_id] = DomainState(table, {(level, base): table})
        else:
            domain = self.domains[domain_id]
            parent = self._table(domain, level - 1, base)
            index = (base - parent.base_iova) // self.block_size(parent.level)
            parent.entries[index] = table
            domain.tables[(level, base)] = table

    def _change_mapping(self, event: dict[str, Any]) -> None:
        domain = self.domains[event["domain"]]
        table = self._table(domain, event["level"], event["iova"])
        entry_size = self.block_size(table.level)
        start = event["iova"]
        span = event["span_bytes"]
        end = start + span

        def remove(mapping):
            del table.entries[(mapping.iova - table.base_iova) // entry_size]
            del domain.mappings[mapping.iova]

        def insert(mapping):
            table.entries[(mapping.iova - table.base_iova) // entry_size] = mapping
            domain.mappings[mapping.iova] = mapping

        if event["event"] == "mapping_added":
            # Keep contiguous entries as ranges instead of expanding them into
            # hundreds of Python objects. This also works with older traces.
            paddr = event["paddr"]
            for entry in list(table.entries.values()):
                if not isinstance(entry, Mapping):
                    continue
                if entry.iova + entry.span_bytes == start and entry.paddr + entry.span_bytes == paddr:
                    remove(entry)
                    start, paddr = entry.iova, entry.paddr
                elif end == entry.iova and paddr + end - start == entry.paddr:
                    remove(entry)
                    end = entry.iova + entry.span_bytes
            insert(Mapping(start, paddr, end - start))
        else:
            # A partial unmap may split a previously combined range. Retain
            # both surviving sides with their corresponding physical offsets.
            for entry in list(table.entries.values()):
                if not isinstance(entry, Mapping):
                    continue
                entry_end = entry.iova + entry.span_bytes
                if entry_end <= start or entry.iova >= end:
                    continue
                remove(entry)
                if entry.iova < start:
                    insert(Mapping(entry.iova, entry.paddr, start - entry.iova))
                if entry_end > end:
                    insert(Mapping(end, entry.paddr + end - entry.iova, entry_end - end))


def main() -> int:
    parser = argparse.ArgumentParser(description="Replay a simulator page-table trace.")
    parser.add_argument("trace", type=Path, help="JSONL trace file")
    parser.add_argument(
        "--page-size", type=int, choices=(4096, 16384), help="fallback for older traces"
    )
    parser.add_argument(
        "--levels", type=int, choices=range(1, 5), help="fallback for older traces"
    )
    args = parser.parse_args()
    if (args.page_size is None) != (args.levels is None):
        parser.error("--page-size and --levels must be provided together")

    replay = PageTableReplay(args.page_size, args.levels)
    try:
        for event in read_trace(args.trace):
            replay.apply(event)
    except (OSError, UnicodeError, TraceFormatError) as error:
        print(error, file=sys.stderr)
        return 1

    print(f"Replayed through sequence {replay.sequence} across {len(replay.domains)} domains")
    for domain_id in sorted(replay.domains):
        stats = replay.stats(domain_id)
        if not stats:
            print(f"Domain {domain_id}: statistics have not been reported")
            continue
        print(
            f"Domain {domain_id}: {stats['mapping_size']} mapped bytes "
            f"(reported at sequence {stats['sequence']})"
        )
        if "per_level" in stats:
            for level, counts in enumerate(stats["per_level"]):
                print(
                    f"  L{level}: {counts['num_pgtables']} tables, "
                    f"{counts['num_empty_pgtables']} empty"
                )
        else:
            print(
                f"  {stats['num_pgtables']} tables, "
                f"{stats['num_empty_pgtables']} empty"
            )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
