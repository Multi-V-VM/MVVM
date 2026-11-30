#!/usr/bin/env python3
"""Writes a C header embedding a PTX file as `static const char NAME[]`.
   embed_ptx.py NAME file.ptx > header.h"""
import os
import sys

name, path = sys.argv[1], sys.argv[2]
data = open(path, encoding="utf-8").read()
print(f"/* generated from {os.path.basename(path)} by test/hetgpu/embed_ptx.py */")
print(f"static const char {name}[] =")
for line in data.splitlines(keepends=True):
    print('    "' + line.replace("\\", "\\\\").replace('"', '\\"').replace("\t", "\\t").replace("\n", "\\n") + '"')
print(";")
