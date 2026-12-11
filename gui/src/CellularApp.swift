
import AppKit
import Foundation
import UserNotifications

/* 本地短信库条目（落盘 JSON 的顶层模型，AppDelegate 与短信窗口共用） */
struct StoredSMS: Codable {
    let id: String
    let sender: String
    let timestamp: String
    let text: String
    let receivedAt: Double
}

struct LTEState: Codable {
    let helperVersion: String
    let running: Bool
    let pids: [Int32]
    let utun: String
    let ipv4: String
    let ipv6: String
    let provider: String
    let signalBars: Int
    let signalDBm: Int?
    let signalKnown: Bool
    let apnMode: String
    let activeAPN: String
    let preferredAPN: String
    let connectionPhase: String
    let autoEnabled: Bool
    /* 补丁 #13：热备状态。可选以兼容旧版 Helper 写的 state.json */
    let standbyEnabled: Bool?
    let standbyActive: Bool?
    let wifi: Bool
    let ethernet: Bool
    let monitorsReady: Bool
    let primary: String
    let ipv6LTE: Bool
    let lastAction: String
    let lastError: String
    let timestamp: Double
}

final class EM7430AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate, UNUserNotificationCenterDelegate {
    private let supportDir = "/Library/Application Support/EM7430Cellular"
    private let commandsDir = "/Library/Application Support/EM7430Cellular/Commands"
    private let statePath = "/Library/Application Support/EM7430Cellular/state.json"
    private let engineLogPath = "/Library/Application Support/EM7430Cellular/engine.log"
    private let helperLogPath = "/Library/Application Support/EM7430Cellular/helper.log"

    private var statusItem: NSStatusItem!

    private var statusLine: NSMenuItem!
    private var operatorLine: NSMenuItem!
    private var signalLine: NSMenuItem!
    private var apnLine: NSMenuItem!
    private var modeLine: NSMenuItem!
    private var primaryLine: NSMenuItem!
    private var ipv4Line: NSMenuItem!
    private var ipv6Line: NSMenuItem!
    private var routeModeLine: NSMenuItem!

    private var autoItem: NSMenuItem!
    private var standbyItem: NSMenuItem!
    private var connectItem: NSMenuItem!
    private var disconnectItem: NSMenuItem!

    private var currentState: LTEState?
    private var timer: Timer?

    /* ===== SMS 相关 ===== */
    /* 短信底层工具（用户态即可 claim USB AT 口，无需 root） */
    private let smsToolCandidates = [
        "/Library/PrivilegedHelperTools/local.em7430.em74xx_sms",
        "/Applications/EM7430Cellular.app/Contents/Resources/em74xx_sms"
    ]
    private var smsItem: NSMenuItem!
    private var smsWindowController: SMSWindowController?
    private var smsTimer: Timer?
    /* 短信本地存储：从卡读到的短信落盘后即清卡，收件箱/通知都基于本地库 */
    private var smsPolling = false
    private var smsStoreMigrating = false

    /* 短信本地库路径（用户目录可写，不需要 root） */
    private var smsStoreDir: String {
        let home = NSHomeDirectory()
        return home + "/Library/Application Support/EM7430Cellular/sms-local"
    }
    private var smsStorePath: String {
        return smsStoreDir + "/inbox.json"
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.setActivationPolicy(.accessory)

        statusItem = NSStatusBar.system.statusItem(
            withLength: NSStatusItem.variableLength
        )

        if let button = statusItem.button {
            /* 补丁 #15：纯图标，无标题（原为 imageLeft + " 蜂窝"） */
            button.imagePosition = .imageOnly
            button.image = statusIcon(connected: false, bars: 0)
            button.title = ""
            button.toolTip = "EM7430 蜂窝网络 · 检测中…"
        }

        let menu = NSMenu()
        menu.delegate = self

        statusLine = disabledItem("蜂窝：检测中…")
        operatorLine = disabledItem("运营商：检测中…")
        signalLine = disabledItem("信号：检测中…")
        apnLine = disabledItem("APN：自动 • 就绪")
        modeLine = disabledItem("模式：检测中…")
        primaryLine = disabledItem("主链路：检测中…")
        ipv4Line = disabledItem("IPv4：—")
        ipv6Line = disabledItem("蜂窝 IPv6：—")
        routeModeLine = disabledItem(routeModeText())

        menu.addItem(statusLine)
        menu.addItem(operatorLine)
        menu.addItem(signalLine)
        menu.addItem(apnLine)
        menu.addItem(modeLine)
        menu.addItem(primaryLine)
        menu.addItem(ipv4Line)
        menu.addItem(ipv6Line)
        menu.addItem(routeModeLine)

        menu.addItem(.separator())

        autoItem = NSMenuItem(
            title: "自动回落（Wi-Fi 断开时启用）",
            action: #selector(toggleAuto),
            keyEquivalent: ""
        )

        autoItem.target = self
        menu.addItem(autoItem)

        /* 补丁 #13：热备开关。蜂窝链路常驻，Wi-Fi 断开秒级接管 */
        standbyItem = NSMenuItem(
            title: "热备（蜂窝常驻，Wi-Fi 断开无缝接管）",
            action: #selector(toggleStandby),
            keyEquivalent: ""
        )

        standbyItem.target = self
        menu.addItem(standbyItem)

        connectItem = NSMenuItem(
            title: "连接蜂窝",
            action: #selector(connectLTE),
            keyEquivalent: ""
        )

        connectItem.target = self
        menu.addItem(connectItem)

        disconnectItem = NSMenuItem(
            title: "断开蜂窝",
            action: #selector(disconnectLTE),
            keyEquivalent: ""
        )

        disconnectItem.target = self
        menu.addItem(disconnectItem)

        menu.addItem(.separator())

        /* ===== SMS 入口 ===== */
        smsItem = NSMenuItem(
            title: "短信（收件箱）",
            action: #selector(openSMSWindow),
            keyEquivalent: ""
        )
        smsItem.target = self
        menu.addItem(smsItem)

        menu.addItem(.separator())

        let refreshOperatorItem = NSMenuItem(
            title: "刷新运营商",
            action: #selector(refreshOperator),
            keyEquivalent: ""
        )

        refreshOperatorItem.target = self
        menu.addItem(refreshOperatorItem)

        let engineLogItem = NSMenuItem(
            title: "打开引擎日志",
            action: #selector(openEngineLog),
            keyEquivalent: ""
        )

        engineLogItem.target = self
        menu.addItem(engineLogItem)

        let helperLogItem = NSMenuItem(
            title: "打开后台服务日志",
            action: #selector(openHelperLog),
            keyEquivalent: ""
        )

        helperLogItem.target = self
        menu.addItem(helperLogItem)

        let folderItem = NSMenuItem(
            title: "打开数据目录",
            action: #selector(openSupportFolder),
            keyEquivalent: ""
        )

        folderItem.target = self
        menu.addItem(folderItem)

        menu.addItem(.separator())

        /*
         * ===== EM7430 适配新增：跳转系统设置的后台项管理 =====
         *
         * macOS 13 Ventura 起，系统在「系统设置 › 通用 › 登录项与扩展 ›
         * 允许在后台运行」里为每个后台项（LaunchDaemon / LaunchAgent）
         * 提供了一个【系统级开关】，关闭后该后台项不会随开机启动。
         *
         * 这是用户能在系统设置里真正"开关"本方案的地方 ——
         * 但它控制的是【是否开机自启】，不是"是否联网"。
         * 联网开关请用上面的「连接蜂窝 / 断开蜂窝」。
         *
         * 说明：蜂窝服务不会出现在「系统设置 › 网络」的服务列表里。
         * 那需要 NetworkExtension / NEPacketTunnelProvider 系统扩展，
         * 而系统扩展必须用付费 Apple 开发者账号签名才能安装，
         * 本机无任何签名身份（security find-identity 返回 0 个），
         * 故该路径不可行。菜单栏开关是等效且可用的方案。
         */
        let loginItemsItem = NSMenuItem(
            title: "系统设置 › 登录项与扩展…",
            action: #selector(openLoginItemsSettings),
            keyEquivalent: ""
        )

        loginItemsItem.target = self
        menu.addItem(loginItemsItem)

        let loginLine = disabledItem("开机自启：已启用（可在上面的系统设置中关闭）")
        menu.addItem(loginLine)

        let quitItem = NSMenuItem(
            title: "退出",
            action: #selector(quitApp),
            keyEquivalent: "q"
        )

        quitItem.target = self
        menu.addItem(quitItem)

        statusItem.menu = menu

        refreshStatus()

        timer = Timer.scheduledTimer(
            withTimeInterval: 1.0,
            repeats: true
        ) { [weak self] _ in
            self?.refreshStatus()
        }

        /* ===== 短信后台服务：授权通知 + 常驻轮询未读 ===== */
        setupNotifications()
        startSMSPolling()
    }

