# SPDX-License-Identifier: GPL-3.0-only
"""ext2 images with e2fsprogs, for scripts/rootfs/image.py."""

import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile

MAGIC_AT = 1024 + 56
MAGIC = b"\x53\xef"
SBIN = "/usr/sbin:/sbin:/usr/local/sbin"
MODE_MASK = 0o7777
# What an empty file grows to, sparse.
EMPTY_DISK_BYTES = 64 << 20


def _tool(name):
    found = shutil.which(name) or shutil.which(name, path=SBIN)
    if not found:
        sys.exit(f"image.py: {name} not found: install e2fsprogs")
    return found


def _quote(path):
    if '"' in path or "\n" in path:
        sys.exit(f"image.py: ext2: bad path {path!r}")
    return f'"{path}"'


def _debugfs(disk, commands, write=True):
    """Run debugfs commands. It ends with 0 whatever happens: what it says on
    stderr, after its version, is the error."""
    with tempfile.NamedTemporaryFile("w", suffix=".debugfs") as script:
        script.write("\n".join(commands) + "\n")
        script.flush()
        done = subprocess.run(
            [_tool("debugfs"), *(["-w"] if write else []), "-f", script.name,
             str(disk)], capture_output=True, text=True, check=False,
            env=dict(os.environ, LC_ALL="C"))
    errors = [line for line in done.stderr.splitlines()
              if line and not line.startswith("debugfs 1.")]
    if done.returncode != 0:
        errors.append(f"debugfs ended with {done.returncode}")
    return done.stdout, errors


def _change(disk, commands):
    errors = _debugfs(disk, commands)[1]
    if errors:
        sys.exit("image.py: ext2: " + "; ".join(errors))


def _stat(disk, path):
    """(type, links) of @path, or None when there is none."""
    out, errors = _debugfs(disk, [f"stat {_quote(path)}"], write=False)
    if errors:
        return None
    kind = re.search(r"Type: (\w+)", out)
    links = re.search(r"Links: (\d+)", out)
    return (kind.group(1), int(links.group(1))) if kind and links else None


def _parents(disk, path):
    """Commands that make the directories above @path that are missing."""
    commands = []
    parts = path.split("/")[1:-1]
    for i in range(len(parts)):
        directory = "/" + "/".join(parts[:i + 1])
        found = None if commands else _stat(disk, directory)
        if found is None:
            commands.append(f"mkdir {_quote(directory)}")
        elif found[0] not in ("directory", "symlink"):
            sys.exit(f"image.py: ext2: {directory} is not a directory")
    return commands


def _owner(path, owner):
    return [f"set_inode_field {_quote(path)} uid {owner[0]}",
            f"set_inode_field {_quote(path)} gid {owner[1]}"]


def probe(disk):
    with open(disk, "rb") as f:
        f.seek(MAGIC_AT)
        return f.read(2) == MAGIC


def format(disk, large):
    # Its defaults suit a small disk and a large one alike. The image is as
    # large as the file; root owns it, not who runs this.
    del large
    if os.path.getsize(disk) == 0:
        os.truncate(disk, EMPTY_DISK_BYTES)
    subprocess.run([_tool("mke2fs"), "-q", "-F", "-t", "ext2",
                    "-E", "root_owner=0:0", "-L", "IR0ROOT", str(disk)],
                   check=True, stdin=subprocess.DEVNULL)


def put(disk, source, dest, mode, owner):
    commands = _parents(disk, dest)
    if _stat(disk, dest):
        commands.append(f"rm {_quote(dest)}")
    commands += [f"write {_quote(str(source))} {_quote(dest)}",
                 "set_inode_field %s mode 0%o" % (
                     _quote(dest), stat.S_IFREG | mode & MODE_MASK),
                 *_owner(dest, owner or (0, 0))]
    _change(disk, commands)


def hardlink(disk, existing, new):
    found = _stat(disk, existing)
    if not found:
        sys.exit(f"image.py: ext2: no {existing}")
    commands = _parents(disk, new)
    if _stat(disk, new):
        commands.append(f"unlink {_quote(new)}")
    # debugfs adds the name and leaves the count of links to us.
    commands += [f"ln {_quote(existing)} {_quote(new)}",
                 f"set_inode_field {_quote(existing)} links_count {found[1] + 1}"]
    _change(disk, commands)


def chown(disk, path, owner, mode):
    if not _stat(disk, path):
        sys.exit(f"image.py: ext2: no {path}")
    commands = _owner(path, owner)
    if mode is not None:
        out = _debugfs(disk, [f"stat {_quote(path)}"], write=False)[0]
        kind = stat.S_IFDIR if "Type: directory" in out else stat.S_IFREG
        commands.append("set_inode_field %s mode 0%o" % (
            _quote(path), kind | mode & MODE_MASK))
    _change(disk, commands)


def verify(disk, paths):
    done = subprocess.run([_tool("e2fsck"), "-fn", str(disk)],
                          capture_output=True, text=True, check=False)
    if done.returncode != 0:
        sys.exit(f"image.py: ext2: {disk} is damaged:\n{done.stdout[-2000:]}")
    missing = [path for path in paths if not _stat(disk, path)]
    if missing:
        sys.exit(f"image.py: ext2: {disk} has no " + ", ".join(missing))
