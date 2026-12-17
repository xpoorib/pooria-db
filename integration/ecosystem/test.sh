#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/normal" "$tmp/stress"
(cd "$tmp/normal" && "$root/build/pooria-ecosystem/por" run "$root/tests/pooria/ecosystem.por")
(cd "$tmp/stress" && POR_GC_STRESS=1 "$root/build/pooria-ecosystem/por" run "$root/tests/pooria/ecosystem.por")

(cd "$tmp/normal" && "$root/build/pooria-ecosystem/por" run "$root/tests/pooria/ecosystem_shutdown.por" && "$root/build/pooria-ecosystem/por" run "$root/tests/pooria/ecosystem_reopen.por")
