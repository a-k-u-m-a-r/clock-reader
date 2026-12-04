#!/bin/bash
# Runs r2clock_sync.py in the background on macOS at every login (a launchd agent).
#   ./install_agent.sh [extra args for r2clock_sync.py, e.g. --12h]
#   ./install_agent.sh --uninstall
set -euo pipefail

LABEL="com.r2clock.sync"
PLIST="$HOME/Library/LaunchAgents/$LABEL.plist"
SCRIPT="$(cd "$(dirname "$0")/.." && pwd)/r2clock_sync.py"
PYTHON="$(command -v python3)"
LOG="$HOME/Library/Logs/r2clock_sync.log"

if [[ "${1:-}" == "--uninstall" ]]; then
  launchctl bootout "gui/$(id -u)/$LABEL" 2>/dev/null || true
  rm -f "$PLIST"
  echo "Removed $LABEL"
  exit 0
fi

"$PYTHON" -c "import serial" 2>/dev/null || { echo "Install pyserial first: $PYTHON -m pip install pyserial"; exit 1; }

ARGS_XML=""
for a in "$@"; do ARGS_XML+="    <string>$a</string>"$'\n'; done

mkdir -p "$HOME/Library/LaunchAgents"
cat > "$PLIST" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>$LABEL</string>
  <key>ProgramArguments</key>
  <array>
    <string>$PYTHON</string>
    <string>-u</string>
    <string>$SCRIPT</string>
$ARGS_XML  </array>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
  <key>StandardOutPath</key><string>$LOG</string>
  <key>StandardErrorPath</key><string>$LOG</string>
</dict>
</plist>
EOF

launchctl bootout "gui/$(id -u)/$LABEL" 2>/dev/null || true
launchctl bootstrap "gui/$(id -u)" "$PLIST"
echo "Installed $LABEL. Log: $LOG"
