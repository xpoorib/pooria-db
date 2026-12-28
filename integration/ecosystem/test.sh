#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/normal" "$tmp/stress"
(cd "$tmp/normal" && "$root/build/pooria-ecosystem/por" run "$root/tests/pooria/ecosystem.pooria")
(cd "$tmp/stress" && POR_GC_STRESS=1 "$root/build/pooria-ecosystem/por" run "$root/tests/pooria/ecosystem.pooria")

(cd "$tmp/normal" && "$root/build/pooria-ecosystem/por" run "$root/tests/pooria/ecosystem_shutdown.pooria" && "$root/build/pooria-ecosystem/por" run "$root/tests/pooria/ecosystem_reopen.pooria")
