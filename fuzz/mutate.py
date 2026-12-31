#!/usr/bin/env python3
"""Seeded byte mutation of database, WAL and combined recovery inputs.

The driver is a separate process for every input. Set PDB_FUZZ_DRIVER to a
sanitizer-built driver; failures retain the files and print their location.
This small deterministic smoke run is not coverage-guided fuzzing.
"""
import os, pathlib, random, shutil, subprocess, sys, tempfile

driver = pathlib.Path(os.environ.get('PDB_FUZZ_DRIVER', 'build/fuzz_file_driver')).resolve()
iterations = int(sys.argv[1]) if len(sys.argv) > 1 else 300
root = pathlib.Path(tempfile.mkdtemp(prefix='pdb-mutate-'))
seed = root / 'seed'
subprocess.run([str(driver), 'seed', str(seed)], check=True)
db = seed.read_bytes()
wal = (root / 'seed-wal').read_bytes()
rng = random.Random(0x504442)
for i in range(iterations):
    path = root / 'case'
    blobs = [bytearray(db), bytearray(wal)]
    mode = i % 3
    for target in ([0] if mode == 0 else [1] if mode == 1 else [0, 1]):
        buf = blobs[target]
        for _ in range(1 + rng.randrange(4)):
            pos = rng.randrange(len(buf)); buf[pos] ^= 1 << rng.randrange(8)
    path.write_bytes(blobs[0]); (root / 'case-wal').write_bytes(blobs[1])
    try:
        result = subprocess.run([str(driver), 'run', str(path)], timeout=5)
    except subprocess.TimeoutExpired:
        print(f'timeout at case {i}; inputs retained at {root}', file=sys.stderr); sys.exit(1)
    if result.returncode:
        print(f'failure {result.returncode} at case {i}; inputs retained at {root}', file=sys.stderr); sys.exit(1)
print(f'deterministic file mutation: {iterations} cases (database/WAL/combined); no process failure')
shutil.rmtree(root)
