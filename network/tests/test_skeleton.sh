#!/bin/sh
set -eu

check_daemon() {
    daemon=$1
    name=$2
    message=$3

    "$daemon" --help | grep -F "Usage: $name [--help] [--version]" >/dev/null
    "$daemon" --version | grep -F "$name 0.1.0-skeleton" >/dev/null

    set +e
    output=$("$daemon" 2>&1)
    status=$?
    set -e
    [ "$status" -eq 78 ] || {
        echo "$name: expected exit status 78, got $status" >&2
        exit 1
    }
    echo "$output" | grep -F "$message" >/dev/null
}

check_daemon "$(dirname "$0")/../build/uinit-netd" \
    uinit-netd "network management is not implemented"
check_daemon "$(dirname "$0")/../build/uinit-resolved" \
    uinit-resolved "DNS resolution is not implemented"

echo "network skeleton tests passed"
