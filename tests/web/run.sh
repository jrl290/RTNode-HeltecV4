#!/bin/sh
# Runs the web flasher's stamp tests (docs/stamps.js, docs/stamp-exchange.js)
# under node. No board or browser needed.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
status=0
for test_source in "$here"/test_*.mjs; do
    node "$test_source" || status=1
done
exit $status
