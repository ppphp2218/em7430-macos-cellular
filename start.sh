#!/bin/zsh
# ============================================================
#  EM7430 蜂窝上网 · 前台启动脚本（U9311 黑苹果）
# ============================================================
# 用法：
#   sudo ./start.sh              # keep 模式（默认，推荐）：不改路由
#   sudo ./start.sh override     # 蜂窝接管默认路由（顶掉 Wi-Fi）
#   sudo ./start.sh standby      # 热备：链路常驻，Wi-Fi 断开秒级接管
#   sudo ./start.sh net:1.1.1.0/24   # 只为指定网段走蜂窝
#   APN=3gnet sudo -E ./start.sh # 指定 APN（默认自动发现）
#
# 停止：Ctrl-C（脚本会转发信号，驱动自行 Deactivate + Close）
#
# 安全说明：
#   * 不安装 kext、不修改 ESP/OpenCore、不写系统目录。
#   * keep 模式下不修改路由表、不发布系统 DNS，
#     因此不会干扰你正在用的 Wi-Fi。
#
# 【重要】keep 模式下如何验证蜂窝通了？
#   keep 模式故意【不加路由】，所以此时
#       ping -b utunX 8.8.8.8     # 会失败！这不是故障
#   因为没有"走蜂窝"的路由，包发不出去。
#
#   想真正验证连通性，请改用 verify.sh：
#       sudo ./verify.sh 223.5.5.5
#   它用 net:<单IP>/32 模式，只为那一个测试 IP 加路由，
#   默认路由和 DNS 仍然不动，Wi-Fi 上网完全不受影响。
#
#   想真正拿蜂窝当主链路用，才用 override：
#       sudo ./start.sh override
#   （这会把默认路由切到蜂窝，Wi-Fi 变为备用）
# ============================================================
set -e

ROOT="$(cd "$(dirname "$0")" && pwd)"
BIN="$ROOT/bin/mbim_lte"

if [ "$(id -u)" -ne 0 ]; then
    echo "[!] 需要 root 权限创建 utun 接口。请用："
    echo "      sudo $0 ${1:-}"
    exit 1
fi

if [ ! -x "$BIN" ]; then
    echo "[!] 找不到 $BIN，请先运行 ./build.sh"
    exit 1
fi

MODE="${1:-keep}"
case "$MODE" in
    keep|override|none|standby) ;;
    net:*) ;;
    *) echo "[!] 未知模式：$MODE（可用 keep / override / standby / none / net:CIDR）"; exit 1 ;;
esac

export CELLULAR_ROUTE_MODE="$MODE"
if [ -n "$APN" ]; then
    export CELLULAR_APN_PREFERRED="$APN"
fi

echo "============================================================"
echo " EM7430 蜂窝启动"
echo "   路由模式 : $MODE"
echo "   APN      : ${APN:-自动发现}"
echo "   引擎     : $BIN"
if [ "$MODE" = "standby" ]; then
    echo "------------------------------------------------------------"
    echo " 热备模式说明："
    echo "   * 链路常驻，但建链时不加路由、不发布 DNS（不影响 Wi-Fi）"
    echo "   * 正式使用时由菜单栏 APP 打开「热备」开关，后台 Helper"
    echo "     会按 Wi-Fi 状态写控制文件："
    echo "       /Library/Application Support/EM7430Cellular/standby.control"
    echo "   * 前台手动验证接管/让出（无需等 Wi-Fi 真的断）："
    echo "       sudo CELLULAR_STANDBY_TAKEOVER=1 ./start.sh standby  # 直接接管"
    echo "       sudo CELLULAR_STANDBY_TAKEOVER=0 ./start.sh standby  # 保持让出"
    echo "     （环境变量优先于控制文件，便于测试）"
fi
echo "============================================================"
echo

# 转发 Ctrl-C 给驱动，让它干净地 Deactivate + Close
trap 'echo; echo "[*] 收到中断，正在停止蜂窝会话..."; kill -INT $CHILD 2>/dev/null; wait $CHILD 2>/dev/null; exit 0' INT TERM

"$BIN" &
CHILD=$!
wait $CHILD
