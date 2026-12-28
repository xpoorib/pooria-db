#!/usr/bin/env bash
# Build a separate ecosystem runtime with the PooriaDB native extension.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
src=${1:?usage: integration/ecosystem/build.sh /path/to/pooria-ecosystem}
src=$(cd "$src" && pwd)
out="$root/build/pooria-ecosystem"
[[ -f "$src/ext/pooria.h" && -f "$src/ext/runtime.c" && -f "$src/Makefile" ]] || { echo 'not a POORIA ecosystem checkout' >&2; exit 1; }
mkdir -p "$out"
tar -C "$src" --exclude=.git --exclude=por --exclude=build --exclude=node_modules --exclude='tests/unit' --exclude='tests/pkg' --exclude='fuzz/pfuzz' -cf - . | tar -C "$out" -xf -
cp "$root/integration/ecosystem/pooriadb_ext.c" "$out/ext/pooriadb_ext.c"
cp "$root/integration/ecosystem/PooriaDB.pooria" "$out/lib/PooriaDB.pooria"
python3 - "$out" "$root" <<'PY'
from pathlib import Path
import sys
out,root=map(Path,sys.argv[1:]); p=out/'ext/runtime.c'; s=p.read_text()
anchor='  (void)handle_index;'
if s.count(anchor)!=1: raise SystemExit('unsupported ecosystem extension registration')
s=s.replace(anchor,'  { extern int por_ext_pooriadb_register(int); por_ext_pooriadb_register(POR_EXT_ABI); }\n'+anchor); p.write_text(s)
p=out/'Makefile'; s=p.read_text()
anchor='EXT_SRC  = ext/runtime.c'
if s.count(anchor)!=1: raise SystemExit('unsupported ecosystem build layout')
s=s.replace(anchor,'EXT_SRC  = ext/pooriadb_ext.c ext/runtime.c')
s=s.replace('CFLAGS  += -Isrc -Iext','CFLAGS  += -Isrc -Iext -I'+str(root/'src/database'))
s=s.replace('BACKEND_LIBS = -lpthread','BACKEND_LIBS = -lpthread '+str(root/'build/libpooriadb.a'))
p.write_text(s)
PY
make -C "$root" all
rm -f "$out/por" "$out/src/stdlib_gen.c"
make -C "$out" POR_SQLITE=0 POR_TLS=1 por
printf 'Custom ecosystem runtime: %s/por\n' "$out"
