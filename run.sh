#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"

if ! command -v python3 >/dev/null 2>&1; then
  echo "Python 3 is required to run the dashboard." >&2
  exit 1
fi

if ! command -v curl >/dev/null 2>&1; then
  echo "curl is required to check when the dashboard is ready." >&2
  exit 1
fi

if [[ ! -x .venv/bin/python ]]; then
  python3 -m venv .venv
fi

.venv/bin/python -m pip install -r requirements.txt
dashboard_host="${DASHBOARD_HOST:-0.0.0.0}"
if [[ -n "${DASHBOARD_PORT:-}" ]]; then
  dashboard_port="$DASHBOARD_PORT"
else
  if ! dashboard_port="$(
    .venv/bin/python - <<'PY'
import socket

for port in range(8000, 8101):
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as server:
        try:
            server.bind(("0.0.0.0", port))
        except OSError:
            continue
        print(port)
        break
else:
    raise SystemExit("No free dashboard port found between 8000 and 8100.")
PY
  )"; then
    exit 1
  fi
fi

dashboard_url="http://127.0.0.1:${dashboard_port}"
echo "Starting the dashboard on ${dashboard_host}:${dashboard_port} (press Ctrl+C to stop)"
echo "On another device, open http://<this-computer's-LAN-IP>:${dashboard_port}"
env DASHBOARD_HOST="$dashboard_host" DASHBOARD_PORT="$dashboard_port" .venv/bin/python dashboard_server.py &
server_pid=$!

cleanup() {
  if kill -0 "$server_pid" 2>/dev/null; then
    kill "$server_pid"
    wait "$server_pid" || true
  fi
}

trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

ready=0
for _ in {1..30}; do
  if curl --max-time 1 --silent --fail --output /dev/null "$dashboard_url/"; then
    ready=1
    break
  fi
  if ! kill -0 "$server_pid" 2>/dev/null; then
    wait "$server_pid" || true
    echo "Dashboard server stopped before it became ready." >&2
    exit 1
  fi
  sleep 1
done

if [[ "$ready" -ne 1 ]]; then
  echo "Dashboard did not become ready at ${dashboard_url} within 30 seconds." >&2
  exit 1
fi

echo "Dashboard is ready: ${dashboard_url}"
if command -v xdg-open >/dev/null 2>&1; then
  if ! xdg-open "$dashboard_url" >/dev/null 2>&1; then
    echo "Could not open a browser automatically. Open ${dashboard_url} manually." >&2
  fi
elif command -v open >/dev/null 2>&1; then
  if ! open "$dashboard_url" >/dev/null 2>&1; then
    echo "Could not open a browser automatically. Open ${dashboard_url} manually." >&2
  fi
else
  echo "No browser opener found. Open ${dashboard_url} manually."
fi

wait "$server_pid"
