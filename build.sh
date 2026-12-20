#!/bin/sh
# StirlingFix ビルド (Linux / macOS / WSL)   必要なもの: python3, pip install ziglang
set -e
cd "$(dirname "$0")/src"
Z=$(python3 -c "import ziglang,os;print(os.path.dirname(ziglang.__file__))")
# exports.S / exports.c / winspool.def は生成済みを同梱。作り直すときは: python3 gen.py
python3 -m ziglang cc -target x86-windows-gnu -O2 -shared -s -nostdlib \
  -isystem "$Z/lib/libc/include/any-windows-any" -Wl,-e,DllMain@12 -fno-stack-protector -fno-builtin \
  -o ../winspool.drv main.c exports.c exports.S prof.S winspool.def \
  -DDEF_IME=1 -DDEF_CARET=1 -DDEF_SINFO=1 -DDEF_DBUF=0 -DDEF_COAL=0 \
  -Wall -Wno-unused-parameter -limm32 -luser32 -lgdi32 -lkernel32
rm -f ../winspool.lib
ls -l ../winspool.drv
