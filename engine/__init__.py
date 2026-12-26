"""Builds what runs on SOS2's kernel, for one architecture (arch.py), from pinned
sources (sources.json) with SOS2's changes (patches/, port/): the C and C++ SDK,
the libraries below the browser, WebKit, Update and Shell, packed as one bundle
of files, build/engine/<arch>/system.bundle. `python3 -m engine --help`."""
