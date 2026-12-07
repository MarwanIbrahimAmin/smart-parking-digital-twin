#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"

if ! command -v python3 >/dev/null 2>&1; then
  echo "Python 3 is required to run the dashboard." >&2
  exit 1
fi

if [[ ! -x .venv/bin/python ]]; then
  python3 -m venv .venv
fi

.venv/bin/python -m pip install -r requirements.txt
echo "Starting the dashboard at http://127.0.0.1:8000 (press Ctrl+C to stop)"
exec .venv/bin/python dashboard_server.py
