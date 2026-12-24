#!/bin/bash

# Run every test on the Raspberry Pi, one after another: the server tests, the Pi checks and the
# end-to-end tests. Camera attached, no other server running. A failure doesn't stop the rest.
# Exits non-zero if any of them fails.

# Work from the repository root, wherever the script is run from
cd "$(dirname "$0")" || exit 1

failed=()

for script in run_server_tests.sh run_pi_checks.sh run_end_to_end_tests.sh; do
    echo
    echo "=== $script ==="

    if ! bash "$script"; then
        failed+=("$script")
    fi
done

# Summary
echo

if [ ${#failed[@]} -eq 0 ]; then
    echo "All passed: server tests, Pi checks and end-to-end tests."
    exit 0
fi

echo "Failed: ${failed[*]}"
exit 1
