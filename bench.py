#!/usr/bin/env python3
"""Compatibility entry point; use tools/benchmark.py for options and JSON reports."""
import runpy
from pathlib import Path
runpy.run_path(str(Path(__file__).parent / "tools/benchmark.py"), run_name="__main__")
