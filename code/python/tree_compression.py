"""Build a stable drawing tree with a growing leaf-table bar per parent."""

from __future__ import annotations

from dataclasses import dataclass, field
from math import log2

if __package__:
    from .page_table_replay import PageTable
else:
    from page_table_replay import PageTable


@dataclass
class TreeView:
    level: int
    first: int
    end: int
    used: int
    empty: int
    changed: int
    aggregate: bool = False
    children: list[TreeView] = field(default_factory=list)
    x: float = 0
    y: float = 0
    rows: float = 1
    top: float = 0
    bottom: float = 0

    @property
    def count(self):
        return self.used + self.empty

    @property
    def weight(self):
        # Count controls the outline; map/unmap activity only changes its fill.
        return 1 + log2(self.count) if self.aggregate else 1

    @property
    def key(self):
        return self.level, self.first, self.aggregate


class CompressedTree:
    """Keep intermediate branches discrete and always summarize their leaf children.

    Each parent gets one bar from its first leaf table onwards. Its identity
    depends on the parent, not the first occupied slot or the usage pattern.
    No automatic folding/unfolding occurs when a table becomes used or empty.
    Explicitly disabling summaries still allows inspection of individual tables.
    """

    def __init__(self, playback):
        self.playback = playback
        self.view_cache = {}
        self.roots = {}

    def build(self, domain, compress=True):
        state = self.playback.replay.domains.get(domain)
        if state is None:
            return None
        if self.roots.get(domain) is not state.root:
            self.view_cache = {key: value for key, value in self.view_cache.items() if key[0] != domain}
            self.roots[domain] = state.root
        replay = self.playback.replay
        changes = self.playback.table_changes.get(domain, {})
        versions = self.playback.table_versions.get(domain, {})

        def normal(table):
            key = table.level, table.base_iova
            token = id(table), versions.get(key, -1), compress
            cache_key = (domain, *key)
            cached = self.view_cache.get(cache_key)
            if cached is not None and cached[0] == token:
                return cached[1]
            node = TreeView(
                table.level, table.base_iova, table.base_iova + replay.table_span(table.level),
                int(not table.empty), int(table.empty), changes.get(key, -1),
            )
            children = [entry for _, entry in sorted(table.entries.items()) if isinstance(entry, PageTable)]
            if compress and table.level == replay.levels - 2 and children:
                empty = sum(child.empty for child in children)
                node.children.append(TreeView(
                    table.level + 1, table.base_iova,
                    table.base_iova + replay.table_span(table.level),
                    len(children) - empty, empty,
                    versions.get(key, -1),
                    aggregate=True,
                ))
            else:
                node.children = [normal(child) for child in children]
            self.view_cache[cache_key] = token, node
            return node

        return normal(state.root)
