#!/usr/bin/env bash
set -euo pipefail

project_dir="$(cd "$(dirname "$0")" && pwd)"
repo_dir="$(cd "$project_dir/../.." && pwd)"
sdk_dir="${CONNECTIQ_SDK:-$repo_dir/.local/connectiq-sdk}"
signing_key="${CONNECTIQ_KEY:-$repo_dir/.local/keys/connectiq-developer.der}"
export PATH="/opt/homebrew/opt/openjdk@17/bin:$PATH"

[[ -x "$sdk_dir/bin/connectiq" && -x "$sdk_dir/bin/monkeydo" && -x "$sdk_dir/bin/monkeyc" ]] ||
    { echo "Connect IQ SDK missing: $sdk_dir" >&2; exit 1; }
[[ -f "$signing_key" ]] || { echo "Connect IQ signing key missing: $signing_key" >&2; exit 1; }

# Compile a separate simulator-only project with 1.5 / 3.0 mi sample data.
# The production PRG is never changed by this script.
preview_dir="$project_dir/build/simulator-preview"
mkdir -p "$preview_dir/source" "$preview_dir/resources"
cp "$project_dir/manifest.xml" "$project_dir/monkey.jungle" "$preview_dir/"
rsync -a --delete "$project_dir/resources/" "$preview_dir/resources/"
python3 - "$project_dir/source/RunClubBridge.mc" "$preview_dir/source/RunClubBridge.mc" <<'PY'
from pathlib import Path
import os
import sys
source = Path(sys.argv[1]).read_text()
old = 'var saved = Storage.getValue("weekly_goal");'
pace = "null" if os.getenv("RUNCLUB_PREVIEW_PACE") == "any" else "480"
new = f'var saved = ["Preview", "orange", "mi", "2026-12-20", 2414.016, 4828.032, {pace}, false, Time.now().value()];'
assert source.count(old) == 1
source = source.replace(old, new)
old = 'if (loading) { return; }'
assert source.count(old) == 1
source = source.replace(old, 'if (cached) { return; } // simulator preview uses sample data')
Path(sys.argv[2]).write_text(source)
PY
(
    cd "$preview_dir"
    "$sdk_dir/bin/monkeyc" -f monkey.jungle -o preview.prg -y "$signing_key" -d fr70 -w
)

"$sdk_dir/bin/connectiq"
sleep 3
exec "$sdk_dir/bin/monkeydo" "$preview_dir/preview.prg" fr70
