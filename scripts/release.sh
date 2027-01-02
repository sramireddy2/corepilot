#!/usr/bin/env bash
# Builds the archive of a release: dist/corepilot-VERSION-linux-ARCH.tar.gz and its SHA-256.
#
#   scripts/release.sh             build it
#
# The programs in it are linked statically, so they need nothing from the system they run
# on but the kernel. They are built in build/release (RELEASE_BUILD=dir puts that somewhere
# else), together with the unit tests, and can be tested there as they are:
#
#   make                                       # the ordinary programs, in build/
#   export COREPILOT_TEST_BURN=build/burn BUILD=build/release
#   build/release/unit_tests
#   scripts/e2e.sh
#   scripts/vm_test.sh
#
# The jobs of those tests are the ordinary build/burn because some check that OpenMP is
# recognised by the libraries a program loads, and a statically linked one loads none.
#
# The same sources, compiler and C library give the same archive, byte for byte.
# Nothing is published; that is done by hand.
set -euo pipefail
cd "$(dirname "$0")/.."
B=${RELEASE_BUILD:-build/release}

# No -g: the archive is for running. The prefix map keeps this folder's name out of it.
make -s -j"$(nproc)" BUILD="$B" CXXFLAGS="-O2 -Werror -ffile-prefix-map=$PWD=." LDFLAGS="-static -s" all

for program in corepilot burn; do
  if readelf -l "$B/$program" | grep -q INTERP; then
    echo "$B/$program is not statically linked" >&2; exit 1
  fi
done

version=$("$B/corepilot" --version | awk '{print $2}')
name=corepilot-$version-linux-$(uname -m)
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
D=$W/$name
mkdir "$D"
cp "$B/corepilot" "$B/burn" "$D/"
cp LICENSE "$D/"

cat > "$D/try.json" <<'EOF'
{
  "name": "try",
  "jobs": [
    {"cmd": "./burn --mode omp --work 15", "repeat": 48}
  ]
}
EOF

cat > "$D/README.txt" <<EOF
CorePilot $version for Linux, $(uname -m)
A hardware-aware runner for batches of independent jobs.

Try it, in this folder, on 48 small jobs that come with it:

    ./corepilot info
    ./corepilot sweep --jobs try.json

To call it from anywhere, copy the one file "corepilot" to a folder on your PATH:

    mkdir -p ~/.local/bin && cp corepilot ~/.local/bin/

corepilot                 the program
burn                      a made-up workload, only used by try.json
LICENSE                   CorePilot's licence (MIT)
THIRD-PARTY-LICENSES.txt  licences of the libraries built into both programs

Guide, source code and known limits: https://github.com/sramireddy2/corepilot
EOF

# A static program carries parts of these libraries, so their licences go with it.
package() { dpkg-query -W -f '${source:Package} ${source:Version}' "$1" 2>/dev/null || echo "version unknown"; }
gcc_major=$(${CXX:-g++} -dumpversion | cut -d. -f1)
{
  cat <<EOF
The programs "corepilot" and "burn" are statically linked. They contain parts of:

- the GNU C Library (source package: $(package libc6-dev)),
  used under the GNU Lesser General Public License, version 2.1 or later;
- the GNU C++ library, libgcc and, in "burn", libgomp
  (source package: $(package "libstdc++-$gcc_major-dev")),
  used under the GNU General Public License, version 3 or later, with the GCC Runtime
  Library Exception, which allows programs built with GCC to contain them under any terms.

The sources of both are Ubuntu's: https://launchpad.net/ubuntu/+source/glibc and
https://launchpad.net/ubuntu/+source/gcc-$gcc_major.

You may replace the GNU C Library in these programs with a version of your own: the full
source of CorePilot is at https://github.com/sramireddy2/corepilot (tag v$version), and
"make release" there links it again with the C library installed on your system.

The notices that come with these libraries, and the licences they refer to, follow.
EOF
  for file in /usr/share/doc/libc6/copyright "/usr/share/doc/gcc-$gcc_major-base/copyright" \
              /usr/share/common-licenses/LGPL-2.1 /usr/share/common-licenses/GPL-3; do
    [ -r "$file" ] || { echo "missing: $file" >&2; exit 1; }
    printf '\n\n======== %s\n\n' "$file"
    cat "$file"
  done
} > "$D/THIRD-PARTY-LICENSES.txt"

chmod 755 "$D" "$D/corepilot" "$D/burn"
chmod 644 "$D"/*.txt "$D/LICENSE" "$D/try.json"
mkdir -p dist
tar --sort=name --owner=0 --group=0 --numeric-owner --mtime='2000-01-01 00:00Z' \
  -C "$W" -cf - "$name" | gzip -9n > "dist/$name.tar.gz"
(cd dist && sha256sum "$name.tar.gz" > "$name.tar.gz.sha256")
ls -l "dist/$name.tar.gz"
cat "dist/$name.tar.gz.sha256"
