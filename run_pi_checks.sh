#!/bin/bash

# Build the server and run the automated Pi checks (server/tests/pi_checks.py). Run on the
# Raspberry Pi, with the camera attached and no other copy of the server running.
# Uses the same build directory as remote_update.sh. Exits non-zero if the build or any check fails.

# Work from the repository root, wherever the script is run from
cd "$(dirname "$0")" || exit 1

# Configure the project
mkdir -p server/build

if ! cmake -S server -B server/build; then
    echo "Configure failed. Exiting."
    exit 1
fi

# Build the server
if ! cmake --build server/build --target server; then
    echo "Build failed. Exiting."
    exit 1
fi

# Run the checks
python3 server/tests/pi_checks.py --server server/build/server
