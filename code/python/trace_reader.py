"""Read the JSONL events emitted by pgtable_sim::Trace.

read_trace() streams dictionaries in sequence order without loading the entire trace. Extra fields are preserved. The global iommu_config event carries the
page size and page-table depth for replay.
"""

from __future__ import annotations

import argparse
from collections import Counter
from collections.abc import Iterator
import json
from pathlib import Path
import sys
from typing import Any


class TraceFormatError(ValueError):
    """A JSON decoding error, with its source path and line number."""


def read_trace(path: str | Path) -> Iterator[dict[str, Any]]:
    """Stream C++ events as dictionaries, preserving their payloads and order.

    Blank lines are skipped. JSON decoding errors include the source line.
    """
    path = Path(path)
    with path.open(encoding="utf-8") as source:
        for line_number, line in enumerate(source, start=1):
            if not line.strip():
                continue
            try:
                event = json.loads(line)
            except json.JSONDecodeError as error:
                raise TraceFormatError(f"{path}:{line_number}: {error}") from error
            yield event


def main() -> int:
    parser = argparse.ArgumentParser(description="Summarize a simulator JSONL trace.")
    parser.add_argument("trace", type=Path, help="JSONL trace file")
    args = parser.parse_args()

    counts: Counter[str] = Counter()
    domains: set[int] = set()
    try:
        for event in read_trace(args.trace):
            counts[event["event"]] += 1
            if event["event"] != "iommu_config":
                domains.add(event["domain"])
    except (OSError, UnicodeError, TraceFormatError) as error:
        print(error, file=sys.stderr)
        return 1

    print(f"Events: {sum(counts.values())}")
    print(f"Domains: {', '.join(map(str, sorted(domains))) or '(none)'}")
    for event_name, count in sorted(counts.items()):
        print(f"  {event_name}: {count}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
