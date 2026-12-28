#!/usr/bin/env bash
# Build an isolated patched copy of a POORIA source checkout, leaving it intact.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
src=${1:?usage: integration/build.sh /path/to/pooria-language}
src=$(cd "$src" && pwd)
out="$root/build/pooria-language"
[[ -f "$src/src/natives.c" && -f "$src/tools/embed.py" ]] || { echo 'not a POORIA source checkout' >&2; exit 1; }
mkdir -p "$out"
tar -C "$src" --exclude=.git --exclude=por --exclude=node_modules --exclude='tests/unit' --exclude='tests/pkg' --exclude='fuzz/pfuzz' -cf - . | tar -C "$out" -xf -
cp "$root/integration/natives_db.c" "$out/src/pooriadb_native.inc"
cp "$root/lib/Database.pooria" "$out/lib/Database.pooria"
python3 - "$out" <<'PY'
from pathlib import Path
import sys
root=Path(sys.argv[1]); p=root/'src/natives.c'; s=p.read_text()
anchor='static const NativeEntry TABLE[] = {'
if s.count(anchor)!=1: raise SystemExit('unsupported POORIA native registry')
s=s.replace(anchor, '#include "pooriadb_native.inc"\n\n'+anchor+'\n  {"pooriadb_open", n_pooriadb_open, 1},\n  {"pooriadb_close", n_pooriadb_close, 1},\n  {"pooriadb_query", n_pooriadb_query, 3},')
p.write_text(s)
p=root/'src/vm.c'; s=p.read_text(); anchor='void vm_destroy(VM *vm) {\n  if (!vm) return;'
if s.count(anchor)!=1: raise SystemExit('unsupported POORIA VM lifecycle')
s=s.replace(anchor,'extern void por_db_close_all(VM *vm);\n'+anchor+'\n  por_db_close_all(vm);'); p.write_text(s)
p=root/'Makefile'; s=p.read_text().replace('LDFLAGS ?= -lm','LDFLAGS ?= -lm -lpthread '+str((root.parent/'libpooriadb.a').resolve()))
s=s.replace('CFLAGS  += -Isrc','CFLAGS  += -Isrc -I'+str((root.parent.parent/'src/database').resolve()))
p.write_text(s)
PY
make -C "$root" all
rm -f "$out/por" "$out/src/stdlib_gen.c"
make -C "$out" por
printf 'Custom POORIA runtime: %s/por\n' "$out"
