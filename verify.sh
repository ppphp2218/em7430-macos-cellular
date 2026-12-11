#!/bin/zsh
# ============================================================
#  EM7430 蜂窝链路验证脚本（最小侵入）
# ============================================================
# 为什么需要这个脚本：
#   start.sh 默认 keep 模式【不添加任何路由】，此时蜂窝接口
#   虽然配好了 IP，但系统没有"走蜂窝"的路由，直接
#   ping -b utunX 8.8.8.8 会失败（不是链路问题，是没路由）。
#
#   本脚本用 net:<单个测试IP>/32 模式启动驱动：
#     * 只添加一条到该 IP 的主机路由（32 位掩码）
#     * 不碰默认路由 -> 你的 Wi-Fi 上网完全不受影响
#     * 不发布系统 DNS -> 域名解析仍走 Wi-Fi
#   这样就能在【不影响任何现有网络】的前提下，
#   验证蜂窝数据面是否真的能通 Internet。
#
# 用法：
#   sudo ./verify.sh              # 默认测试 1.1.1.1
#   sudo ./verify.sh 223.5.5.5    # 测试指定 IP（建议用国内 IP 更快）
#   TEST_IP=x.x.x.x sudo -E ./verify.sh
#
# 注意：验证时必须【用 IP，不能用域名】。因为 keep/net 模式
#       不发布蜂窝 DNS，域名仍由 Wi-Fi 的 DNS 解析，
#       测出来的就不是蜂窝链路了。
# ============================================================
set -e

ROOT="$(cd "$(dirname "$0")" && pwd)"
BIN="$ROOT/bin/mbim_lte"
TEST_IP="${1:-${TEST_IP:-1.1.1.1}}"

if [ "$(id -u)" -ne 0 ]; then
    echo "[!] 需要 root 权限创建 utun 接口：sudo $0 $TEST_IP"
    exit 1
fi

case "$TEST_IP" in
    *[!0-9.]*|"") echo "[!] 测试目标必须是 IPv4 地址（不要用域名），收到：$TEST_IP"; exit 1 ;;
esac

echo "============================================================"
echo " EM7430 蜂窝验证"
echo "   测试目标 : $TEST_IP  （仅此一个 IP 走蜂窝）"
echo "   路由模式 : net:$TEST_IP/32"
echo "   Wi-Fi    : 默认路由与 DNS 均不受影响"
echo "============================================================"

# 记录验证前的网络状态，便于事后核对无残留
BEFORE_ROUTE=$(netstat -rn -f inet | grep '^default' | head -1)
BEFORE_UTUN=$(ifconfig -l | tr ' ' '\n' | grep -c '^utun' || true)
echo "[*] 验证前：默认路由 = $BEFORE_ROUTE"
echo "[*] 验证前：utun 数量 = $BEFORE_UTUN"
echo

export CELLULAR_ROUTE_MODE="net:$TEST_IP/32"

# 启动驱动，等它把链路建起来
"$BIN" > "$ROOT/logs/verify.log" 2>&1 &
CHILD=$!

cleanup() {
    echo
    echo "[*] 正在停止蜂窝会话..."
    kill -INT $CHILD 2>/dev/null || true
    wait $CHILD 2>/dev/null || true
    echo "[*] 已停止。日志：$ROOT/logs/verify.log"
}
trap cleanup INT TERM EXIT

# 等待 utun 出现并配好 IP（最多 40 秒）
UTUN=""
for i in {1..40}; do
    UTUN=$(grep -o 'UTUN *: *utun[0-9]*' "$ROOT/logs/verify.log" 2>/dev/null \
           | head -1 | awk '{print $NF}')
    [ -n "$UTUN" ] && break
    if ! kill -0 $CHILD 2>/dev/null; then
        echo "[!] 驱动进程已退出，未能建立接口。日志尾部："
        tail -30 "$ROOT/logs/verify.log"
        exit 1
    fi
    sleep 1
done

if [ -z "$UTUN" ]; then
    echo "[!] 等待 40 秒仍未看到 UTUN 接口。日志尾部："
    tail -30 "$ROOT/logs/verify.log"
    exit 1
fi

echo "[+] 蜂窝接口：$UTUN"
ifconfig "$UTUN" | grep -E "inet |mtu|status" || true
echo

echo "[*] 协商到的 IP 配置："
grep -A 6 "NEGOTIATED IP SETTINGS" "$ROOT/logs/verify.log" | tail -7 || true
echo

echo "============================================================"
echo " 连通性测试（流量经 $UTUN -> LTE）"
echo "============================================================"
if ping -c 4 -t 10 "$TEST_IP" > /tmp/verify_ping.log 2>&1; then
    cat /tmp/verify_ping.log
    echo
    echo "*** 蜂窝数据面验证通过：$TEST_IP 可达 ***"
    echo
    echo "确认流量确实走了蜂窝（而非 Wi-Fi）："
    netstat -rn -f inet | grep -E "$TEST_IP|^default" || true
else
    cat /tmp/verify_ping.log
    echo
    echo "[!] ping $TEST_IP 未通过。排查方向："
    echo "    1) 看日志里 Activation state 是否为 1（已激活）"
    echo "    2) 联通部分卡对 ICMP 有策略，改用 TCP 测试："
    echo "         nc -vz -w 5 1.1.1.1 53"
    echo "    3) 确认路由确实加上了：netstat -rn -f inet | grep $TEST_IP"
fi

echo
echo "[*] 验证结束，5 秒后自动清理（Ctrl-C 可立即退出）"
sleep 5
