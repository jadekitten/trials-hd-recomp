#!/usr/bin/env bash
# Regenerate switch tables, config and recompiled C++ for Trials HD.
# Run from Git Bash after building the tools (see README.md).
set -euo pipefail
cd "$(dirname "$0")"

mkdir -p work
# Decrypted, decompressed image of default.xex (leafscan reads it).
[ -f work/image.bin ] || ./build/XexInfo.exe game/default.xex work/image.bin > work/xexinfo.log

./build/SwitchScan.exe game/default.xex config/Trials_switch_tables.toml config/switch_hints.txt > work/switchscan.log
fns=$(grep "{ address" work/switchscan.log)
# Leaf functions reachable only through vtables (tools/leafscan.py, accumulated).
touch config/leaf_functions.txt
fns=$(printf '%s\n' "$fns" | cat - config/leaf_functions.txt | awk 'NF && !seen[$4]++')

sed '/^# @FUNCTIONS@/,$d' config/Trials.toml.in > config/Trials.toml
{
    echo "functions = ["
    echo "$fns"
    echo "]"
    sed '1,/^# @FUNCTIONS@/d' config/Trials.toml.in
} >> config/Trials.toml

rm -rf ppc && mkdir -p ppc
./build/XenonRecomp/XenonRecomp/XenonRecomp.exe config/Trials.toml XenonRecomp/XenonUtils/ppc_context.h > work/recomp.log 2>&1

# Look for more vtable-only leaf functions with the new function list; a second
# pass is needed only if the scan finds any.
python tools/leafscan.py work/image.bin ppc/ppc_func_mapping.cpp config/Trials_switch_tables.toml > work/leafscan.txt
if [ -s work/leafscan.txt ]; then
    echo "leafscan: $(wc -l < work/leafscan.txt) new leaf functions, re-run regen.sh"
    cat work/leafscan.txt >> config/leaf_functions.txt
fi

head -12 work/switchscan.log
echo "unrecognized instructions: $(grep -c Unrecognized work/recomp.log || true)"
echo "switch errors:             $(grep -c 'ERROR: Switch' work/recomp.log || true)"
echo "output files:              $(ls ppc | wc -l)"
