#!/usr/bin/env bash
# LocaLeShop-PS5 — Generic Linux systemd Service Installer
#
# Usage:
#   sudo ./deploy/install-service.sh              # Install boot-persistent system service (port 8095)
#   sudo ./deploy/install-service.sh --port 8095  # Custom HTTP port
#   ./deploy/install-service.sh --user            # Install user-level service (no sudo)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
TEMPLATE="$SCRIPT_DIR/localeshop-ps5.service.template"
PYTHON_BIN="$(command -v python3)"
PORT="8095"
USER_MODE=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --user) USER_MODE=1; shift ;;
    --port) PORT="${2:?Missing port number}"; shift 2 ;;
    -h|--help)
      echo "Usage: [sudo] $0 [--user] [--port PORT]"
      exit 0
      ;;
    *) echo "Unknown option: $1"; exit 1 ;;
  esac
done

if [[ -z "$PYTHON_BIN" ]]; then
  echo "Error: python3 not found in PATH."
  exit 1
fi

if [[ ! -f "$REPO_DIR/server/config.json" ]]; then
  cp "$SCRIPT_DIR/config.example.json" "$REPO_DIR/server/config.json"
  echo "Created starter config at $REPO_DIR/server/config.json (edit or configure via Web UI Settings)."
fi

if [[ $USER_MODE -eq 1 ]]; then
  UNIT_DIR="${HOME}/.config/systemd/user"
  UNIT_DST="$UNIT_DIR/localeshop-ps5.service"
  mkdir -p "$UNIT_DIR"
  sed \
    -e "/^User=/d" \
    -e "/^Group=/d" \
    -e "s|{{REPO_DIR}}|$REPO_DIR|g" \
    -e "s|{{PYTHON}}|$PYTHON_BIN|g" \
    -e "s|{{PORT}}|$PORT|g" \
    -e "s|WantedBy=multi-user.target|WantedBy=default.target|g" \
    "$TEMPLATE" > "$UNIT_DST"
  systemctl --user daemon-reload
  systemctl --user enable --now localeshop-ps5.service
  echo ""
  echo "LocaLeShop-PS5 user service installed and running on port $PORT!"
  systemctl --user --no-pager --full status localeshop-ps5.service
  exit 0
fi

if [[ $EUID -ne 0 ]]; then
  echo "Run with sudo for a boot-persistent system service, or pass --user for a user service:"
  echo "  sudo $0"
  echo "  $0 --user"
  exit 1
fi

RUN_USER="${SUDO_USER:-$(whoami)}"
RUN_GROUP="$(id -gn "$RUN_USER")"
UNIT_DST="/etc/systemd/system/localeshop-ps5.service"

# Stop any user-level unit first so the port is free
if [[ -n "${SUDO_USER:-}" ]]; then
  su - "$SUDO_USER" -c 'XDG_RUNTIME_DIR="/run/user/$(id -u)" systemctl --user disable --now localeshop-ps5.service 2>/dev/null || true'
fi

sed \
  -e "s|{{USER}}|$RUN_USER|g" \
  -e "s|{{GROUP}}|$RUN_GROUP|g" \
  -e "s|{{REPO_DIR}}|$REPO_DIR|g" \
  -e "s|{{PYTHON}}|$PYTHON_BIN|g" \
  -e "s|{{PORT}}|$PORT|g" \
  "$TEMPLATE" > "$UNIT_DST"

chmod 644 "$UNIT_DST"
systemctl daemon-reload
systemctl enable --now localeshop-ps5.service

echo ""
echo "LocaLeShop-PS5 system service installed and running on port $PORT!"
systemctl --no-pager --full status localeshop-ps5.service
