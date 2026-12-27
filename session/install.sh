#!/bin/sh
# Install the Stack session for the login screen. Run as root:
#   su -c /home/davekok/src/stacktask/session/install.sh
set -e
dir=$(dirname "$(readlink -f "$0")")
install -Dm755 "$dir/stack-session" /usr/local/bin/stack-session
install -Dm755 "$dir/stack-screenshot" /usr/local/bin/stack-screenshot
install -Dm644 "$dir/stack.desktop" /usr/share/wayland-sessions/stack.desktop
echo "Installed: Stack now shows among the sessions on the login screen."
