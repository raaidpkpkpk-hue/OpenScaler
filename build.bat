@echo off
REM Build OpenScaler v0.4.1 (C + D3D11 GPU, dynamically loaded)
x86_64-w64-mingw32-gcc -O2 -std=c11 -mwindows -o OpenScaler.exe openscaler.c -lcomctl32 -lshell32 -ladvapi32 -lgdi32 -luser32 -lkernel32 -ldxguid -lm -static-libgcc
echo Done: OpenScaler.exe
pause
