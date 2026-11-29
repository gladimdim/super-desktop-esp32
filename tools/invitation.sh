#!/usr/bin/env bash
# Mint a one-time pairing invitation from the running SUPER DESKTOP bridge.
# Owner-only: talks to the local control socket, never the network listener.
set -euo pipefail

SOCK="${SUPER_DESKTOP_CONTROL_SOCK:-$HOME/.local/state/omarchy/harness-bridge/control.sock}"

if [[ ! -S "$SOCK" ]]; then
  echo "control socket not found: $SOCK" >&2
  echo "is SUPER DESKTOP running?" >&2
  exit 1
fi

curl -s --unix-socket "$SOCK" \
  -X POST "http://localhost/api/v1/pair/invitation" \
  -H "Content-Type: application/json" -d '{}'
echo
