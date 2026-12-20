@echo off
rem StirlingFix build (Windows)   need: Python 3 and "pip install ziglang"
setlocal
cd /d "%~dp0src"
for /f "delims=" %%i in ('python -c "import ziglang,os;print(os.path.dirname(ziglang.__file__))"') do set Z=%%i
python -m ziglang cc -target x86-windows-gnu -O2 -shared -s -nostdlib -isystem "%Z%\lib\libc\include\any-windows-any" -Wl,-e,DllMain@12 -fno-stack-protector -fno-builtin -o ..\winspool.drv main.c exports.c exports.S prof.S winspool.def -DDEF_IME=1 -DDEF_CARET=1 -DDEF_SINFO=1 -DDEF_DBUF=0 -DDEF_COAL=0 -Wall -Wno-unused-parameter -limm32 -luser32 -lgdi32 -lkernel32
if exist ..\winspool.lib del ..\winspool.lib
dir ..\winspool.drv
