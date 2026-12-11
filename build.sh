#!/bin/zsh
# ============================================================
#  EM7430 (富士通 LIFEBOOK U9311) 蜂窝方案构建脚本
# ============================================================
# 产物全部落在 em7430-solution/bin/，不写入任何系统目录、
# 不挂载/修改 ESP、不安装 kext。
#
# 链接方式：libusb【静态链接】进每个二进制。
#   → 产物零外部 dylib 依赖，可直接放入
#     /Library/PrivilegedHelperTools（install-gui.sh 会校验这一点）。
#   → 不再需要 rpath / lib/ 目录随二进制一起分发。
#
# 依赖：libusb-1.0 静态库（默认 /tmp/builddeps/libusb-static）。
#       若被清理，见文末"重建 libusb 静态库"说明。
#
# 用法：
#   ./build.sh              # 构建全部 6 个目标（含 GUI）
#   ./build.sh --no-gui     # 只构建 C 引擎/工具，跳过 GUI
#   USB_STATIC_PREFIX=/path ./build.sh
# ============================================================
set -e

ROOT="$(cd "$(dirname "$0")" && pwd)"
SRC="$ROOT/src"
GUI="$ROOT/gui/src"
BIN="$ROOT/bin"
USB_STATIC_PREFIX="${USB_STATIC_PREFIX:-/tmp/builddeps/libusb-static}"
INC="$USB_STATIC_PREFIX/include/libusb-1.0"
USB_A="$USB_STATIC_PREFIX/lib/libusb-1.0.a"

NO_GUI=0
[ "${1:-}" = "--no-gui" ] && NO_GUI=1

if [ ! -f "$INC/libusb.h" ] || [ ! -f "$USB_A" ]; then
    echo "[!] 找不到 libusb 静态库：$USB_A 或头文件 $INC/libusb.h"
    echo "    请重建（见脚本末尾注释），或用 USB_STATIC_PREFIX= 指定。"
    exit 1
fi

mkdir -p "$BIN"

# 静态链接公共参数：
#   Security 框架是 libusb darwin 后端需要的（SecTask* 符号）
CFLAGS=(-O2 -Wall -arch x86_64 -I"$INC")
LDFLAGS=("$USB_A"
         -framework IOKit
         -framework CoreFoundation
         -framework SystemConfiguration
         -framework Security)

fail=0

build_c() { # $1=源文件 $2=产物名 $3=描述
    echo "=== $3 ==="
    if clang "${CFLAGS[@]}" "$1" "${LDFLAGS[@]}" -o "$BIN/$2" 2>"$BIN/.$2.buildlog"; then
        rm -f "$BIN/.$2.buildlog"
        if otool -L "$BIN/$2" | grep -qi libusb; then
            echo "    FAILED：产物仍动态依赖 libusb（应为静态链接）"; fail=1
        else
            echo "    OK（静态链接，无 libusb dylib 依赖）"
        fi
    else
        cat "$BIN/.$2.buildlog"; rm -f "$BIN/.$2.buildlog"
        echo "    FAILED"; fail=1
    fi
}

build_swift() { # $1=源文件 $2=产物名 $3=描述
    echo "=== $3 ==="
    if swiftc -O -target x86_64-apple-macosx13.0 "$1" -o "$BIN/$2" 2>"$BIN/.$2.buildlog"; then
        rm -f "$BIN/.$2.buildlog"
        echo "    OK"
    else
        cat "$BIN/.$2.buildlog"; rm -f "$BIN/.$2.buildlog"
        echo "    FAILED"; fail=1
    fi
}

build_c "$SRC/mbim_lte.c" mbim_lte \
    "[1/7] mbim_lte（主驱动引擎，补丁 #1/#2/#4/#5/#6）"
build_c "$SRC/em7455_status.c" em74xx_status \
    "[2/7] em74xx_status（AT 只读状态：信号/运营商/PDP，补丁 #3）"
build_c "$SRC/em7455_operator.c" em74xx_operator \
    "[3/7] em74xx_operator（AT 只读运营商查询，补丁 #3）"
build_c "$SRC/em74xx_sms.c" em74xx_sms \
    "[4/7] em74xx_sms（短信读/发/删，UCS-2 + PDU 编解码）"
build_c "$ROOT/tests/route_cmd_test.c" route_cmd_test \
    "[5/7] route_cmd_test（路由命令拼接单元测试，补丁 #2/#4/#5）"

if [ $NO_GUI -eq 0 ]; then
    build_swift "$GUI/CellularHelper.swift" CellularHelper \
        "[6/7] CellularHelper（root 常驻 Helper，LaunchDaemon）"
    build_swift "$GUI/CellularApp.swift" Cellular \
        "[7/7] Cellular（菜单栏开关 App，LaunchAgent 启动）"
else
    echo "=== [6-7/7] GUI 已跳过（--no-gui）==="
fi

codesign --force --sign - "$BIN"/* 2>/dev/null || true

echo
if [ $fail -ne 0 ]; then
    echo "=== 构建存在失败项，请检查上方错误 ==="
    exit 1
fi

echo "=== 构建完成 ==="
ls -la "$BIN"
echo
echo "单元测试：$BIN/route_cmd_test（37 项断言，含补丁 #13 standby 热备 19 项，无需 root）"
echo
echo "运行前须知："
echo "  * mbim_lte 需要 root（创建 utun / 配置接口），用 sudo 运行。"
echo "  * 默认 CELLULAR_ROUTE_MODE=keep：只配 IP，不改路由、不发布系统 DNS，"
echo "    因此不会干扰当前 Wi-Fi。"
echo "  * keep 模式下 ping -b utunX 8.8.8.8 【会失败】——因为没加路由，属预期。"
echo "    要验证连通性请用：sudo ./verify.sh 223.5.5.5"
echo "    （只为该测试 IP 加一条 /32 路由，默认路由与 DNS 不受影响）"
echo "  * 想让蜂窝接管默认路由：sudo ./start.sh override"
echo "  * 执行前想先审计 route 命令：CELLULAR_ROUTE_DRYRUN=1 sudo -E ./start.sh override"
echo "  * em74xx_status / em74xx_operator / route_cmd_test 为只读或纯计算，无需 root。"
echo "  * GUI 安装：sudo -E ./install-gui.sh（会校验静态链接后才装入系统目录）"

# ------------------------------------------------------------
# 重建 libusb 静态库（仅当 /tmp/builddeps 被清理后需要）：
#   mkdir -p /tmp/builddeps && cd /tmp/builddeps
#   curl -sSL -o l.tar.bz2 https://github.com/libusb/libusb/releases/download/v1.0.27/libusb-1.0.27.tar.bz2
#   tar xjf l.tar.bz2 && cd libusb-1.0.27
#   make clean 2>/dev/null || true
#   ./configure --prefix=/tmp/builddeps/libusb-static \
#       --disable-shared --enable-static CFLAGS="-arch x86_64 -O2"
#   make -j4 && make install
# ------------------------------------------------------------
