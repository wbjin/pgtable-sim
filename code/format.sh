#!/usr/bin/env bash

set -euo pipefail

repository_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${repository_root}"

case "${1:---check}" in
    --check)
        arguments=(--dry-run --Werror)
        ;;
    --write)
        arguments=(-i)
        ;;
    *)
        echo "Usage: scripts/format.sh [--check|--write]" >&2
        exit 2
        ;;
esac

formatter="${CLANG_FORMAT:-clang-format}"
if ! command -v "${formatter}" >/dev/null 2>&1; then
    echo "clang-format was not found. Set CLANG_FORMAT to its path." >&2
    exit 1
fi

files=()
for directory in code; do
    [[ -d "${directory}" ]] || continue
    while IFS= read -r -d '' file; do
        files+=("${file}")
    done < <(find "${directory}" -type f \
        \( -name '*.cpp' -o -name '*.hpp' -o -name '*.cc' -o -name '*.hh' \) \
        -print0)
done

if [[ ${#files[@]} -eq 0 ]]; then
    echo "No C++ files found."
    exit 0
fi

"${formatter}" --style=file "${arguments[@]}" "${files[@]}"
