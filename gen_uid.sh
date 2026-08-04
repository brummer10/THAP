#!/usr/bin/env bash
#
# gen_tuid.sh - Generates a random 128-bit UUID and formats it as a
#               v3_tuid in V3_ID(...) macro format (4x 32-bit hex values).
#
# Usage:
#   ./gen_tuid.sh                  - variable name "uid"
#   ./gen_tuid.sh Name             - custom variable name
#

set -euo pipefail

VAR_NAME="${1:-uid}"

# Generate UUID: prefers uuidgen, falls back to Python3
if command -v uuidgen >/dev/null 2>&1; then
    UUID="$(uuidgen)"
else
    UUID="$(python3 -c 'import uuid; print(uuid.uuid4())')"
fi

# Convert UUID (format xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx) into
# 4 chunks of 4 bytes each (= 4x 32-bit hex values)
HEX="${UUID//-/}"

WORDS=()
for i in $(seq 0 8 24); do
    WORDS+=("0x${HEX:$i:8}")
done

echo "// UUID: $UUID"
echo "v3_tuid ${VAR_NAME} = V3_ID(${WORDS[0]}, ${WORDS[1]}, ${WORDS[2]}, ${WORDS[3]});"

