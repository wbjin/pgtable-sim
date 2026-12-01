"""Read the JSONL events emitted by pgtable_sim::Trace.

read_trace() streams dictionaries in sequence order without loading the entire trace. Extra fields are preserved. The global iommu_config event carries the
page size and page-table depth for replay.
"""

from __future__ import annotations

import argparse
from array import array
from bisect import bisect_right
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


class TraceFile:
    """Read events on demand with a sparse file index, without caching history.

    Iteration uses its own stream. Indexed forward replay reuses one cursor;
    backward jumps start at the nearest checkpoint. Indices count JSON events,
    so blank lines behave exactly as they do in read_trace().
    """

    INDEX_STRIDE = 4096

    def __init__(self, path: str | Path):
        self.path = Path(path)
        self._offsets = array("Q")
        self._sequences = array("Q")
        self._line_numbers = array("Q")
        self._length = 0
        self._cursor = None
        self._next_index = 0
        self._line_number = 0
        offset = 0
        with self.path.open("rb") as source:
            for number, line in enumerate(source, 1):
                if line.strip():
                    if self._length % self.INDEX_STRIDE == 0:
                        self._offsets.append(offset)
                        self._line_numbers.append(number - 1)
                        self._sequences.append(self._parse(line, number)["sequence"])
                    self._length += 1
                offset += len(line)

    def _parse(self, line, number):
        try:
            return json.loads(line)
        except json.JSONDecodeError as error:
            raise TraceFormatError(f"{self.path}:{number}: {error}") from error

    def __len__(self):
        return self._length

    def __iter__(self):
        return read_trace(self.path)

    def __getitem__(self, index):
        if index < 0:
            index += self._length
        if not 0 <= index < self._length:
            raise IndexError(index)
        if self._cursor is None:
            self._cursor = self.path.open("rb")
            self._next_index = -1
        if index != self._next_index:
            checkpoint = index // self.INDEX_STRIDE
            self._cursor.seek(self._offsets[checkpoint])
            self._next_index = checkpoint * self.INDEX_STRIDE
            self._line_number = self._line_numbers[checkpoint]
        while True:
            line = self._cursor.readline()
            if not line:
                raise TraceFormatError(f"{self.path}: trace changed during playback")
            self._line_number += 1
            if not line.strip():
                continue
            current = self._next_index
            self._next_index += 1
            if current == index:
                return self._parse(line, self._line_number)

    def sequence_index(self, sequence):
        checkpoint = bisect_right(self._sequences, sequence) - 1
        if checkpoint < 0:
            return -1
        start = checkpoint * self.INDEX_STRIDE
        end = min(start + self.INDEX_STRIDE, self._length)
        result = start - 1
        for index in range(start, end):
            if self[index]["sequence"] > sequence:
                break
            result = index
        return result

    def close(self):
        if self._cursor is not None:
            self._cursor.close()
            self._cursor = None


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
