#!/usr/bin/env bash
# Runs the program of a release in containers of other Linux distributions.
#
#   scripts/distro_test.sh ARCHIVE [IMAGE...]     e.g. dist/corepilot-*.tar.gz debian:12
#
# Needs Docker, and downloads the images that are not there yet. Containers share this
# machine's kernel: what is tested is that the program needs nothing from a distribution's
# own libraries and tools, not that it works on that distribution's kernel.
set -u
[ $# -ge 1 ] || { sed -n '2,8p' "$0"; exit 2; }
archive=$1; shift
[ $# -gt 0 ] || set -- ubuntu:20.04 debian:11 debian:13 fedora:latest almalinux:8 rockylinux/rockylinux:9 \
                       amazonlinux:2023 opensuse/leap:latest archlinux:latest alpine:latest
cd "$(dirname "$0")/.." || exit 2
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
tar -xzf "$archive" -C "$W" || exit 2
release=$(echo "$W"/corepilot-*)
chmod 755 "$W"

failed=()
try() {  # try NAME IMAGE DOCKER-OPTIONS...
  local name=$1 image=$2
  shift 2
  echo "== $name"
  docker run --rm -i -v "$release:/release:ro" "$@" "$image" sh -s < tests/distro.sh || failed+=("$name")
}

for image in "$@"; do
  for attempt in 1 2 3; do docker pull -q "$image" > /dev/null && break; sleep $((attempt * 5)); done
  try "$image" "$image"
done
# Two things that are common in containers: a limit on CPU time, and a user without a name or a home.
try "$1, limited to 1.5 CPUs" "$1" --cpus 1.5 -e QUOTA='1\.50 CPUs'
try "$1, as a user it does not know" "$1" --user 12345:12345

if [ ${#failed[@]} -gt 0 ]; then
  echo "failed:"; printf '  %s\n' "${failed[@]}"; exit 1
fi
echo "all passed: $(basename "$archive")"
