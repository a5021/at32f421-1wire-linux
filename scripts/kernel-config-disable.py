#!/usr/bin/env python3
"""Print a Kconfig symbol plus its transitive `select` closure.

Some symbols are force-enabled by other symbols through Kconfig `select`
statements (for example BATTERY_DS2780 selects W1), so disabling the target
symbol in .config is not enough: olddefconfig turns it back on.  This helper
walks the Kconfig files of a kernel header tree once, builds the
selected -> selectors graph and prints every symbol that must be disabled
for the target to stay disabled (the target itself included).

Usage:
    kernel-config-disable.py KDIR TARGET
"""

import os
import re
import sys

# The generic Ubuntu headers tree is mostly symlinks; os.walk lists the
# symlinked Kconfig files inside these real subdirectories.
SUBDIRS = ("drivers", "arch", "sound", "fs", "net", "kernel", "lib",
           "mm", "block", "crypto", "security", "virt")

CONFIG_RE = re.compile(r"^\s*(?:menu)?config\s+([A-Za-z0-9_]+)")
SELECT_RE = re.compile(r"^\s*select\s+([A-Za-z0-9_]+)(?:\s|$)")


def selector_closure(kdir, target):
    edges = {}
    for sub in SUBDIRS:
        base = os.path.join(kdir, sub)
        if not os.path.isdir(base):
            continue
        for root, _dirs, files in os.walk(base):
            for name in files:
                if not name.startswith("Kconfig"):
                    continue
                path = os.path.join(root, name)
                try:
                    with open(path, encoding="utf-8", errors="ignore") as fh:
                        lines = fh.read().splitlines()
                except OSError:
                    continue
                sym = None
                for line in lines:
                    m = CONFIG_RE.match(line)
                    if m:
                        sym = m.group(1)
                        continue
                    m = SELECT_RE.match(line)
                    if m and sym:
                        edges.setdefault(m.group(1), set()).add(sym)

    seen = {target}
    frontier = [target]
    while frontier:
        nxt = []
        for item in frontier:
            for sel in edges.get(item, ()):
                if sel not in seen:
                    seen.add(sel)
                    nxt.append(sel)
        frontier = nxt
    return seen


def main():
    if len(sys.argv) != 3:
        print(__doc__.strip().splitlines()[-3], file=sys.stderr)
        return 2
    kdir, target = sys.argv[1], sys.argv[2]
    print(" ".join(sorted(selector_closure(kdir, target))))
    return 0


if __name__ == "__main__":
    sys.exit(main())
