#!/bin/zsh
# ============================================================
#  EM7430 蜂窝 · GUI 安装脚本（菜单栏开关 + 系统设置后台项）
# ============================================================
# 装什么：
#   1) /Applications/EM7430Cellular.app            菜单栏开关 App（用户态）
#   2) /Library/PrivilegedHelperTools/local.em7430.mbim_lte        引擎（root）
#   3) /Library/PrivilegedHelperTools/local.em7430.em74xx_status   状态查询（root）
#   4) /Library/PrivilegedHelperTools/local.em7430.CellularHelper  常驻 Helper（root）
#   5) /Library/LaunchDaemons/local.em7430.cellular.helper.plist   开机自启 Helper
#   6) ~/Library/LaunchAgents/local.em7430.cellular.menu.plist     登录启动 App
#   7) /Library/Application Support/EM7430Cellular/                状态/命令/日志目录
#
# 不装什么（重要）：
#   * 不装 kext / dext / 系统扩展
#   * 不碰 ESP、不碰 OpenCore、不改 config.plist、不注入 SSDT
#   * 不改 /System 下任何文件（SIP 也保护着）
#
# 卸载：sudo ./install-gui.sh --uninstall
#
# 用法：
#   ./build.sh                        # 先构建
#   sudo -E ./install-gui.sh          # 安装（保留 CELLULAR_ROUTE_MODE 环境变量）
#   sudo -E CELLULAR_ROUTE_MODE=override ./install-gui.sh   # 让蜂窝当主链路
#
# 关于"在系统设置里开关"：
#   安装后，「系统设置 › 通用 › 登录项与扩展 › 允许在后台运行」
#   里会出现本方案的后台项，那里有【系统级开关】——但它控制的是
#   "是否允许开机自启"，不是"是否联网"。
#   联网开关在菜单栏图标里（连接蜂窝 / 断开蜂窝）。
#
#   蜂窝【不会】出现在「系统设置 › 网络」的服务列表里。那需要
#   NetworkExtension 系统扩展，必须付费 Apple 开发者账号签名，
#   本机 security find-identity 返回 0 个有效身份，故不可行。
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
BIN="$ROOT/bin"

APP_NAME="EM7430Cellular.app"
APP="/Applications/$APP_NAME"

SUPPORT="/Library/Application Support/EM7430Cellular"
COMMANDS="$SUPPORT/Commands"
PRIV="/Library/PrivilegedHelperTools"

ENGINE="$PRIV/local.em7430.mbim_lte"
STATUS="$PRIV/local.em7430.em74xx_status"
HELPER="$PRIV/local.em7430.CellularHelper"
SMS="$PRIV/local.em7430.em74xx_sms"

DAEMON_PLIST="/Library/LaunchDaemons/local.em7430.cellular.helper.plist"
# 补丁 #15：AGENT_PLIST 不能用 $HOME。
# macOS 的 sudo 默认 always_set_home，$HOME 会变成 /var/root，
# 于是 LaunchAgent 被写进 root 家目录，真实用户的
# ~/Library/LaunchAgents/ 从未更新 —— 登录后仍加载旧 App。
# 这里先留空，等 TARGET_USER 解析出来后再用 dscl 取其真实家目录。
AGENT_PLIST=""

DAEMON_LABEL="local.em7430.cellular.helper"
AGENT_LABEL="local.em7430.cellular.menu"

# 路由模式：默认 keep（不接管 Wi-Fi）。可由环境变量覆盖。
# 补丁 #13：新增 standby（热备）——但 GUI 场景下热备由菜单栏
# APP 的「热备」开关驱动（写 config STANDBY=1 + 控制文件），
# 引擎的路由策略由 Helper 启动时注入，无需装成 daemon 级 standby。
ROUTE_MODE="${CELLULAR_ROUTE_MODE:-keep}"
case "$ROUTE_MODE" in
    keep|override|standby|none) ;;
    net:*) ;;
    *) echo "[!] 未知 CELLULAR_ROUTE_MODE：$ROUTE_MODE（可用 keep / override / standby / none / net:CIDR）"; exit 1 ;;
esac
UTUN_UNIT="${CELLULAR_UTUN_UNIT:-0}"

if [ "$(id -u)" -ne 0 ]; then
    echo "[!] 本脚本需要 root。请用："
    echo "      sudo -E $0 ${1:-}"
    echo "    （-E 用于把 CELLULAR_ROUTE_MODE 传进来）"
    exit 1
fi

# 安装时要按"调用 sudo 的那个用户"来设置权限与 LaunchAgent
TARGET_USER="${SUDO_USER:-$USER}"
TARGET_UID="$(id -u "$TARGET_USER")"
TARGET_GID="$(id -g "$TARGET_USER")"