    /* 申请系统级通知授权（菜单栏 App 有 bundle id，可弹通知）。
     * 菜单栏 App 是 .accessory，通知授权弹框常被吞，故先激活到前台。 */
    private func setupNotifications() {
        /* 让 App 短暂到前台，确保授权弹框能显示 */
        NSApp.activate(ignoringOtherApps: true)

        let center = UNUserNotificationCenter.current()
        center.delegate = self
        center.requestAuthorization(options: [.alert, .sound, .badge]) { [weak self] granted, error in
            DispatchQueue.main.async {
                if let error = error {
                    NSLog("[SMS] 通知授权失败: \(error.localizedDescription)")
                } else if granted {
                    NSLog("[SMS] 通知授权已授予")
                } else {
                    NSLog("[SMS] 通知授权被拒绝，将不弹系统通知")
                }
                /* 授权结束后收回前台，恢复纯菜单栏形态 */
                self?.checkNotificationPermission()
            }
        }
    }

    /* 检查并给出明确提示（授权被拒时引导用户去系统设置开启） */
    private func checkNotificationPermission() {
        UNUserNotificationCenter.current().getNotificationSettings { settings in
            DispatchQueue.main.async {
                switch settings.authorizationStatus {
                case .authorized, .provisional:
                    NSLog("[SMS] 通知状态：已授权")
                case .denied:
                    NSLog("[SMS] 通知状态：已被拒绝，需到系统设置开启")
                    self.openNotificationSettings()
                case .notDetermined:
                    NSLog("[SMS] 通知状态：未决定")
                @unknown default:
                    break
                }
            }
        }
    }

