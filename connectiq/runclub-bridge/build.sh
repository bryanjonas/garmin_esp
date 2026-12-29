#!/usr/bin/env bash
set -euo pipefail

project_dir="$(cd "$(dirname "$0")" && pwd)"
repo_dir="$(cd "$project_dir/../.." && pwd)"
sdk_dir="${CONNECTIQ_SDK:-$repo_dir/.local/connectiq-sdk}"
signing_key="${CONNECTIQ_KEY:-$repo_dir/.local/keys/connectiq-developer.der}"

if [[ ! -x "$sdk_dir/bin/monkeyc" ]]; then
    echo "Connect IQ SDK missing: $sdk_dir" >&2
    exit 1
fi
if [[ ! -f "$signing_key" ]]; then
    echo "Connect IQ signing key missing: $signing_key" >&2
    exit 1
fi

export PATH="/opt/homebrew/opt/openjdk@17/bin:$PATH"
mkdir -p "$project_dir/build"
cd "$project_dir"
"$sdk_dir/bin/monkeyc" -f monkey.jungle -o build/RunClubBridge.prg \
    -y "$signing_key" -d fr70 -w
cp build/RunClubBridge.prg "$repo_dir/dist/runclub-bridge-fr70.prg"
echo "Built $repo_dir/dist/runclub-bridge-fr70.prg"