# 补丁 #15：取目标用户的真实家目录（dscl 权威，不受 sudo 的 $HOME 影响）
TARGET_HOME="$(dscl . -read "/Users/$TARGET_USER" NFSHomeDirectory 2>/dev/null | awk '{print $2}')"
if [ -z "$TARGET_HOME" ] || [ ! -d "$TARGET_HOME" ]; then
    echo "[!] 无法解析 $TARGET_USER 的家目录（dscl 返回：'$TARGET_HOME'）"
    exit 1
fi
AGENT_PLIST="$TARGET_HOME/Library/LaunchAgents/local.em7430.cellular.menu.plist"

uninstall() {
    echo "=== 卸载 EM7430 蜂窝 GUI ==="
    launchctl bootout "gui/$TARGET_UID/$AGENT_LABEL" 2>/dev/null || true
    launchctl bootout "system/$DAEMON_LABEL" 2>/dev/null || true

    # 优雅停止引擎，让它自动 Deactivate + Close + 删路由，避免残留 utun
    OLD_ENGINE=$(pgrep -f "$PRIV/local.em7430.mbim_lte" 2>/dev/null || true)
    if [ -n "$OLD_ENGINE" ]; then
        echo "[*] 停止运行中的引擎 PID=$OLD_ENGINE ..."
        kill -USR1 $OLD_ENGINE 2>/dev/null || true
        for i in {1..20}; do
            pgrep -f "$PRIV/local.em7430.mbim_lte" >/dev/null 2>&1 || break
            sleep 0.5
        done
        pgrep -f "$PRIV/local.em7430.mbim_lte" >/dev/null 2>&1 && \
            pkill -9 -f "$PRIV/local.em7430.mbim_lte" 2>/dev/null || true
    fi
    pkill -f "$HELPER" 2>/dev/null || true
    pkill -f "$APP/Contents/MacOS" 2>/dev/null || true

    rm -f "$AGENT_PLIST" "$DAEMON_PLIST"
    rm -rf "$APP"
    rm -f "$ENGINE" "$STATUS" "$HELPER" "$SMS"
    rm -rf "$SUPPORT"
    echo "[OK] 已卸载。ESP / OpenCore / 系统目录从未被修改，无需额外恢复。"
    echo "     若「登录项与扩展」里仍有残留条目，重启后会自动消失。"
    exit 0
}

[ "${1:-}" = "--uninstall" ] && uninstall

# ---------- 前置检查 ----------
echo "=== 前置检查 ==="
for f in "$BIN/mbim_lte" "$BIN/em74xx_status" "$BIN/CellularHelper" "$BIN/Cellular" "$BIN/em74xx_sms"; do
    if [ ! -x "$f" ]; then
        echo "[!] 缺少 $f —— 请先运行 ./build.sh"
        exit 1
    fi
done
echo "[OK] 构建产物齐全"

# 确认引擎是静态链接（不依赖 libusb dylib），否则装到系统目录会找不到库
if otool -L "$BIN/mbim_lte" | grep -qi "libusb"; then
    echo "[!] 引擎仍动态依赖 libusb。装到 $PRIV 后会因找不到 dylib 而失败。"
    echo "    请用静态库重建（build.sh 默认已是静态链接）。"
    exit 1
fi
if otool -L "$BIN/em74xx_sms" | grep -qi "libusb"; then
    echo "[!] em74xx_sms 仍动态依赖 libusb，装到 $PRIV 后会因找不到 dylib 而失败。"
    exit 1
fi
echo "[OK] 引擎/短信工具均为静态链接，可安全放入系统目录"

# 确认设备在线（非致命，仅提示）
if ! system_profiler SPUSBDataType 2>/dev/null | grep -q "EM7430"; then
    echo "[!] 警告：当前未在 USB 上发现 EM7430。"
    echo "    请确认 BIOS 里 WWAN 已启用。安装仍会继续。"
fi