    /* 引导用户到系统设置的通知授权页 */
    private func openNotificationSettings() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.Notifications-Settings.extension") {
            NSWorkspace.shared.open(url)
        } else if let url = URL(string: "x-apple.systempreferences:com.apple.preference.notifications") {
            NSWorkspace.shared.open(url)
        }
    }

    /*
     * 关键：App 即使在前台，新短信也要弹系统横幅（不静默）。
     * 未实现此代理时，前台期间通知不会显示——等效于"通知失效"。
     */
    func userNotificationCenter(
        _ center: UNUserNotificationCenter,
        willPresent notification: UNNotification,
        withCompletionHandler completionHandler: @escaping (UNNotificationPresentationOptions) -> Void
    ) {
        if #available(macOS 11.0, *) {
            completionHandler([.banner, .list, .sound])
        } else {
            completionHandler([.alert, .sound])
        }
    }

    /* 点击通知 → 打开短信窗口 */
    func userNotificationCenter(
        _ center: UNUserNotificationCenter,
        didReceive response: UNNotificationResponse,
        withCompletionHandler completionHandler: @escaping () -> Void
    ) {
        openSMSWindow()
        completionHandler()
    }

    /*
     * 短信后台常驻：每 8 秒全量 list 一次，把卡上短信落到本地库后清空卡，
     * 用"本地库内容指纹"做差分，新指纹即"新短信"，弹系统通知。
     *
     * 为什么不用 unread：这张 DOCOMO PRI 固件的 EM7430 收到短信后，
     * AT+CMGL="REC UNREAD" 恒返回空（所有短信直接是 REC READ），
     * 无法用"未读"标记可靠捕获新短信。故改用全量差分。
     *
     * 为什么清卡：SIM 存储只有 50 个插槽，满了就收不进新短信（实测
     * 50/50 满，47 条是垃圾）。所以短信落本地库后立即 AT+CMGD=1,4 清空，
     * 让卡永远留出空间。收件箱/导出都读本地库，不再依赖卡上残留。
     */
    private func startSMSPolling() {
        guard smsTimer == nil else { return }

        smsTimer = Timer.scheduledTimer(
            withTimeInterval: 8.0,
            repeats: true
        ) { [weak self] _ in
            self?.pollInboxFromCard()
        }

        /* 启动先同步一次（首次会把卡上历史全部迁移到本地，不弹通知） */
        pollInboxFromCard()
    }

    private func smsToolPath() -> String? {
        for p in smsToolCandidates {
            if FileManager.default.isExecutableFile(atPath: p) {
                return p
            }
        }
        return nil
    }

    /* ---- 本地短信库读写 ---- */

    private func loadStoredSMS() -> [StoredSMS] {
        guard let data = try? Data(contentsOf: URL(fileURLWithPath: smsStorePath)),
              let arr = try? JSONDecoder().decode([StoredSMS].self, from: data)
        else { return [] }
        /* 最新在前（receivedAt 降序），收件箱/导出都保持这个顺序 */
        return arr.sorted { $0.receivedAt > $1.receivedAt }
    }

    private func saveStoredSMS(_ list: [StoredSMS]) {
        let fm = FileManager.default
        do {
            try fm.createDirectory(atPath: smsStoreDir, withIntermediateDirectories: true)
            let encoder = JSONEncoder()
            encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
            let data = try encoder.encode(list)
            try data.write(to: URL(fileURLWithPath: smsStorePath), options: .atomic)
        } catch {
            NSLog("[SMS] 写本地库失败: \(error.localizedDescription)")
        }
    }

    /*
     * 核心轮询 + 迁移：
     *  1) em74xx_sms list 读卡上全部短信。
     *  2) 与本地库按「sender+timestamp+text」指纹比对，新出现的算新短信。
     *  3) 新短信追加进本地库（存到 inbox.json），并弹系统通知。
     *  4) 卡上短信全部落库后，em74xx_sms delete-all 清空卡，释放 SIM 插槽。
     *
     * 首次运行时本地库为空：会把卡上历史全部迁移入库（不弹通知），
     * 之后每次只有真正新到的短信才触发通知。
     */
    private func pollInboxFromCard() {
        guard !smsPolling else { return }
        guard let tool = smsToolPath() else { return }

        smsPolling = true
        DispatchQueue.global(qos: .utility).async { [weak self] in
            defer { self?.smsPolling = false }
            guard let self = self else { return }

            let (status, output) = self.runTool(tool, ["list"])
            guard status == 0 else { return }

            guard let data = output.data(using: .utf8),
                  let array = try? JSONSerialization.jsonObject(with: data) as? [[String: Any]]
            else { return }

            var existing = self.loadStoredSMS()
            /* 首次迁移标记：本地库原来为空 → 卡上历史全部算"已存在"，不弹通知 */
            let isFirstMigration = existing.isEmpty
            var existingKeys = Set(existing.map { self.fingerprint($0) })

            var newMessages: [StoredSMS] = []
            var appended: [StoredSMS] = []

            for item in array {
                let sender = item["sender"] as? String ?? ""
                let timestamp = item["ts"] as? String ?? ""
                let text = item["text"] as? String ?? ""

                let stored = StoredSMS(
                    id: UUID().uuidString,
                    sender: sender,
                    timestamp: timestamp,
                    text: text,
                    receivedAt: Date().timeIntervalSince1970
                )

                let fp = self.fingerprint(stored)
                if !existingKeys.contains(fp) {
                    /* 新短信：进入 local 库；非首次迁移才计入"待通知列表" */
                    existingKeys.insert(fp)
                    appended.append(stored)
                    if !isFirstMigration {
                        newMessages.append(stored)
                    }
                }
            }

            if !appended.isEmpty {
                existing.append(contentsOf: appended)
                self.saveStoredSMS(existing)

                /* 只对"非首次迁移"的新短信弹通知（首次迁移静默入库） */
                for msg in newMessages {
                    self.postSMSNotification(sender: msg.sender, preview: msg.text)
                }

                DispatchQueue.main.async {
                    self.smsItem?.title = newMessages.isEmpty
                        ? "短信（收件箱）"
                        : "短信（收件箱 · \(newMessages.count) 条新短信）"
                    /* 立即刷新已打开的短信窗口 */
                    self.smsWindowController?.reload()
                }
            } else {
                DispatchQueue.main.async {
                    self.smsItem?.title = "短信（收件箱）"
                }
            }

            /* 卡上内容已全部落本地 → 清空 SIM 释放插槽 */
            if !array.isEmpty {
                self.runTool(tool, ["delete-all"])
            }
        }
    }

    private func fingerprint(_ m: StoredSMS) -> String {
        return m.sender + "\u{1f}" + m.timestamp + "\u{1f}" + m.text
    }

    private func runTool(_ tool: String, _ args: [String]) -> (Int32, String) {
        let process = Process()
        let pipe = Pipe()
        process.executableURL = URL(fileURLWithPath: tool)
        process.arguments = args
        process.standardOutput = pipe
        process.standardError = pipe
        process.standardInput = FileHandle.nullDevice

        do {
            try process.run()
        } catch {
            return (-1, error.localizedDescription)
        }

        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        return (process.terminationStatus, String(data: data, encoding: .utf8) ?? "")
    }

    /* 弹系统级通知；点击通知打开短信窗口。
     *
     * 双通道策略（关键）：
     *  - 本 App 是 ad-hoc 签名（无 TeamIdentifier），UNUserNotificationCenter
     *    的通知授权横幅在 macOS 上无法对这类 App 正常弹出/落库，导致
     *    用户永远收不到授权提示、通知也不生效。
     *  - 故 fallback 到进程外 `osascript display notification`，它不受
     *    App 签名限制，走系统通知通道（实测可用）。
     * 先试 UNUserNotificationCenter（若已授权则用原生通知，含声音）；
     * 未授权则退化为 osascript 弹横幅。 */
    private func postSMSNotification(sender: String, preview: String) {
        let center = UNUserNotificationCenter.current()
        center.getNotificationSettings { [weak self] settings in
            let authorized =
                settings.authorizationStatus == .authorized ||
                settings.authorizationStatus == .provisional

            if authorized {
                self?.postNativeNotification(sender: sender, preview: preview)
            } else {
                self?.postAppleScriptNotification(sender: sender, preview: preview)
            }
        }
    }

    private func postNativeNotification(sender: String, preview: String) {
        let content = UNMutableNotificationContent()
        content.title = "收到新短信"
        content.subtitle = sender.isEmpty ? "未知号码" : sender
        content.body = preview
        content.sound = .default

        let request = UNNotificationRequest(
            identifier: "sms-\(Date().timeIntervalSince1970)",
            content: content,
            trigger: nil
        )
        UNUserNotificationCenter.current().add(request) { error in
            if let error = error {
                NSLog("[SMS] 原生通知投递失败: \(error.localizedDescription)")
            }
        }
    }

    private func postAppleScriptNotification(sender: String, preview: String) {
        let sub = sender.isEmpty ? "未知号码" : sender
        /* 标题固定、正文为预览（截断过长内容），用引号安全转义 */
        let safePreview = preview
            .replacingOccurrences(of: "\"", with: "'")
            .replacingOccurrences(of: "\\", with: "")

        let script =
            "display notification \"" + safePreview + "\" with title \"收到新短信\" subtitle \"" + sub + "\""

        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
        process.arguments = ["-e", script]
        process.standardOutput = FileHandle.nullDevice
        process.standardError = FileHandle.nullDevice
        try? process.run()
        process.waitUntilExit()
    }

    @objc private func openSMSWindow() {
        if smsWindowController == nil {
            smsWindowController = SMSWindowController()
            smsWindowController?.onDeleteOrSend = { [weak self] in
                /* 发送/删除后立即刷新本地库视图 */
                self?.smsWindowController?.reload()
            }
            smsWindowController?.storeProvider = { [weak self] in
                self?.loadStoredSMS() ?? []
            }
            smsWindowController?.storeWriter = { [weak self] list in
                self?.saveStoredSMS(list)
            }
        }

        smsWindowController?.showWindow(nil)
        smsWindowController?.window?.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        smsWindowController?.reload()
    }

    func menuWillOpen(_ menu: NSMenu) {
        /*
         * Doar citim un JSON local mic. Nu lansam ps/route/shell
         * pe main thread, deci pastram corectia de responsivitate v1.5.
         */
        /*
         * ===== EM7430 适配新增 =====
         * 路由模式行只在菜单打开时读一次 plist，
         * 不放进每秒的 refreshStatus()，避免无谓的文件 I/O。
         */
        routeModeLine?.title = routeModeText()

        refreshStatus()
    }

    /*
     * 补丁 #15（U9311 适配）：菜单栏改为纯图标，亮灭表示连接状态。
     *
     * 用户要求："常驻栏不要那么大，就光显示一个网络信号，通过这个
     * 网络信号图标的亮灭来显示连没连接。不用后面的运营商名称还有 4G。"
     *
     * 原实现 signalImage(bars:known:) + button.title = " 运营商名"：
     * 图标只反映信号强度、与"是否连接"无关，标题还占掉一大截宽度。
     *
     * 新语义（亮灭 = 连接状态）：
     *   connected      -> 点亮 bars 格；至少点亮 1 格，避免"已连接但
     *                     信号读数为 0"时看起来像灭（歧义）
     *   未连接          -> 四格全暗，整体呈"灭"态
     *   available=false -> 再暗一档，与"服务正常但没连"区分开
     *
     * 标题一律置空；运营商/IP/网卡等信息移到 toolTip（悬停可见），
     * 下拉菜单里的文字行保持不变，信息不丢失。
     */
    private func statusIcon(
        connected: Bool,
        bars: Int,
        available: Bool = true
    ) -> NSImage {
        let size = NSSize(width: 18, height: 14)
        let active = max(0, min(4, bars))

        /* 已连接时至少点亮 1 格，保证"亮"一定看得见了 */
        let lit = connected ? max(1, active) : 0

        let litAlpha: CGFloat = available ? 1.0 : 0.30
        let unlitAlpha: CGFloat = available ? 0.20 : 0.10

        let image = NSImage(
            size: size,
            flipped: false
        ) { _ in
            let heights: [CGFloat] = [3.0, 6.0, 9.0, 12.0]
            let width: CGFloat = 2.6
            let gap: CGFloat = 1.4
            let startX: CGFloat = 1.2
            let baseline: CGFloat = 1.0

            for i in 0..<4 {
                let alpha = i < lit ? litAlpha : unlitAlpha

                NSColor.labelColor
                    .withAlphaComponent(alpha)
                    .setFill()

                let barRect = NSRect(
                    x: startX + CGFloat(i) * (width + gap),
                    y: baseline,
                    width: width,
                    height: heights[i]
                )

                NSBezierPath(
                    roundedRect: barRect,
                    xRadius: 0.8,
                    yRadius: 0.8
                ).fill()
            }

            return true
        }

        image.isTemplate = false
        return image
    }

    /* 补丁 #15：标题清空后，运营商/IP 等信息移到悬停提示 */
    private func statusToolTip(_ state: LTEState) -> String {
        let provider = normalizedProvider(state.provider)
        let suffix = provider.isEmpty ? "" : " · \(provider)"

        switch state.connectionPhase {
        case "connected":
            var parts = ["蜂窝已连接"]

            if !provider.isEmpty {
                parts.append(provider)
            }

            if !state.ipv4.isEmpty {
                parts.append(state.ipv4)
            }

            if !state.utun.isEmpty {
                parts.append(state.utun)
            }

            return parts.joined(separator: " · ")

        case "connecting":
            return "蜂窝连接中…" + suffix

        default:
            return "蜂窝未连接" + suffix
        }
    }

    private func disabledItem(_ title: String) -> NSMenuItem {
        let item = NSMenuItem(
            title: title,
            action: nil,
            keyEquivalent: ""
        )

        item.isEnabled = false
        return item
    }

    private func loadState() -> LTEState? {
        guard
            let data = try? Data(
                contentsOf: URL(fileURLWithPath: statePath)
            ),
            !data.isEmpty
        else {
            return nil
        }

        return try? JSONDecoder().decode(
            LTEState.self,
            from: data
        )
    }

    private func normalizedProvider(_ raw: String) -> String {
        let clean = raw
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .replacingOccurrences(
                of: #"\s+"#,
                with: " ",
                options: .regularExpression
            )

        guard !clean.isEmpty else {
            return "蜂窝"
        }

        let words = clean.split(separator: " ").map(String.init)

        if words.count >= 2 && words.count % 2 == 0 {
            let half = words.count / 2
            let first = Array(words[0..<half])
            let second = Array(words[half..<words.count])

            if first.map({ $0.lowercased() }) ==
               second.map({ $0.lowercased() }) {
                return first.joined(separator: " ")
            }
        }

        return clean
    }

    /* 补丁 #15：shortProvider 已无调用点（菜单栏不再显示运营商名），删除 */

    private func refreshStatus() {
        guard let state = loadState() else {
            currentState = nil

            statusLine.title = "蜂窝：后台服务不可用"
            operatorLine.title = "运营商：—"
            signalLine.title = "信号：—"
            apnLine.title = "APN：—"
            modeLine.title = "模式：—"
            primaryLine.title = "主链路：—"
            ipv4Line.title = "IPv4: —"
            ipv6Line.title = "蜂窝 IPv6：—"

            autoItem.state = .off
            standbyItem.state = .off
            connectItem.isEnabled = false
            disconnectItem.isEnabled = false

            statusItem.button?.title = ""
            statusItem.button?.image =
                statusIcon(connected: false, bars: 0, available: false)
            statusItem.button?.toolTip = "蜂窝 · 后台服务不可用"
            return
        }

        /*
         * 补丁 #11（U9311 适配）：
         *
         * 上游用 5 秒判定 Helper 是否存活。但 Helper 主循环里要跑
         * AT 查询（claim USB 口），在引擎正在建链、USB 被占用时，
         * 单次查询可能需要数秒；叠加后很容易超过 5 秒，导致 App
         * 误报"后台服务无响应"并把连接按钮禁用——用户点什么都没用。
         *
         * Helper 侧已改为每轮先写心跳再跑慢查询（补丁 #9/#12），
         * 这里同步放宽到 12 秒，避免误报。
         */
        let age = Date().timeIntervalSince1970 - state.timestamp

        guard age < 12 else {
            currentState = state

            statusLine.title = "蜂窝：后台服务无响应"
            operatorLine.title = "运营商：\(normalizedProvider(state.provider))"
            signalLine.title = signalText(state)
            apnLine.title = apnText(state)
            modeLine.title = "模式：—"
            primaryLine.title = "主链路：—"
            ipv4Line.title = "IPv4: —"
            ipv6Line.title = "蜂窝 IPv6：—"

            connectItem.isEnabled = false
            disconnectItem.isEnabled = false

            statusItem.button?.title = ""
            statusItem.button?.image = statusIcon(
                connected: false,
                bars: state.signalBars,
                available: false
            )
            statusItem.button?.toolTip = "蜂窝 · 后台服务无响应"

            return
        }

        currentState = state

        /*
         * 补丁 #15：纯图标 + 亮灭表示连接状态，标题清空。
         *
         * 判定用 running（引擎在跑 = 链路已建立）。连接中时 running
         * 仍为 false，图标保持"灭"；链路起来后点亮。这样"亮"始终
         * 等于"有蜂窝可用"，不会闪。
         */
        let connectedNow = state.running

        statusItem.button?.title = ""
        statusItem.button?.image = statusIcon(
            connected: connectedNow,
            bars: state.signalBars
        )
        statusItem.button?.toolTip = statusToolTip(state)

        if !state.monitorsReady {
            primaryLine.title = "主链路：检测中…"
        } else {
            primaryLine.title = "主链路：\(state.primary)"
        }

        operatorLine.title =
            "运营商：\(normalizedProvider(state.provider))"

        signalLine.title = signalText(state)

        /* 补丁 #13：热备是独立模式，优先于自动回落显示 */
        let standbyOn = state.standbyEnabled ?? false

        if standbyOn {
            modeLine.title = (state.standbyActive ?? false)
                ? "模式：热备 • 蜂窝已接管"
                : "模式：热备待命（Wi-Fi 断开自动接管）"
        } else {
            modeLine.title =
                state.autoEnabled
                ? "模式：自动回落"
                : "模式：手动"
        }

        autoItem.state =
            state.autoEnabled ? .on : .off
        standbyItem.state = standbyOn ? .on : .off

        switch state.connectionPhase {
        case "connected":
            let detail =
                state.utun.isEmpty ? "" : " • \(state.utun)"

            statusLine.title =
                "蜂窝：已连接\(detail)"

            ipv4Line.title =
                state.ipv4.isEmpty
                ? "IPv4：已连接"
                : "IPv4：\(state.ipv4)"

        case "connecting":
            statusLine.title = "蜂窝：连接中…"
            ipv4Line.title = "IPv4：等待承载建立…"

        default:
            statusLine.title = "蜂窝：未连接"
            ipv4Line.title = "IPv4: —"
        }

        /*
         * UI future-ready:
         * - daca motorul configureaza in viitor un IPv6 global pe utun,
         *   helper-ul il detecteaza si il afisam automat;
         * - pe bearer-ul actual, operatorul nu livreaza IPv6.
         *
         * Wi-Fi/Ethernet IPv6 nu este modificat de Cellular.
         */
        if state.ipv6LTE && !state.ipv6.isEmpty {
            ipv6Line.title = "蜂窝 IPv6：\(state.ipv6)"
        } else if state.connectionPhase == "connected" {
            ipv6Line.title = "蜂窝 IPv6：运营商未下发"
        } else {
            ipv6Line.title = "蜂窝 IPv6：—"
        }

        if !state.lastError.isEmpty {
            statusLine.title += " ⚠︎"
        }

        connectItem.isEnabled = !state.running
        disconnectItem.isEnabled = state.running
    }

    private func apnText(_ state: LTEState) -> String {
        if !state.activeAPN.isEmpty {
            return "APN：自动 • \(state.activeAPN)"
        }

        if state.connectionPhase == "connecting" {
            if !state.preferredAPN.isEmpty {
                return "APN：自动 • 正在尝试 \(state.preferredAPN)"
            }

            return "APN：自动 • 发现中"
        }

        if !state.preferredAPN.isEmpty {
            return "APN：自动 • \(state.preferredAPN)"
        }

        return "APN：自动 • 就绪"
    }

    private func signalText(_ state: LTEState) -> String {
        guard state.signalKnown else {
            return "信号：不可用"
        }

        let filled = String(repeating: "▮", count: max(0, min(4, state.signalBars)))
        let empty = String(repeating: "▯", count: max(0, 4 - state.signalBars))

        if let dbm = state.signalDBm {
            return "信号：\(filled)\(empty) • \(dbm) dBm"
        }

        return "信号：\(filled)\(empty)"
    }

    private func sendCommand(_ command: String) {
        let fm = FileManager.default

        guard fm.fileExists(atPath: commandsDir) else {
            showAlert(
                title: "后台服务不可用",
                message:
                    "缺少命令目录：\n\(commandsDir)\n\n请确认已执行 sudo ./install-gui.sh"
            )
            return
        }

        let name =
            String(format: "%.0f", Date().timeIntervalSince1970 * 1000)
            + "-"
            + UUID().uuidString
            + ".command"

        let path = commandsDir + "/" + name

        do {
            try (command + "\n").write(
                toFile: path,
                atomically: true,
                encoding: .utf8
            )
        } catch {
            showAlert(
                title: "无法发送命令",
                message:
                    "\(error.localizedDescription)\n\n请检查 EM7430 蜂窝后台服务是否正在运行。"
            )
        }
    }

    @objc private func toggleAuto() {
        let enabled =
            !(currentState?.autoEnabled ?? false)

        sendCommand(
            enabled ? "AUTO_ON" : "AUTO_OFF"
        )
    }

    /* 补丁 #13：热备开关 */
    @objc private func toggleStandby() {
        let enabled = !(currentState?.standbyEnabled ?? false)

        sendCommand(
            enabled ? "STANDBY_ON" : "STANDBY_OFF"
        )
    }

    @objc private func connectLTE() {
        sendCommand("CONNECT")
    }

    @objc private func disconnectLTE() {
        sendCommand("DISCONNECT")
    }

    @objc private func refreshOperator() {
        sendCommand("REFRESH_OPERATOR")
    }

    @objc private func openEngineLog() {
        NSWorkspace.shared.open(
            URL(fileURLWithPath: engineLogPath)
        )
    }

    @objc private func openHelperLog() {
        NSWorkspace.shared.open(
            URL(fileURLWithPath: helperLogPath)
        )
    }

    @objc private func openSupportFolder() {
        NSWorkspace.shared.open(
            URL(fileURLWithPath: supportDir)
        )
    }

    /*
     * ===== EM7430 适配新增 =====
     * 打开「系统设置 › 通用 › 登录项与扩展」。
     * 该面板的「允许在后台运行」列表里有本方案后台项的系统级开关。
     */
    @objc private func openLoginItemsSettings() {
        /* macOS 13+ 的登录项面板 */
        let candidates = [
            "x-apple.systempreferences:com.apple.LoginItems-Settings.extension",
            "x-apple.systempreferences:com.apple.preference.users?LoginItems"
        ]

        for s in candidates {
            if let url = URL(string: s) {
                if NSWorkspace.shared.open(url) {
                    return
                }
            }
        }

        /* 兜底：打开系统设置主窗口，由用户手动进入 */
        if let url = URL(string: "x-apple.systempreferences:") {
            NSWorkspace.shared.open(url)
        }
    }

    /*
     * ===== EM7430 适配新增 =====
     * 读取后台服务 plist 里的 CELLULAR_ROUTE_MODE，
     * 让用户一眼看出当前蜂窝是否会接管默认路由。
     * 直接读文件即可，无需提权。
     */
    private func routeModeText() -> String {
        let plistPath = "/Library/LaunchDaemons/local.em7430.cellular.helper.plist"

        guard let dict = NSDictionary(contentsOfFile: plistPath),
              let env = dict["EnvironmentVariables"] as? [String: Any],
              let mode = env["CELLULAR_ROUTE_MODE"] as? String
        else {
            return "路由：未知（未安装或未设置）"
        }

        switch mode {
        case "keep":
            return "路由：不接管（不影响 Wi-Fi）"
        case "override":
            return "路由：蜂窝为主链路（已接管默认路由）"
        case "none":
            return "路由：不配置"
        default:
            if mode.hasPrefix("net:") {
                return "路由：仅 \(String(mode.dropFirst(4))) 走蜂窝"
            }
            return "路由：\(mode)"
        }
    }

    @objc private func quitApp() {
        NSApp.terminate(nil)
    }

    private func showAlert(
        title: String,
        message: String
    ) {
        NSApp.activate(ignoringOtherApps: true)

        let alert = NSAlert()
        alert.messageText = title
        alert.informativeText = message
        alert.alertStyle = .warning
        alert.addButton(withTitle: "好")
        alert.runModal()
    }
}

