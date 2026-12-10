#!/usr/bin/env bash
# 构建 Northern（WebView2 界面版）。依赖：MinGW-w64（w64devkit）+ 仓库自带 wv2inc。
# 用法：W64DEVKIT=/d/Programs/w64devkit bash build.sh
set -e
W64DEVKIT="${W64DEVKIT:-/d/Programs/w64devkit}"
export PATH="$W64DEVKIT/bin:$PATH"

windres app.rc -O coff -o app_res.o

gcc -O2 -municode -mwindows -std=gnu17 -Wall -Wextra \
    -finput-charset=UTF-8 -fexec-charset=UTF-8 \
    -isystem wv2inc \
    -o Northern.exe northern-webui.c app_res.o \
    -lcomctl32 -lcomdlg32 -lshlwapi -lole32 -luuid -lshell32 -luser32 -lgdi32 \
    -ladvapi32 -lwinhttp -limm32 -lws2_32 -liphlpapi -static -s

# 纯 GDI 备用版（不需要 WebView2）
gcc -O2 -municode -mwindows -std=gnu17 -Wall -Wextra \
    -finput-charset=UTF-8 -fexec-charset=UTF-8 \
    -o Northern_gdi.exe nalang-gui.c app_res.o \
    -lcomctl32 -lcomdlg32 -lshlwapi -lole32 -luuid -lshell32 -luser32 -lgdi32 \
    -ladvapi32 -lwinhttp -limm32 -lws2_32 -liphlpapi -static -s

echo "build ok: Northern.exe / Northern_gdi.exe"