echo
echo "=== 1. 安装引擎与 Helper 到 $PRIV ==="
# 先停掉正在运行的旧引擎：否则 install 覆盖运行中的二进制会报
# "Text file busy"，且会残留 utun 与 MBIM 会话。
# SIGTERM/SIGUSR1 由引擎自行处理，会自动 Deactivate + Close + 删路由。
OLD_ENGINE=$(pgrep -f "$PRIV/local.em7430.mbim_lte" 2>/dev/null || true)
if [ -n "$OLD_ENGINE" ]; then
    echo "[*] 检测到正在运行的旧引擎 PID=$OLD_ENGINE，先优雅停止..."
    kill -USR1 $OLD_ENGINE 2>/dev/null || true
    for i in {1..20}; do
        pgrep -f "$PRIV/local.em7430.mbim_lte" >/dev/null 2>&1 || break
        sleep 0.5
    done
    if pgrep -f "$PRIV/local.em7430.mbim_lte" >/dev/null 2>&1; then
        echo "[!] 优雅停止超时，强制结束"
        pkill -9 -f "$PRIV/local.em7430.mbim_lte" 2>/dev/null || true
        sleep 1
    fi
    echo "[OK] 旧引擎已停止"
fi

mkdir -p "$PRIV"
install -m 0755 -o root -g wheel "$BIN/mbim_lte"        "$ENGINE"
install -m 0755 -o root -g wheel "$BIN/em74xx_status"   "$STATUS"
install -m 0755 -o root -g wheel "$BIN/CellularHelper"  "$HELPER"
install -m 0755 -o root -g wheel "$BIN/em74xx_sms"      "$SMS"
echo "[OK] 已安装"

echo
echo "=== 2. 组装 App bundle ==="
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
install -m 0755 -o root -g wheel "$BIN/Cellular" "$APP/Contents/MacOS/EM7430Cellular"

# 复用上游图标（若存在；图标来自上游 macOS-Cellular，MIT）
ICON_SRC="$ROOT/Assets/Cellular.icns"
if [ -f "$ICON_SRC" ]; then
    cp "$ICON_SRC" "$APP/Contents/Resources/EM7430Cellular.icns"
    ICON_KEY="<key>CFBundleIconFile</key>
    <string>EM7430Cellular.icns</string>"
else
    ICON_KEY=""
fi

cat > "$APP/Contents/Info.plist" << PLISTEOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh_CN</string>
    <key>CFBundleDisplayName</key>
    <string>EM7430 蜂窝</string>
    <key>CFBundleExecutable</key>
    <string>EM7430Cellular</string>
    $ICON_KEY
    <key>CFBundleIdentifier</key>
    <string>local.em7430.cellular.menu</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>EM7430 蜂窝</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>LSMinimumSystemVersion</key>
    <string>13.0</string>
    <key>LSUIElement</key>
    <true/>
    <key>NSHighResolutionCapable</key>
    <true/>
</dict>
</plist>
PLISTEOF

chown -R root:wheel "$APP"
# ad-hoc 签名整个 bundle，避免 Gatekeeper 拒绝
codesign --force --deep --sign - "$APP" 2>/dev/null || true
echo "[OK] $APP"

echo
echo "=== 3. 创建数据目录（root:admin 0770，供 App 写命令文件）==="
mkdir -p "$COMMANDS"
chown root:admin "$SUPPORT" "$COMMANDS"
chmod 0770 "$SUPPORT" "$COMMANDS"
for F in state.json config apn-cache.tsv helper.log engine.log launchd.log standby.control; do
    [ -f "$SUPPORT/$F" ] || touch "$SUPPORT/$F"
    chown root:admin "$SUPPORT/$F"
    chmod 0644 "$SUPPORT/$F"
done
# 热备控制文件初始为"让出"（引擎读到非 1 内容一律让出，空文件同理）
echo "0" > "$SUPPORT/standby.control"
chown root:admin "$SUPPORT/standby.control"
chmod 0644 "$SUPPORT/standby.control"
# 若以 standby 模式安装，同步把 config 的 STANDBY 打开——
# 否则 Helper 不写控制文件，引擎链路常驻但永远不接管（死链路）
if [ "$ROUTE_MODE" = "standby" ]; then
    if grep -q '^STANDBY=' "$SUPPORT/config" 2>/dev/null; then
        sed -i '' 's/^STANDBY=.*/STANDBY=1/' "$SUPPORT/config"
    else
        echo "STANDBY=1" >> "$SUPPORT/config"
    fi
    echo "[OK] 热备模式：config 已写入 STANDBY=1"
fi
# App 需能写命令目录 -> 交给 admin 组写权限（已在 0770 中）
echo "[OK] $SUPPORT"

