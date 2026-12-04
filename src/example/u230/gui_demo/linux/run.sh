#!/usr/bin/env bash
set -euo pipefail
script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo_dir=$(cd -- "$script_dir/../../../../.." && pwd)
if [[ -n ${U230_GUI_BUILD_DIR:-} ]]; then
    demo_build=$U230_GUI_BUILD_DIR
elif [[ -f "$repo_dir/build/u230-gui-demo/verified-build-directory.txt" ]]; then
    # Optional isolated verification build; contains only the U230 host baseline.
    demo_build=$(cat "$repo_dir/build/u230-gui-demo/verified-build-directory.txt")
else
    demo_build="$repo_dir/build/u230-gui-demo"
fi
binary="$demo_build/src/example/u230/gui_demo/u230_gui_demo"
if [[ ! -x "$binary" ]]; then
    printf 'GUI executable not found: %s\nBuild it using linux/README.md.\n' "$binary" >&2
    exit 1
fi
printf 'Starting %s\n' "$binary"
# The binary RUNPATH selects its matching IQTAXI and ant_pcie user libraries.
exec env -u LD_LIBRARY_PATH "$binary" "$@"
