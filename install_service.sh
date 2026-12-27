#!/bin/bash

# Install the server as a systemd service called remote-camera, so that it starts when the Pi
# boots, and again if it ever exits with an error.
#
# Run on the Pi, as the user the server should run as (not with sudo; it asks for sudo itself),
# after building the server:
#
#     bash install_service.sh [SERVER OPTIONS]
#
# Arguments: any given are passed on, unchanged, to the server every time the service starts it.
# The server's options are the ports it listens on:
#     -c, --control PORT    commands                    (default 10001)
#     -m, --message PORT    replies and other messages  (default 10002)
#     -d, --data PORT       raw frames                  (default 10003)
#     -p, --preview PORT    the live preview            (default 10004)
# For example:
#     bash install_service.sh -c 11001 -m 11002 -d 11003 -p 11004
# With no arguments the server uses the defaults.
#
# Everything else comes from where and how the script is run:
#     the user running it        the user the server runs as (it needs access to the camera)
#     this script's folder       the repository: the server runs with this as its working folder
#     server/build/server        the server it runs, under that folder; it must already be built
#
# Running it again rewrites the service with the new arguments (none means the defaults again),
# for example to change a port or after moving the repository.
#
# Afterwards:
#     sudo systemctl stop remote-camera       stop the server
#     sudo systemctl start remote-camera      start it again
#     sudo systemctl restart remote-camera    restart it, e.g. after rebuilding
#     sudo systemctl disable remote-camera    don't start it at boot any more
#     journalctl -u remote-camera -f          follow its output

set -e

if [ "$(id -u)" -eq 0 ]; then
    echo "Run this as the user the server should run as, not with sudo: it asks for sudo itself."
    exit 1
fi

REPO="$(cd "$(dirname "$0")" && pwd)"
SERVER="$REPO/server/build/server"
RUN_AS="$(id -un)"

# The server's arguments, each quoted for systemd: in double quotes, with \ and " escaped, and
# % and $ doubled so that systemd doesn't expand them.
SERVER_ARGS=""

for arg in "$@"; do

    arg="${arg//\\/\\\\}"
    arg="${arg//\"/\\\"}"
    arg="${arg//%/%%}"
    arg="${arg//\$/\$\$}"

    SERVER_ARGS="$SERVER_ARGS \"$arg\""
done

if [ ! -x "$SERVER" ]; then
    echo "No server at $SERVER: build it first (see README.md)."
    exit 1
fi

# stdbuf -oL: the server's output goes to the journal a line at a time, not in blocks.
sudo tee /etc/systemd/system/remote-camera.service > /dev/null <<EOF
[Unit]
Description=remote-camera server
After=network.target

[Service]
User=$RUN_AS
WorkingDirectory=$REPO
ExecStart=/usr/bin/stdbuf -oL $SERVER$SERVER_ARGS
Restart=on-failure
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF

sudo systemctl daemon-reload
sudo systemctl enable remote-camera
sudo systemctl restart remote-camera

echo
systemctl status remote-camera --no-pager
