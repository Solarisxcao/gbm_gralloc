"""Fail closed on mismatching ABI markers and unexpected DT_NEEDED entries."""
from pathlib import Path
import re
import sys

dist, orig_exports, new_exports = map(Path, sys.argv[1:])
def needed(s):
    return set(re.findall(r'\(NEEDED\).*?\[([^]]+)\]', s))
def exports(p):
    return {line.split()[-1] for line in p.read_text().splitlines() if line.split()}
header = (dist / "elf-header.txt").read_text()
dynamic = (dist / "elf-dynamic.txt").read_text()
original = (dist / "original-elf-dynamic.txt").read_text()
assert re.search(r'Class:\s+ELF64', header), header
assert re.search(r'Machine:.*(?:X86-64|x86-64|AMD x86-64)', header), header
assert re.search(r'Type:\s+DYN', header), header
assert not re.search(r'\((?:RPATH|RUNPATH|TEXTREL)\)', dynamic), dynamic
new = needed(dynamic)
old = needed(original)
assert 'libgbm.so.1' in new and 'libcutils.so' in new, new
# libc/m/dl are standard Bionic libs. Any other new dependency requires review.
unexpected = new - old - {'libc.so', 'libdl.so', 'libm.so', 'liblog.so', 'libcutils.so'}
assert not unexpected, f"Unexpected runtime dependencies: {unexpected}"
assert not new & {'libc.so.6', 'libstdc++.so.6', 'libc++_shared.so', 'ld-linux-x86-64.so.2'}
old_symbols, new_symbols = exports(orig_exports), exports(new_exports)
assert 'HMI' in old_symbols and 'HMI' in new_symbols, "Missing HAL module descriptor"
required = {x for x in old_symbols if x.startswith('gralloc_gbm_') or x.startswith('gbm_')}
missing = required - new_symbols
assert not missing, f"Old HAL symbols missing: {missing}"
print("ELF and HAL symbol checks passed. Runtime ABI and GPU tests remain required.")
