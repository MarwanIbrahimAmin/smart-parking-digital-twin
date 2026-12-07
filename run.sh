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
dashboard_host="${DASHBOARD_HOST:-0.0.0.0}"
echo "Starting the dashboard on ${dashboard_host}:8000 (press Ctrl+C to stop)"
echo "On another device, open http://<this-computer's-LAN-IP>:8000"
exec env DASHBOARD_HOST="$dashboard_host" .venv/bin/python dashboard_server.py
