#!/usr/bin/env python3
"""Packs a directory into a gzip-compressed cpio archive the kernel can boot from.

    tests/vm/mkcpio.py DIRECTORY OUTPUT

Every entry is owned by root, and /dev/console is added, so that no root access is needed
to build it. Used by scripts/vm_test.sh.
"""
import gzip
import os
import stat
import sys


def entry(out, number, name, mode, data=b"", device=(0, 0)):
    encoded = name.encode() + b"\0"
    fields = [number, mode, 0, 0, 1, 0, len(data), 0, 0, device[0], device[1], len(encoded), 0]
    out.write(b"070701" + b"".join(b"%08X" % f for f in fields))
    out.write(encoded)
    out.write(b"\0" * (-(110 + len(encoded)) % 4))
    out.write(data)
    out.write(b"\0" * (-len(data) % 4))


def main():
    root, output = sys.argv[1], sys.argv[2]
    with gzip.open(output, "wb", compresslevel=6) as out:
        number = 1
        entry(out, number, "dev", stat.S_IFDIR | 0o755)
        number += 1
        entry(out, number, "dev/console", stat.S_IFCHR | 0o600, device=(5, 1))
        for folder, folders, files in os.walk(root):
            folders.sort()
            for name in sorted(folders) + sorted(files):
                path = os.path.join(folder, name)
                inside = os.path.relpath(path, root)
                if inside in ("dev", "dev/console"):
                    continue
                number += 1
                info = os.lstat(path)
                if stat.S_ISLNK(info.st_mode):
                    entry(out, number, inside, stat.S_IFLNK | 0o777, os.readlink(path).encode())
                elif stat.S_ISDIR(info.st_mode):
                    entry(out, number, inside, stat.S_IFDIR | 0o755)
                else:
                    with open(path, "rb") as f:
                        entry(out, number, inside, stat.S_IFREG | (0o755 if info.st_mode & 0o111 else 0o644), f.read())
        entry(out, 0, "TRAILER!!!", 0)


if __name__ == "__main__":
    main()
