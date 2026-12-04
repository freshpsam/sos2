#!/usr/bin/env python3
"""Run the installed device-tree compiler."""
import os
import sys
from host_tools import find_tool

def main():
    binary = find_tool("DTC", "dtc")
    if not binary:
        sys.exit("Install device-tree-compiler, or set DTC to its executable path.")
    os.execvp(binary, [binary, *sys.argv[1:]])

if __name__ == "__main__":
    main()
