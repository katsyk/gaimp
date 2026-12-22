#!/usr/bin/env python3
"""Run the gaimp-mcp test suite (stdlib unittest only)."""

import os
import sys
import unittest

sys.dont_write_bytecode = True

here = os.path.dirname(os.path.abspath(__file__))
suite = unittest.defaultTestLoader.discover(here, pattern='test_*.py', top_level_dir=here)
result = unittest.TextTestRunner(verbosity=2).run(suite)
sys.exit(0 if result.wasSuccessful() else 1)