echo
echo "=== 4. 写入 LaunchDaemon（root Helper，开机自启）==="
cat > "$DAEMON_PLIST" << DEOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>$DAEMON_LABEL</string>

    <key>ProgramArguments</key>
    <array>
        <string>$HELPER</string>
    </array>

    <key>EnvironmentVariables</key>
    <dict>
        <!-- Helper 通过 ProcessInfo.environment 把这些变量透传给引擎 -->
        <key>CELLULAR_ROUTE_MODE</key>
        <string>$ROUTE_MODE</string>
        <key>CELLULAR_UTUN_UNIT</key>
        <string>$UTUN_UNIT</string>
        <key>PATH</key>
        <string>/sbin:/bin:/usr/sbin:/usr/bin</string>
    </dict>

    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <true/>
    <key>ProcessType</key>
    <string>Background</string>

    <key>StandardOutPath</key>
    <string>$SUPPORT/launchd.log</string>
    <key>StandardErrorPath</key>
    <string>$SUPPORT/launchd.log</string>
</dict>
</plist>
DEOF
chown root:wheel "$DAEMON_PLIST"; chmod 0644 "$DAEMON_PLIST"
plutil -lint "$DAEMON_PLIST" >/dev/null && echo "[OK] $DAEMON_PLIST"

echo
echo "=== 5. 写入 LaunchAgent（登录时启动菜单栏 App）==="
mkdir -p "$TARGET_HOME/Library/LaunchAgents"
cat > "$AGENT_PLIST" << AEOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>$AGENT_LABEL</string>
    <key>ProgramArguments</key>
    <array>
        <string>/usr/bin/open</string>
        <string>-g</string>
        <string>$APP</string>
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <dict>
        <key>SuccessfulExit</key>
        <false/>
    </dict>
</dict>
</plist>
AEOF
chown "$TARGET_UID:$TARGET_GID" "$AGENT_PLIST"; chmod 0644 "$AGENT_PLIST"
plutil -lint "$AGENT_PLIST" >/dev/null && echo "[OK] $AGENT_PLIST"

echo
echo "=== 6. 加载服务 ==="
launchctl bootout "system/$DAEMON_LABEL" 2>/dev/null || true

# 停掉可能仍在运行的旧进程，避免新旧二进制混用
pkill -f "$HELPER" 2>/dev/null || true
pkill -f "$APP/Contents/MacOS" 2>/dev/null || true
sleep 1

launchctl bootstrap system "$DAEMON_PLIST"
launchctl enable "system/$DAEMON_LABEL"
echo "[OK] Helper 已加载"

# LaunchAgent 必须以目标用户的 gui domain 加载
launchctl bootout "gui/$TARGET_UID/$AGENT_LABEL" 2>/dev/null || true
if launchctl asuser "$TARGET_UID" launchctl bootstrap "gui/$TARGET_UID" "$AGENT_PLIST" 2>/dev/null; then
    launchctl asuser "$TARGET_UID" launchctl enable "gui/$TARGET_UID/$AGENT_LABEL" 2>/dev/null || true
    echo "[OK] 菜单栏 App 已加载"
else
    echo "[!] LaunchAgent 自动加载失败（不影响功能）。"
    echo "    请手动执行：open $APP"
fi

echo
echo "============================================================"
echo " 安装完成"
echo "============================================================"
echo "  路由模式      : $ROUTE_MODE"
echo "  utun 单元号   : $UTUN_UNIT (0=动态分配)"
echo "  菜单栏图标    : 屏幕右上角「信号条」"
echo "  短信          : 菜单栏图标 →「短信（收件箱）」打开短信窗口"
echo "                 （后台常驻轮询未读，收到新短信弹系统通知）"
echo "  开机自启开关  : 系统设置 › 通用 › 登录项与扩展 › 允许在后台运行"
echo "  数据/日志目录 : $SUPPORT"
echo
echo "  下一步："
echo "    1. 点菜单栏图标 →「连接蜂窝」"
echo "    2. 看菜单里 IPv4 是否出现 10.x.x.x"
echo "    3. 验证联网（路由模式=$ROUTE_MODE）："
if [ "$ROUTE_MODE" = "override" ]; then
    echo "         ping -c 3 223.5.5.5"
elif [ "$ROUTE_MODE" = "standby" ]; then
    echo "         热备模式：链路常驻但不接管路由，Wi-Fi 断开约 1~4 秒内"
    echo "         自动接管（去抖 1s + 引擎轮询 250ms）。验证接管逻辑："
    echo "           关掉 Wi-Fi -> 看菜单「模式：热备 • 蜂窝已接管」"
    echo "           重开 Wi-Fi -> 3 秒后回到「热备待命」，流量走回 Wi-Fi"
else
    echo "         当前 keep 模式不接管路由，ping 仍走 Wi-Fi。"
    echo "         要单独验证蜂窝，请另开终端："
    echo "           sudo $ROOT/verify.sh 223.5.5.5"
fi
echo
echo "  卸载：sudo $ROOT/install-gui.sh --uninstall"
echo "============================================================"
