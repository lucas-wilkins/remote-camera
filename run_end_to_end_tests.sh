#!/bin/bash

# Build the server and run the end-to-end tests (tests/): the client package talking to the server over real
# sockets. Run on the Raspberry Pi, with the camera attached and no other program using it.
# Uses the same build directory as remote_update.sh. Exits non-zero if the build or any test fails.
# Extra arguments are passed to pytest, e.g. -k restarts to run one test.

# Work from the repository root, wherever the script is run from
cd "$(dirname "$0")" || exit 1

# The client package needs Python 3.11 or later and numpy; the tests need pytest
if ! python3 -c "import sys; assert sys.version_info >= (3, 11); import numpy, pytest" 2>/dev/null; then
    echo "The end-to-end tests need Python 3.11 or later, with numpy and pytest."
    echo "On Raspberry Pi OS: sudo apt install python3-numpy python3-pytest"
    exit 1
fi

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

# Run the tests
python3 -m pytest tests -v --server server/build/server "$@"
