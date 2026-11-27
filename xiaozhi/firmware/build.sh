#!/usr/bin/env bash
set -euo pipefail

firmware_dir="$(cd "$(dirname "$0")" && pwd)"
repo_dir="$(cd "$firmware_dir/../.." && pwd)"
source_dir="$repo_dir/.build/firmware"
upstream=https://github.com/78/xiaozhi-esp32.git
revision=92d400d6374bbe750e0a0188fa969fc4042820c2
board=waveshare/esp32-s3-touch-amoled-1.75
variant=esp32-s3-touch-amoled-1.75c-deepseek

if ! command -v idf.py >/dev/null || [[ -z "${IDF_PATH:-}" ]]; then
    printf '%s\n' 'Run the ESP-IDF 6.1.1 export.sh before building.' >&2
    exit 1
fi

mkdir -p "$source_dir"
if [[ ! -d "$source_dir/.git" ]]; then
    git -C "$source_dir" init --quiet
fi
if ! git -C "$source_dir" rev-parse --verify HEAD >/dev/null 2>&1; then
    git -C "$source_dir" fetch --depth=1 "$upstream" "$revision"
    git -C "$source_dir" checkout --quiet --detach FETCH_HEAD
fi
if [[ "$(git -C "$source_dir" rev-parse HEAD)" != "$revision" ]]; then
    printf 'Unexpected upstream revision in %s\n' "$source_dir" >&2
    exit 1
fi

patch="$firmware_dir/upstream.patch"
applied_patch="$source_dir/.git/esp32-applied.patch"
if ! git -C "$source_dir" apply --reverse --check "$patch" 2>/dev/null; then
    if [[ -f "$applied_patch" ]] && git -C "$source_dir" apply --reverse --check "$applied_patch" 2>/dev/null; then
        git -C "$source_dir" apply --reverse "$applied_patch"
    fi
    git -C "$source_dir" apply "$patch"
fi
cp "$patch" "$applied_patch"

board_dir="$source_dir/main/boards/$board"
cp -R "$firmware_dir/board/." "$board_dir/"
cp "$repo_dir/deepseek-usage/firmware/"* "$repo_dir/mac-dictation/firmware/"* "$board_dir/"
cp "$firmware_dir/dependencies.lock" "$source_dir/dependencies.lock"

exec python "$source_dir/scripts/build.py" "$board" --name "$variant" --language zh-CN --wake-word disabled
