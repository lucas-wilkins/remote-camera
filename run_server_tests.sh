#!/bin/bash

# Build and run the server's network tests (server/tests). Run on the Raspberry Pi.
# Uses the same build directory as remote_update.sh. Exits non-zero if the build or any test fails.

# Work from the repository root, wherever the script is run from
cd "$(dirname "$0")" || exit 1

# Configure the project
mkdir -p server/build

if ! cmake -S server -B server/build; then
    echo "Configure failed. Exiting."
    exit 1
fi

# Build the tests
if ! cmake --build server/build --target server_tests; then
    echo "Build failed. Exiting."
    exit 1
fi

# Run them
./server/build/server_tests
