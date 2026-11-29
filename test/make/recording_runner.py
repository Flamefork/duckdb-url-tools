#!/usr/bin/env python3
# Stand-in for the test runner DuckDB generates at build/<type>/test/run, used by runner_args.py: prints
# the path make called it by and the arguments make passed it.

from json import dumps
from sys import argv

print("runner-args:" + dumps(argv))
