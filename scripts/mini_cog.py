#!/usr/bin/env python3
"""Minimal offline-capable cogapp-compatible processor for OpenJKDF2 .cog files."""
import os
import sys
import textwrap
import types


class _CogModule(types.ModuleType):
    def __init__(self):
        super().__init__("cog")
        self._buf = []

    def out(self, s=""):
        self._buf.append(str(s))

    def outl(self, s=""):
        self._buf.append(str(s) + "\n")

    def reset(self):
        self._buf = []

    def get(self):
        return "".join(self._buf)


def process_cog(in_path, out_path, defines):
    with open(in_path, "r", encoding="utf-8") as f:
        lines = f.readlines()

    cog_mod = _CogModule()
    sys.modules["cog"] = cog_mod

    out_lines = []
    i = 0
    n = len(lines)
    while i < n:
        line = lines[i]
        if "[[[cog" in line:
            code_lines = []
            i += 1
            while i < n and "]]]" not in lines[i]:
                code_lines.append(lines[i])
                i += 1
            # skip closing ]]] line
            if i < n:
                i += 1
            # skip existing generated lines until [[[end]]]
            while i < n and "[[[end]]]" not in lines[i]:
                i += 1
            if i < n:
                i += 1

            code = textwrap.dedent("".join(code_lines))
            cog_mod.reset()
            ns = dict(defines)
            ns["cog"] = cog_mod
            exec(compile(code, in_path, "exec"), ns)
            out_lines.append(cog_mod.get())
        else:
            out_lines.append(line)
            i += 1

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    content = "".join(out_lines)
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(content)


def main():
    defines = {}
    out_path = None
    in_path = None

    args = sys.argv[1:]
    idx = 0
    while idx < len(args):
        a = args[idx]
        if a == "-d":
            idx += 1
        elif a == "-D":
            idx += 1
            kv = args[idx]
            k, v = kv.split("=", 1)
            defines[k] = v
            idx += 1
        elif a.startswith("-D"):
            kv = a[2:]
            k, v = kv.split("=", 1)
            defines[k] = v
            idx += 1
        elif a == "-o":
            idx += 1
            out_path = args[idx]
            idx += 1
        else:
            in_path = a
            idx += 1

    if not in_path or not out_path:
        print("Usage: mini_cog.py [-d] [-D k=v ...] -o <out> <in>", file=sys.stderr)
        sys.exit(1)

    process_cog(in_path, out_path, defines)


if __name__ == "__main__":
    main()
