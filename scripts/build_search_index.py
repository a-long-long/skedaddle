#!/usr/bin/env python3
"""Build the sidecar unified index database used by the Skedaddle search stack.

Outputs:
  products/search_index.db
  products/search_index.db.meta
"""
from search_index.cli import main

if __name__ == "__main__":
    raise SystemExit(main())