/*
     * ===== 短信独立小窗口（读本地库 + 回复/发送/删除/导出） =====
     */

final class SMSWindowController: NSWindowController, NSTableViewDataSource, NSTableViewDelegate {
    private var messages: [StoredSMS] = []
    private let tableView = NSTableView()
    private let detailTextView = NSTextView()
    private let replyField = NSTextField()
    private let sendButton = NSButton()
    private let deleteButton = NSButton()
    private let exportButton = NSButton()
    private let statusLabel = NSTextField(labelWithString: "正在读取本地短信库…")

    var onDeleteOrSend: (() -> Void)?

    /* 由 AppDelegate 注入：读/写本地短信库 */
    var storeProvider: (() -> [StoredSMS])?
    var storeWriter: (([StoredSMS]) -> Void)?

    private let smsToolCandidates = [
        "/Library/PrivilegedHelperTools/local.em7430.em74xx_sms",
        "/Applications/EM7430Cellular.app/Contents/Resources/em74xx_sms"
    ]

    private var currentID: String = ""

    init() {
        let window = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 780, height: 560),
            styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered,
            defer: false
        )
        window.title = "EM7430 短信"
        window.center()

        super.init(window: window)

        buildUI()
        reload()
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    private func smsToolPath() -> String? {
        for p in smsToolCandidates {
            if FileManager.default.isExecutableFile(atPath: p) {
                return p
            }
        }
        return nil
    }

    private func buildUI() {
        guard let window = self.window else { return }
        let content = NSView(frame: window.contentLayoutRect)

        /* 左侧：短信列表 */
        let scroll = NSScrollView(frame: NSRect(x: 0, y: 0, width: 340, height: 520))
        scroll.hasVerticalScroller = true
        scroll.autoresizingMask = [.height, .maxXMargin]

        let col = NSTableColumn(identifier: NSUserInterfaceItemIdentifier("cell"))
        col.width = 315
        tableView.addTableColumn(col)
        tableView.headerView = nil
        tableView.delegate = self
        tableView.dataSource = self
        tableView.rowHeight = 52
        scroll.documentView = tableView
        content.addSubview(scroll)

        /* 右侧：详情 + 回复 */
        let detailScroll = NSScrollView(frame: NSRect(x: 348, y: 180, width: 424, height: 340))
        detailScroll.hasVerticalScroller = true
        detailScroll.autoresizingMask = [.width, .height]
        detailScroll.borderType = .bezelBorder
        detailTextView.isEditable = false
        detailTextView.font = NSFont.systemFont(ofSize: 13)
        detailTextView.autoresizingMask = [.width]
        detailTextView.textContainerInset = NSSize(width: 8, height: 8)
        detailScroll.documentView = detailTextView
        content.addSubview(detailScroll)

        /* 发件人/时间标签 */
        statusLabel.frame = NSRect(x: 348, y: 528, width: 424, height: 18)
        statusLabel.font = NSFont.systemFont(ofSize: 11)
        statusLabel.textColor = .secondaryLabelColor
        statusLabel.lineBreakMode = .byTruncatingTail
        content.addSubview(statusLabel)

        /* 回复输入框 */
        replyField.frame = NSRect(x: 348, y: 132, width: 424, height: 22)
        replyField.placeholderString = "回复内容…"
        replyField.font = NSFont.systemFont(ofSize: 13)
        replyField.autoresizingMask = [.width]
        content.addSubview(replyField)

        /* 回复发送按钮 */
        sendButton.frame = NSRect(x: 348, y: 96, width: 120, height: 26)
        sendButton.title = "回复发送"
        sendButton.bezelStyle = .rounded
        sendButton.target = self
        sendButton.action = #selector(sendReply)
        sendButton.autoresizingMask = [.minXMargin]
        content.addSubview(sendButton)

        /* 删除本条按钮 */
        deleteButton.frame = NSRect(x: 480, y: 96, width: 120, height: 26)
        deleteButton.title = "删除本条"
        deleteButton.bezelStyle = .rounded
        deleteButton.target = self
        deleteButton.action = #selector(deleteCurrent)
        content.addSubview(deleteButton)

        /* 导出按钮 */
        exportButton.frame = NSRect(x: 612, y: 96, width: 120, height: 26)
        exportButton.title = "导出全部…"
        exportButton.bezelStyle = .rounded
        exportButton.target = self
        exportButton.action = #selector(exportAll)
        content.addSubview(exportButton)

        /* 写新短信按钮 */
        let newButton = NSButton(
            frame: NSRect(x: 348, y: 40, width: 200, height: 26)
        )
        newButton.title = "写新短信…"
        newButton.bezelStyle = .rounded
        newButton.target = self
        newButton.action = #selector(composeNew)
        content.addSubview(newButton)

        /* 刷新按钮 */
        let refreshButton = NSButton(
            frame: NSRect(x: 560, y: 40, width: 100, height: 26)
        )
        refreshButton.title = "刷新"
        refreshButton.bezelStyle = .rounded
        refreshButton.target = self
        refreshButton.action = #selector(reload)
        content.addSubview(refreshButton)

        window.contentView = content
    }

    /* 从本地库重新加载列表（本地库已按"最新在前"存储） */
    @objc func reload() {
        let list = storeProvider?() ?? []
        messages = list
        tableView.reloadData()
        statusLabel.stringValue = list.isEmpty
            ? "本地短信库为空（收到新短信会自动入库）"
            : "共 \(list.count) 条短信（本地库）"
    }

    private func runTool(_ tool: String, _ args: [String]) -> (Int32, String) {
        let process = Process()
        let pipe = Pipe()
        process.executableURL = URL(fileURLWithPath: tool)
        process.arguments = args
        process.standardOutput = pipe
        process.standardError = pipe
        process.standardInput = FileHandle.nullDevice
        do { try process.run() } catch { return (-1, error.localizedDescription) }

        /* 发送命令需要向 stdin 写 PDU + Ctrl-Z，这里由工具内部处理，
           所以统一用 nullDevice 即可 */
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        return (process.terminationStatus, String(data: data, encoding: .utf8) ?? "")
    }

    /* ---- NSTableViewDataSource ---- */
    func numberOfRows(in tableView: NSTableView) -> Int {
        return messages.count
    }

    func tableView(_ tableView: NSTableView, viewFor tableColumn: NSTableColumn?, row: Int) -> NSView? {
        let msg = messages[row]
        let identifier = NSUserInterfaceItemIdentifier("cell")

        let cell: NSTableCellView
        if let reused = tableView.makeView(withIdentifier: identifier, owner: nil) as? NSTableCellView {
            cell = reused
        } else {
            cell = NSTableCellView()
            cell.identifier = identifier

            let senderLabel = NSTextField(labelWithString: "")
            senderLabel.frame = NSRect(x: 6, y: 28, width: 300, height: 16)
            senderLabel.font = NSFont.boldSystemFont(ofSize: 12)
            senderLabel.lineBreakMode = .byTruncatingTail
            senderLabel.tag = 1
            cell.addSubview(senderLabel)

            let previewLabel = NSTextField(labelWithString: "")
            previewLabel.frame = NSRect(x: 6, y: 8, width: 300, height: 16)
            previewLabel.font = NSFont.systemFont(ofSize: 11)
            previewLabel.textColor = .secondaryLabelColor
            previewLabel.lineBreakMode = .byTruncatingTail
            previewLabel.tag = 2
            cell.addSubview(previewLabel)

            let timeLabel = NSTextField(labelWithString: "")
            timeLabel.frame = NSRect(x: 240, y: 28, width: 90, height: 14)
            timeLabel.font = NSFont.systemFont(ofSize: 10)
            timeLabel.textColor = .tertiaryLabelColor
            timeLabel.alignment = .right
            timeLabel.tag = 3
            cell.addSubview(timeLabel)
        }

        let senderLabel = cell.viewWithTag(1) as? NSTextField
        let previewLabel = cell.viewWithTag(2) as? NSTextField
        let timeLabel = cell.viewWithTag(3) as? NSTextField

        senderLabel?.stringValue = msg.sender.isEmpty ? "未知号码" : msg.sender
        previewLabel?.stringValue = msg.text.replacingOccurrences(of: "\n", with: " ")
        timeLabel?.stringValue = msg.timestamp

        return cell
    }

    func tableViewSelectionDidChange(_ notification: Notification) {
        let row = tableView.selectedRow
        guard row >= 0, row < messages.count else { return }
        let msg = messages[row]
        currentID = msg.id
        detailTextView.string = msg.text
        statusLabel.stringValue = "\(msg.sender) · \(msg.timestamp)"
        replyField.placeholderString = "回复 \(msg.sender)…"
    }

    @objc private func sendReply() {
        guard let msg = messages.first(where: { $0.id == currentID }) else {
            NSSound.beep()
            return
        }
        let text = replyField.stringValue.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !text.isEmpty else {
            NSSound.beep()
            return
        }
        sendSMS(to: msg.sender, text: text)
    }

    @objc private func composeNew() {
        let alert = NSAlert()
        alert.messageText = "写新短信"
        alert.informativeText = "请输入收件人号码："
        alert.addButton(withTitle: "下一步")
        alert.addButton(withTitle: "取消")

        let numberField = NSTextField(frame: NSRect(x: 0, y: 0, width: 240, height: 24))
        numberField.placeholderString = "例如 10010 或 +86100..."
        alert.accessoryView = numberField

        guard alert.runModal() == .alertFirstButtonReturn else { return }
        let number = numberField.stringValue.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !number.isEmpty else { return }

        let textAlert = NSAlert()
        textAlert.messageText = "写新短信"
        textAlert.informativeText = "短信内容："
        textAlert.addButton(withTitle: "发送")
        textAlert.addButton(withTitle: "取消")

        let textView = NSTextView(frame: NSRect(x: 0, y: 0, width: 240, height: 80))
        textAlert.accessoryView = textView

        guard textAlert.runModal() == .alertFirstButtonReturn else { return }
        let body = textView.string.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !body.isEmpty else { return }

        sendSMS(to: number, text: body)
    }

    private func sendSMS(to number: String, text: String) {
        guard let tool = smsToolPath() else {
            statusLabel.stringValue = "未找到短信工具"
            return
        }

        statusLabel.stringValue = "正在发送…"

        DispatchQueue.global(qos: .utility).async { [weak self] in
            guard let self = self else { return }
            /* 发送可能较慢（PDU 提交 + 网络确认），放宽一点 */
            let (status, output) = self.runTool(tool, ["send", number, text])

            DispatchQueue.main.async {
                if status == 0 {
                    self.statusLabel.stringValue = "已发送至 \(number)"
                    self.replyField.stringValue = ""
                    self.onDeleteOrSend?()
                } else {
                    self.statusLabel.stringValue = "发送失败"
                    self.showError(output)
                }
            }
        }
    }

    /* 删除本地库中的选中条目（卡上已清空，无需再动 SIM） */
    @objc private func deleteCurrent() {
        let row = tableView.selectedRow
        guard row >= 0, row < messages.count else {
            NSSound.beep()
            return
        }
        let msg = messages[row]

        var list = storeProvider?() ?? []
        list.removeAll { $0.id == msg.id }
        storeWriter?(list)
        currentID = ""
        detailTextView.string = ""
        reload()
        onDeleteOrSend?()
    }

    /* 导出本地短信库为 txt 文件（NSSavePanel 选择保存位置） */
    @objc private func exportAll() {
        let list = storeProvider?() ?? []
        guard !list.isEmpty else {
            NSSound.beep()
            statusLabel.stringValue = "本地短信库为空，无可导出内容"
            return
        }

        let panel = NSSavePanel()
        panel.title = "导出短信"
        panel.nameFieldStringValue = "EM7430短信_\(exportTimestamp()).txt"
        if #available(macOS 11.0, *) {
            panel.allowedContentTypes = [.plainText]
        }
        panel.canCreateDirectories = true

        panel.begin { [weak self] response in
            guard response == .OK, let url = panel.url, let self = self else { return }

            var lines: [String] = []
            for m in list {
                lines.append("发件人: \(m.sender.isEmpty ? "未知号码" : m.sender)")
                lines.append("时间: \(m.timestamp)")
                lines.append(m.text)
                lines.append(String(repeating: "-", count: 40))
            }

            let content = lines.joined(separator: "\n")

            do {
                try content.write(to: url, atomically: true, encoding: .utf8)
                DispatchQueue.main.async {
                    self.statusLabel.stringValue = "已导出 \(list.count) 条短信到 \(url.lastPathComponent)"
                }
            } catch {
                DispatchQueue.main.async {
                    self.statusLabel.stringValue = "导出失败: \(error.localizedDescription)"
                }
            }
        }
    }

    private func exportTimestamp() -> String {
        let f = DateFormatter()
        f.dateFormat = "yyyyMMdd_HHmmss"
        return f.string(from: Date())
    }

    private func showError(_ text: String) {
        let alert = NSAlert()
        alert.messageText = "短信操作失败"
        alert.informativeText = text
        alert.addButton(withTitle: "好")
        alert.runModal()
    }
}

let app = NSApplication.shared
let delegate = EM7430AppDelegate()

app.delegate = delegate
app.run()
