# Credits

本项目（EM7430 macOS Cellular）是在以下开源项目基础上开发的衍生作品。

## macOS Cellular — EM7455 / MC7455

- **作者：** Stefan Al Mare
- **仓库：** <https://github.com/StefanAlMare/macOS-Cellular-EM7455-MC7455>
- **协议：** MIT License

本项目的 MBIM/NCM 引擎（`src/mbim_lte.c`）、AT 状态查询工具
（`src/em7455_status.c` / `src/em7455_operator.c`）、菜单栏 App 与
root 常驻 Helper 的核心架构，派生自该上游项目，并针对
**Sierra Wireless EM7430**（富士通 LIFEBOOK U9311 黑苹果，USB 身份 `1199:9077`，
DOCOMO PRI 固件 `SWI9X30C_02.33.03.00`）做了如下扩展与改造：

- EM7430 USB 组合（IF3 / IF8 / IF12 / IF13）与多 PID 自适应识别；
- 富士通固件 AT 指令差异兼容（如 `AT+COPS?` 空字母名回退数字 PLMN）；
- 新增完整短信功能 `src/em74xx_sms.c`：PDU/UCS-2 编解码、收发、删除、
  本地短信库与系统通知；
- GFP / 路由策略（`keep` / `override` / `standby` / `net:`）等补丁。

详见 `docs/` 目录下的完整实施方案与驱动可行性方案。

## libusb

MBIM/数据通道与 AT 口通过 [libusb](https://libusb.info) 访问。
构建脚本默认将 libusb **静态链接**进二进制，产物无外部 dylib 依赖。
libusb 采用 LGPL-2.1 或更新版本授权（详见其发行包）。

---

*免责声明：本项目为非官方、用户态实现，并非 Apple 官方 WWAN 驱动，*
*亦不涉及 CoreTelephony 系统集成。使用前请确认符合当地法规与运营商条款。*