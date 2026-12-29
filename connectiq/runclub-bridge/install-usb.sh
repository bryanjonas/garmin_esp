#!/usr/bin/env bash
set -euo pipefail

project_dir="$(cd "$(dirname "$0")" && pwd)"
repo_dir="$(cd "$project_dir/../.." && pwd)"
prg="${1:-$repo_dir/dist/runclub-bridge-fr70.prg}"

for tool in mtp-detect mtp-folders mtp-files mtp-delfile mtp-sendfile mtp-getfile; do
    command -v "$tool" >/dev/null || { echo "$tool missing; run brew install libmtp" >&2; exit 1; }
done
[[ -f "$prg" ]] || { echo "Missing PRG: $prg" >&2; exit 1; }

detected="$(mtp-detect 2>&1)"
if ! grep -q 'Model: Forerunner 70' <<< "$detected"; then
    echo "Forerunner 70 not available over MTP. Set USB Mode to MTP, then reconnect." >&2
    exit 1
fi

folders="$(mtp-folders 2>/dev/null)"
apps_id="$(awk '$2 == "Apps" {print $1; exit}' <<< "$folders")"
[[ -n "$apps_id" ]] || { echo "GARMIN/Apps folder not found" >&2; exit 1; }

old_id="$(mtp-files 2>/dev/null | python3 -c '
import re, sys
parent = sys.argv[1]
records = re.split(r"(?=File ID: )", sys.stdin.read())
for record in records:
    fid = re.search(r"File ID: (\d+)", record)
    name = re.search(r"Filename: (\S+)", record)
    folder = re.search(r"Parent ID: (\d+)", record)
    if fid and name and folder and name.group(1).upper() == "RUNCLUB.PRG" and folder.group(1) == parent:
        print(fid.group(1))
' "$apps_id")"
if [[ -n "$old_id" ]]; then
    while IFS= read -r id; do mtp-delfile -n "$id" >/dev/null 2>&1; done <<< "$old_id"
fi

stage="$(mktemp -d)"
trap 'rm -rf "$stage"' EXIT
cp "$prg" "$stage/RUNCLUB.PRG"
result="$(mtp-sendfile "$stage/RUNCLUB.PRG" /GARMIN/Apps 2>&1)"
new_id="$(printf '%s\n' "$result" | awk '/New file ID:/ {print $NF; exit}')"
[[ -n "$new_id" ]] || { printf '%s\n' "$result" >&2; exit 1; }
mtp-getfile "$new_id" "$stage/verified.PRG" >/dev/null 2>&1
cmp -s "$stage/RUNCLUB.PRG" "$stage/verified.PRG" || { echo "Watch PRG differs from local build" >&2; exit 1; }
echo "Installed and verified RUNCLUB.PRG on Forerunner 70. Unplug the watch to activate it."
