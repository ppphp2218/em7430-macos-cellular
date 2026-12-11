# EM7430 macOS Cellular

中文 · [English](README.en.md)

Sierra Wireless **EM7430** 4G LTE WWAN 网卡在 macOS（Hackintosh）上的**用户态蜂窝驱动栈**。

针对富士通 LIFEBOOK U9311 黑苹果（macOS Sequoia + OpenCore）内置的 EM7430 网卡，从
[StefanAlMare/macOS-Cellular-EM7455-MC7455](https://github.com/StefanAlMare/macOS-Cellular-EM7455-MC7455)（MIT）派生，
实现了 MBIM/NCM 数据链路、AT 状态遥测、菜单栏开关 App，以及**完整的短信收发**能力。

> [!IMPORTANT]
> 这是**非官方、纯用户态**实现，不是 Apple WWAN 驱动，也不做 CoreTelephony
> 系统集成（那需要 NetworkExtension 系统扩展 + 付费 Apple 开发者签名）。
> 它在「网卡能被 USB 枚举、但 macOS 无法建立蜂窝数据链路」的场景下，恢复可用的蜂窝上网。

---

## 功能特性

| 模块 | 说明 |
|---|---|
| MBIM/NCM 数据引擎 | `src/mbim_lte.c`：直接通过 libusb 与模组对话，建链后创建 utun 接口、下发路由与 DNS |
| 信号/运营商/PDP 遥测 | `src/em7455_status.c` / `src/em7455_operator.c`：走 AT 口 IF3，只读查询 |
| 菜单栏 App | 屏幕右上角「信号条」图标，一键连接/断开蜂窝，显示运营商、信号、APN、IP |
| 后台常驻 Helper | root 态守护进程，开机自启，监测 Wi-Fi/以太网并自动回退蜂窝 |
| **短信收发** | `src/em74xx_sms.c`：PDU/UCS-2 编解码，读取 / 回复 / 发送 / 删除 / 导出，本地短信库 + 系统通知 |

### 短信能力（本项目新增）

- **读取**：从 SIM 卡读取全部短信，中文 UCS-2 正确解码；
- **回复 / 发送**：PDU 模式（SMS-SUBMIT，DCS=UCS-2）发送，支持中文与目标号码；
- **本地短信库**：短信读入后落盘到本地 JSON，随后清空 SIM 卡插槽（规避 50 条容量上限），
  收件箱 / 导出均读本地库；
- **后台常驻通知**：每 8 秒轮询，新短信到达弹出 macOS 系统通知；
- **导出**：短信窗口内一键导出为 `.txt` 文本。

---

## 硬件要求

- 富士通 LIFEBOOK U9311（或其它内置 Sierra Wireless EM7430 的机型）；
- 网卡 USB 身份为 `1199:9077`（DOCOMO PRI 固件 `SWI9X30C_02.33.03.00`）；
  代码已按多 PID 自适应，其它 EM74xx PID（如 `9071`/`9079`/`901c`/`901d`/`9041`/`9042`）也在识别范围内；
- **BIOS 中必须启用 WWAN**（这是设备能否被枚举的决定性前提）；
- 一张已激活的 SIM 卡（本方案实测中国联通 / APN `3gnet`）。

> 该驱动面向 EM74xx 系列。EM7455 / MC7455 的原生支持请直接使用上游仓库。

---

## 依赖与构建

### 依赖

- macOS（本项目在 Sequoia 15.x 下开发验证）
- Xcode Command Line Tools（`clang` / `swiftc`）
- `libusb-1.0` **静态库**

### 构建步骤

```bash
# 1. 准备 libusb 静态库（一次性）
mkdir -p /tmp/builddeps && cd /tmp/builddeps
curl -sSL -o l.tar.bz2 https://github.com/libusb/libusb/releases/download/v1.0.27/libusb-1.0.27.tar.bz2
tar xjf l.tar.bz2 && cd libusb-1.0.27
make clean 2>/dev/null || true
./configure --prefix=/tmp/builddeps/libusb-static \
    --disable-shared --enable-static CFLAGS="-arch x86_64 -O2"
make -j4 && make install

# 2. 回到项目根目录构建全部目标（含 GUI）
./build.sh
# 仅构建 C 引擎/工具，跳过 GUI：
./build.sh --no-gui
```

产物全部落在 `bin/`（引擎、AT 工具、短信工具、菜单栏 App）。二进制**静态链接 libusb**，可直接放入系统目录。

### 安装到系统

```bash
sudo -E ./install-gui.sh              # 默认路由模式 keep（不接管 Wi-Fi）
sudo -E CELLULAR_ROUTE_MODE=override ./install-gui.sh   # 蜂窝接管默认路由
sudo -E CELLULAR_ROUTE_MODE=standby  ./install-gui.sh   # 热备：Wi-Fi 断开自动接管
```

安装内容：

| 路径 | 作用 |
|---|---|
| `/Applications/EM7430Cellular.app` | 菜单栏开关 App（用户态） |
| `/Library/PrivilegedHelperTools/local.em7430.mbim_lte` | 数据引擎（root） |
| `/Library/PrivilegedHelperTools/local.em7430.CellularHelper` | 常驻 Helper（root，开机自启） |
| `/Library/PrivilegedHelperTools/local.em7430.em74xx_*` | 状态 / 运营商 / 短信 AT 工具 |
| `/Library/Application Support/EM7430Cellular/` | 状态 / 命令 / 日志 / 短信本地库目录 |

卸载：`sudo -E ./install-gui.sh --uninstall`（不改 ESP / OpenCore / 系统目录）。

---

## 使用

1. 点菜单栏「信号条」图标 → **连接蜂窝**；
2. 观察菜单里是否出现联通分配的 IPv4（`10.x.x.x`）；
3. 验证联网：`ping -c 3 223.5.5.5`（`keep` 模式下需用 `sudo ./verify.sh 223.5.5.5` 走蜂窝）；
4. **短信**：菜单栏图标 →「短信（收件箱）」打开独立窗口，可读 / 回复 / 发送 / 删除 / 导出；
   收到新短信会自动弹出系统通知。

### 路由模式

| 模式 | 行为 |
|---|---|
| `keep`（默认） | 只配 IP，不改默认路由、不发布系统 DNS，不影响 Wi-Fi |
| `override` | 蜂窝接管默认路由与 DNS |
| `standby` | 链路常驻待命，Wi-Fi 断开约 1–4 秒自动接管 |
| `net:CIDR` | 仅对指定网段走蜂窝 |

---

## 目录结构

```
├── build.sh              # 构建脚本（C 引擎 + SWift GUI）
├── install-gui.sh        # 安装 / 卸载到系统目录
├── start.sh / verify.sh  # 手工建链 / 连通性验证
├── diag.sh               # 诊断脚本
├── src/
│   ├── mbim_lte.c        # MBIM/NCM 数据引擎
│   ├── em7455_status.c   # 信号 / 运营商 / PDP 状态
│   ├── em7455_operator.c # 运营商查询
│   ├── em74xx_sms.c      # 短信读写/发送/删除
│   └── atport_lock.h     # AT 口跨进程 flock 串行化
├── gui/src/
│   ├── CellularApp.swift # 菜单栏 App（含短信窗口）
│   └── CellularHelper.swift # root 常驻 Helper
├── tests/                # 单元测试（路由命令拼接等，无需 root）
├── patches/              # 相对上位源的改动补丁
└── docs/                 # 完整实施方案 & 驱动可行性方案
```

---

## 已知限制与免责声明

- **非 Apple WWAN 驱动**：不会出现在「系统设置 › 网络」服务列表（那需要 NetworkExtension 系统扩展 + 付费 Apple 签名）。
- **需要 root**：创建 utun / 配置接口必须 root 权限。
- **短信通知**：App 为 ad-hoc 签名（LSUIElement 菜单栏应用），若原生通知未授权持久化，
  会回退到 `osascript` 通知通道。
- **自担风险**：请确认使用符合当地法规与运营商条款；本项目不承担因使用本软件造成的任何直接或间接损失。

---

## 许可证

[MIT License](LICENSE) · Copyright (c) 2026 Tengyu Lu (ppphp2218)

本项目派生自 [macOS Cellular — EM7455 / MC7455](https://github.com/StefanAlMare/macOS-Cellular-EM7455-MC7455)（MIT），
致谢见 [CREDITS.md](CREDITS.md)。