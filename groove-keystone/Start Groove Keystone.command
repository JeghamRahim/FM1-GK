#!/bin/bash
# Double-click to start Groove Keystone (GK).
# It serves this folder at http://localhost:8765 — always the same address, so your songs,
# library and synth sounds (saved in the browser for that address) are there every time.
cd "$(dirname "$0")" || exit 1
PORT=8765
URL="http://localhost:$PORT/groove-keystone.html"

if lsof -nP -iTCP:$PORT -sTCP:LISTEN >/dev/null 2>&1; then
  echo "Groove Keystone is already running."
  open -a "Google Chrome" "$URL" 2>/dev/null || open "$URL"
  exit 0
fi

( sleep 1; open -a "Google Chrome" "$URL" 2>/dev/null || open "$URL" ) &
echo "Groove Keystone is running at $URL"
echo "Keep this window open while you play. Close it (or press Ctrl+C) to stop."
exec python3 -m http.server $PORT --bind 127.0.0.1
