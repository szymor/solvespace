#!/bin/sh -xe

sudo apt-get install -q -y xvfb xdotool python3-venv

python3 -m venv build/mcp-venv
build/mcp-venv/bin/pip install -q "mcp>=2,<3"

# The libraries for the user interface leak some memory when they exit.
ASAN_OPTIONS=detect_leaks=0 build/mcp-venv/bin/python test/mcp_test.py build/bin/solvespace
