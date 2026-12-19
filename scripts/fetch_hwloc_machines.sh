#!/bin/bash
# Fetch hwloc's saved Linux machines: copies of /sys and /proc from real hardware, kept in
# the hwloc repository (https://github.com/open-mpi/hwloc, tests/hwloc/linux) with what
# its own tool finds on each. About 2 MB; only that one directory is downloaded.
#
#   scripts/fetch_hwloc_machines.sh [DIR]     default: ~/.cache/corepilot-hwloc
#
# Prints the directory to give to scripts/check_machines.py. The files are data for that
# script to read; nothing in the download is run.
set -euo pipefail
dest=${1:-$HOME/.cache/corepilot-hwloc}
if [ ! -d "$dest/repo/tests/hwloc/linux" ]; then
  mkdir -p "$dest"
  git clone --quiet --depth 1 --filter=blob:none --sparse https://github.com/open-mpi/hwloc.git "$dest/repo"
  git -C "$dest/repo" sparse-checkout set tests/hwloc/linux
fi
echo "$dest/repo/tests/hwloc/linux"
