
import Foundation
import Network
import Darwin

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
    /* 补丁 #13：热备开关与当前是否已接管（供 App 显示） */
    let standbyEnabled: Bool
    let standbyActive: Bool
    let wifi: Bool
    let ethernet: Bool
    let monitorsReady: Bool
    let primary: String
    let ipv6LTE: Bool
    let lastAction: String
    let lastError: String
    let timestamp: Double
}

final class LinkState: @unchecked Sendable {
    private let lock = NSLock()

    private var wifiValue = false
    private var ethernetValue = false
    private var wifiReadyValue = false
    private var ethernetReadyValue = false

    func setWiFi(_ value: Bool) {
        lock.lock()
        wifiValue = value
        wifiReadyValue = true
        lock.unlock()
    }

    func setEthernet(_ value: Bool) {
        lock.lock()
        ethernetValue = value
        ethernetReadyValue = true
        lock.unlock()
    }

    func snapshot() -> (wifi: Bool, ethernet: Bool, ready: Bool) {
        lock.lock()
        let result = (
            wifiValue,
            ethernetValue,
            wifiReadyValue && ethernetReadyValue
        )
        lock.unlock()
        return result
    }
}

final class EM7430CellularHelper {
    private let version = "em7430-u9311-1.0"

    private let supportDir = "/Library/Application Support/EM7430Cellular"
    private let commandsDir = "/Library/Application Support/EM7430Cellular/Commands"
    private let statePath = "/Library/Application Support/EM7430Cellular/state.json"
    private let configPath = "/Library/Application Support/EM7430Cellular/config"
    /* 补丁 #13：热备控制文件（与引擎 STANDBY_CONTROL_PATH 一致） */
    private let standbyControlPath =
        "/Library/Application Support/EM7430Cellular/standby.control"
    private var standbyActive = false
    private let apnCachePath = "/Library/Application Support/EM7430Cellular/apn-cache.tsv"
    private let helperLogPath = "/Library/Application Support/EM7430Cellular/helper.log"
    private let engineLogPath = "/Library/Application Support/EM7430Cellular/engine.log"

    private let enginePath = "/Library/PrivilegedHelperTools/local.em7430.mbim_lte"
    private let statusPath = "/Library/PrivilegedHelperTools/local.em7430.em74xx_status"

    private let links = LinkState()
    private let wifiMonitor = NWPathMonitor(requiredInterfaceType: .wifi)
    private let ethernetMonitor = NWPathMonitor(requiredInterfaceType: .wiredEthernet)

    private var autoEnabled = true
    private var provider = "Cellular"
    private var signalBars = 0
    private var signalDBm: Int? = nil
    private var signalKnown = false
    private var activeAPN = ""
    private var preferredAPN = ""
    /* 补丁 #7：从引擎日志学到的 utun 名，随每次启停重置 */
    private var knownUtun = ""
    /* 补丁 #8：会话来源（manual / fallback），持久化以便 Helper 重启后仍准确 */
    private var engineOrigin = ""
    private var lastActiveAPNQuery = Date.distantPast
    private var engineStartedAt: Date? = nil
    private var lastLoggedConnectionPhase = "disconnected"
    private var signalFailures = 0
    private var lastSignalQuery = Date.distantPast
    private var operatorFailures = 0
    private var lastOperatorQuery = Date.distantPast

    private var primaryLostSince: Date?
    private var primaryRestoredSince: Date?

    private var lastAction = "helper-started"
    private var lastError = ""

    init() {
        ensureFilesystem()
        autoEnabled = loadAutoSetting()
        engineOrigin = loadEngineOrigin()
        startNetworkMonitoring()

        /*
         * Nu atingem Wi-Fi/Ethernet in niciun fel.
         * Helper-ul doar OBSERVA cele doua tipuri de cale.
         */
        log("Helper \(version) started. Auto=\(autoEnabled ? 1 : 0)")
    }

    private func ensureFilesystem() {
        try? FileManager.default.createDirectory(
            atPath: supportDir,
            withIntermediateDirectories: true
        )

        try? FileManager.default.createDirectory(
            atPath: commandsDir,
            withIntermediateDirectories: true
        )

        for path in [
            statePath,
            configPath,
            apnCachePath,
            helperLogPath,
            engineLogPath
        ] {
            if !FileManager.default.fileExists(atPath: path) {
                FileManager.default.createFile(atPath: path, contents: nil)
            }
        }
    }

    private func log(_ message: String) {
        let formatter = ISO8601DateFormatter()
        let line = "\(formatter.string(from: Date())) \(message)\n"

        if !FileManager.default.fileExists(atPath: helperLogPath) {
            FileManager.default.createFile(atPath: helperLogPath, contents: nil)
        }

        guard let handle = FileHandle(forWritingAtPath: helperLogPath) else {
            return
        }

        handle.seekToEndOfFile()

        if let data = line.data(using: .utf8) {
            handle.write(data)
        }

        try? handle.close()
    }

    private func providerCacheKey(_ raw: String) -> String {
        normalizeProvider(raw).uppercased()
    }

    private func loadCachedAPN(for providerName: String) -> String {
        let key = providerCacheKey(providerName)

        guard !key.isEmpty && key != "CELLULAR" else {
            return ""
        }

        guard let text = try? String(
            contentsOfFile: apnCachePath,
            encoding: .utf8
        ) else {
            return ""
        }

        for raw in text.split(separator: "\n") {
            let fields = raw.split(
                separator: "\t",
                maxSplits: 1,
                omittingEmptySubsequences: false
            )

            guard fields.count == 2 else {
                continue
            }

            if String(fields[0]).uppercased() == key {
                return String(fields[1])
                    .trimmingCharacters(
                        in: .whitespacesAndNewlines
                    )
            }
        }

        return ""
    }

    private func saveCachedAPN(
        provider providerName: String,
        apn: String
    ) {
        let key = providerCacheKey(providerName)
        let cleanAPN = apn
            .trimmingCharacters(in: .whitespacesAndNewlines)

        guard
            !key.isEmpty,
            key != "CELLULAR",
            !cleanAPN.isEmpty
        else {
            return
        }

        var entries: [(String, String)] = []

        if let text = try? String(
            contentsOfFile: apnCachePath,
            encoding: .utf8
        ) {
            for raw in text.split(separator: "\n") {
                let fields = raw.split(
                    separator: "\t",
                    maxSplits: 1,
                    omittingEmptySubsequences: false
                )

                if fields.count == 2 {
                    let oldKey = String(fields[0])
                    let oldAPN = String(fields[1])

                    if oldKey.uppercased() != key {
                        entries.append((oldKey, oldAPN))
                    }
                }
            }
        }

        entries.append((key, cleanAPN.lowercased()))

        let output = entries
            .map { "\($0.0)\t\($0.1)" }
            .joined(separator: "\n") + "\n"

        do {
            try output.write(
                toFile: apnCachePath,
                atomically: true,
                encoding: .utf8
            )

            _ = chmod(apnCachePath, 0o644)

            preferredAPN = cleanAPN.lowercased()

            log(
                "APN cache: \(key) -> \(preferredAPN)"
            )
        } catch {
            log(
                "Cannot save APN cache: \(error.localizedDescription)"
            )
        }
    }

    /*
     * 补丁 #10（U9311 适配，性能修复）：
     *
     * 引擎的 APN 策略是：先用缓存的 APN -> 缓存为空则试
     * "network default (NULL APN)" -> 失败再回退 "broadband"。
     *
     * 本机 SIM（联通）实测：NULL APN 会被网络拒绝，而拒绝耗时
     * 长达 31 秒，之后才 fallback 到 broadband 成功。engine.log：
     *   [TIMING +3801ms]  CONNECT strategy begin
     *   *** APN DISCOVERY: NETWORK DEFAULT FAILED ***
     *   *** APN FALLBACK: BROADBAND OK ***
     *   [TIMING +35160ms] bearer activated   <- 首次连接耗时 35 秒
     *
     * AT+CGDCONT? 也证实 SIM 配置的就是 broadband：
     *   +CGDCONT: 1,"IP","broadband","0.0.0.0",0,0,0,0
     *
     * 因此在缓存为空时，用内置的"运营商 -> APN"表预填，
     * 让首次连接直接命中 broadband，省去 31 秒空等。
     * 缓存（由真实 bearer 学到）优先级仍然更高。
     */
    private func builtinAPN(for providerName: String) -> String {
        let key = normalizeProvider(providerName).lowercased()

        /*
         * 中国联通：国内标准 APN 是 3gnet，但本机 EM7430 是富士通/
         * DOCOMO PRI 固件，实测 broadband 才能建链并拿到真实 IP
         * （10.215.82.109）。AT+CGDCONT? 亦显示 SIM 配置为 broadband。
         * 以实测为准，不用通用的 3gnet（猜错要白等 30+ 秒回退）。
         */
        if key.contains("unicom") || key.contains("46001") ||
           key.contains("46006") || key.contains("46009") ||
           key.contains("china unicom") {
            return "broadband"
        }

        /* 中国移动 */
        if key.contains("mobile") || key.contains("46000") ||
           key.contains("46002") || key.contains("46007") ||
           key.contains("46008") {
            return "cmnet"
        }

        /* 中国电信 */
        if key.contains("telecom") || key.contains("46003") ||
           key.contains("46005") || key.contains("46011") {
            return "ctlte"
        }

        /* 上游已验证的通用回退值 */
        return "broadband"
    }

    private func refreshPreferredAPN() {
        let cached = loadCachedAPN(for: provider)

        if !cached.isEmpty {
            preferredAPN = cached
            return
        }

        /* 缓存为空 -> 用内置表预填，避免引擎白等 NULL APN 超时 */
        preferredAPN = builtinAPN(for: provider)
    }

    /*
     * 补丁 #8：config 由单行 AUTO=x 扩展为 KEY=VALUE 多行，
     * 以便持久化会话来源（ORIGIN）。读写都保留未知的其它键，
     * 兼容旧文件（旧文件只有 AUTO 一行）。
     */
    private func readConfig() -> [String: String] {
        var dict: [String: String] = [:]

        guard let text = try? String(contentsOfFile: configPath, encoding: .utf8) else {
            return dict
        }

        for raw in text.split(separator: "\n") {
            let line = raw.trimmingCharacters(in: .whitespaces)

            guard let eq = line.firstIndex(of: "=") else {
                continue
            }

            let key = String(line[..<eq])
            let value = String(line[line.index(after: eq)...])

            guard !key.isEmpty else { continue }
            dict[key] = value
        }

        return dict
    }

    private func writeConfig(_ updates: [String: String]) {
        var current = readConfig()

        for (key, value) in updates {
            current[key] = value
        }

        /* 固定键顺序，避免每次写入抖动 */
        let preferredOrder = ["AUTO", "ORIGIN", "STANDBY"]
        var lines: [String] = []

        for key in preferredOrder {
            if let value = current[key] {
                lines.append("\(key)=\(value)")
                current.removeValue(forKey: key)
            }
        }

        for key in current.keys.sorted() {
            lines.append("\(key)=\(current[key]!)")
        }

        let text = lines.joined(separator: "\n") + "\n"

        do {
            try text.write(
                toFile: configPath,
                atomically: true,
                encoding: .utf8
            )
            _ = chmod(configPath, 0o644)
        } catch {
            log("Cannot save config: \(error.localizedDescription)")
        }
    }

    private func loadAutoSetting() -> Bool {
        let config = readConfig()

        guard !config.isEmpty else {
            saveAutoSetting(true)
            return true
        }

        return config["AUTO"] == "1"
    }

    private func loadEngineOrigin() -> String {
        return readConfig()["ORIGIN"] ?? ""
    }

    private func saveEngineOrigin(_ origin: String) {
        writeConfig(["ORIGIN": origin])
    }

    private func saveAutoSetting(_ enabled: Bool) {
        writeConfig(["AUTO": enabled ? "1" : "0"])
    }

    /*
     * ===== 补丁 #13（U9311 适配）：standby 热备模式 =====
     *
     * 用户需求："蜂窝网络一直连着，但不影响 Wi-Fi；Wi-Fi 断了
     * 无缝切换，而不是断了再去建链（冷启动有 3~35 秒真空期）"。
     *
     * 分工：
     *   引擎以 CELLULAR_ROUTE_MODE=standby 启动 —— 链路常驻、
     *     建链时不加路由不发 DNS，之后按控制文件在 250ms 内
     *     接管/让出（mbim_lte.c 补丁 #13）。
     *   Helper（本文件，root）用已有的 NWPathMonitor 事件源：
     *     Wi-Fi 与以太网都不可用 -> 写 1（接管）
     *     任一可用               -> 写 0（让出）
     *   并复用 primaryLostSince/primaryRestoredSince 的 1s/3s
     *   去抖窗口，避免 Wi-Fi 瞬断导致路由抖动。
     */
    private func standbyModeEnabled() -> Bool {
        return readConfig()["STANDBY"] == "1"
    }

    private func writeStandbyControl(_ takeover: Bool) {
        /*
         * 幂等 + 自愈：以【文件实际内容】为准判断是否需要写，
         * 而不是只信内存缓存——Helper 重启后 standbyActive 归零，
         * 若此时文件残留 "1"，仅靠缓存比较会漏写、引擎持续接管。
         */
        let current =
            (try? String(contentsOfFile: standbyControlPath, encoding: .utf8))?
                .hasPrefix("1") ?? false

        standbyActive = current

        guard takeover != current else { return }

        standbyActive = takeover
        let text = takeover ? "1\n" : "0\n"

        do {
            try text.write(toFile: standbyControlPath, atomically: true, encoding: .utf8)
            _ = chmod(standbyControlPath, 0o644)
            log("Standby control -> \(takeover ? "TAKEOVER" : "RELEASE")")
        } catch {
            log("Cannot write standby.control: \(error.localizedDescription)")
        }
    }

    private func startNetworkMonitoring() {
        wifiMonitor.pathUpdateHandler = { [links] path in
            links.setWiFi(path.status == .satisfied)
        }

        ethernetMonitor.pathUpdateHandler = { [links] path in
            links.setEthernet(path.status == .satisfied)
        }

        wifiMonitor.start(
            queue: DispatchQueue(label: "local.em7430.wifi")
        )

        ethernetMonitor.start(
            queue: DispatchQueue(label: "local.em7430.ethernet")
        )
    }

    /*
     * 补丁 #9（U9311 适配，关键修复）：给子进程加超时。
     *
     * 上游 runCapture 用 waitUntilExit() 无超时等待。Helper 主循环每
     * 0.5 秒调一次，其中会 spawn 状态工具去 claim USB AT 口；一旦该口
     * 被占用或 USB 暂时无响应，waitUntilExit 就会【永久阻塞主循环】：
     *   - state.json 不再更新
     *   - 菜单栏 App 检测到 state 超过 5 秒未刷新
     *     -> 显示"后台服务无响应"
     *   - Commands 目录也不再被轮询 -> 点"连接蜂窝"毫无反应
     *
     * 改为在后台队列等待，超时则 SIGTERM/SIGKILL 收尾并返回 -2，
     * 保证主循环任何情况下都能继续写 state.json、继续处理命令。
     */
    private func runCapture(
        _ executable: String,
        _ arguments: [String] = [],
        timeout: TimeInterval = 8.0
    ) -> (Int32, String) {
        let process = Process()
        let pipe = Pipe()

        process.executableURL = URL(fileURLWithPath: executable)
        process.arguments = arguments
        process.standardOutput = pipe
        process.standardError = pipe
        process.standardInput = FileHandle.nullDevice

        do {
            try process.run()
        } catch {
            return (-1, error.localizedDescription)
        }

        /*
         * Drenam output-ul inainte de wait, aceeasi corectie validata
         * in aplicatia v1.5. Nu vrem pipe deadlock.
         */
        let outputBox = NSMutableData()
        let readerDone = DispatchSemaphore(value: 0)

        DispatchQueue.global(qos: .utility).async {
            let data = pipe.fileHandleForReading.readDataToEndOfFile()
            outputBox.append(data)
            readerDone.signal()
        }

        /*
         * 用后台队列跑 waitUntilExit，而不是 terminationHandler：
         * waitUntilExit() 在进程已退出时也会立即返回，不存在
         * "handler 设置晚于进程退出 -> 信号量永不触发"的死锁风险。
         */
        let exitSemaphore = DispatchSemaphore(value: 0)

        DispatchQueue.global(qos: .utility).async {
            process.waitUntilExit()
            exitSemaphore.signal()
        }

        let finished = exitSemaphore.wait(timeout: .now() + timeout)

        if finished == .timedOut {
            /* 超时：强制回收，绝不让主循环卡死 */
            if process.isRunning {
                _ = Darwin.kill(process.processIdentifier, SIGTERM)

                let killed = exitSemaphore.wait(timeout: .now() + 1.5)

                if killed == .timedOut && process.isRunning {
                    _ = Darwin.kill(process.processIdentifier, SIGKILL)
                    _ = exitSemaphore.wait(timeout: .now() + 1.0)
                }
            }

            /*
             * 补丁 #14（fd 泄漏修复，关键）：
             *
             * 卡死的子进程（如 drain() 空转的 em74xx_status）一直占着
             * pipe 写端，读线程会永久阻塞在 readDataToEndOfFile ——
             * 闭包强引用 pipe，fd 永远不释放。主循环每 0.5 秒 spawn
             * 一次状态工具，实测累积到 2555 个 PIPE fd，最终
             * process.run() 无处申请新 fd，抛 EBADF（"Bad file
             * descriptor"），引擎彻底无法启动。
             *
             * 修复：超时路径上先关写端（解除读线程阻塞的唯一可靠
             * 手段），再限时等读线程收尾，最后无论如何都关闭两端。
             * Swift 的 FileHandle close 是幂等安全的（重复 close
             * 只会抛可忽略的错误），子进程 exec 时已 dup 走自己的
             * 描述符，这里关闭不影响它。
             */
            try? pipe.fileHandleForWriting.close()
            _ = readerDone.wait(timeout: .now() + 2.0)
            try? pipe.fileHandleForReading.close()

            log(
                "runCapture timeout after \(timeout)s: " +
                "\(executable) \(arguments.joined(separator: " "))"
            )

            return (-2, "")
        }

        /* 进程已退出；给读取线程一点时间收尾 */
        _ = readerDone.wait(timeout: .now() + 1.0)

        let text = String(data: outputBox as Data, encoding: .utf8) ?? ""

        /* 补丁 #14：成功路径同样显式关闭 pipe，不依赖 ARC 时机 */
        try? pipe.fileHandleForReading.close()
        try? pipe.fileHandleForWriting.close()

        return (process.terminationStatus, text)
    }

    private func enginePIDs() -> [Int32] {
        let pattern =
            "^" + NSRegularExpression.escapedPattern(for: enginePath) + "$"

        let result = runCapture("/usr/bin/pgrep", ["-f", pattern])

        if result.0 != 0 && result.0 != 1 {
            return []
        }

        return result.1
            .split(whereSeparator: {
                $0 == "\n" || $0 == " " || $0 == "\t"
            })
            .compactMap { Int32($0) }
    }

    private func isPIDRunning(_ pid: Int32) -> Bool {
        guard pid > 0 else { return false }

        if Darwin.kill(pid, 0) == 0 {
            return true
        }

        return errno == EPERM
    }

    private func normalizeProvider(_ raw: String) -> String {
        let clean = raw
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .replacingOccurrences(
                of: #"\s+"#,
                with: " ",
                options: .regularExpression
            )

        guard !clean.isEmpty else {
            return "Cellular"
        }

        /*
         * Unele firmware-uri Sierra/Dell raporteaza numele operatorului
         * duplicat, de exemplu:
         *   telecom.ro telecom.ro
         *
         * Daca sirul este format din doua jumatati identice separate
         * prin spatiu, pastram o singura aparitie.
         */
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

    private func querySignal(force: Bool = false) {
        if !force && Date().timeIntervalSince(lastSignalQuery) < 2.0 {
            return
        }

        lastSignalQuery = Date()

        guard FileManager.default.isExecutableFile(atPath: statusPath) else {
            signalKnown = false
            signalBars = 0
            signalDBm = nil
            return
        }

        /*
         * AT interface = USB interface 3.
         * Motorul MBIM foloseste alte interfete (12/13), deci aceasta
         * interogare este separata de data plane.
         *
         * Daca modemul refuza temporar claim-ul/comanda, nu atingem
         * sesiunea de date: doar marcam telemetria ca necunoscuta.
         */
        let result = runCapture(statusPath, ["signal"])

        guard result.0 == 0 else {
            signalFailures += 1

            if signalFailures >= 3 {
                signalKnown = false
                signalBars = 0
                signalDBm = nil
            }
            return
        }

        var newBars: Int? = nil
        var newDBm: Int? = nil
        var known = false

        for raw in result.1.split(separator: "\n") {
            let line = String(raw)
                .trimmingCharacters(in: .whitespacesAndNewlines)

            if line.hasPrefix("BARS=") {
                newBars = Int(line.dropFirst("BARS=".count))
            } else if line.hasPrefix("DBM=") {
                let value = String(line.dropFirst("DBM=".count))
                newDBm = Int(value)
            } else if line == "SIGNAL_KNOWN=1" {
                known = true
            }
        }

        if known, let bars = newBars {
            signalKnown = true
            signalBars = max(0, min(4, bars))
            signalDBm = newDBm
            signalFailures = 0
        } else {
            signalFailures += 1

            if signalFailures >= 3 {
                signalKnown = false
                signalBars = 0
                signalDBm = nil
            }
        }
    }

    private func queryActiveAPN(force: Bool = false) {
        let engineRunning = !enginePIDs().isEmpty

        if !engineRunning {
            activeAPN = ""
            return
        }

        /*
         * Nu intrebam contextul activ pana cand ruta 1.1.1.1 este deja
         * pe utun. Asa evitam "checking" in timpul negocierii bearer-ului.
         */
        guard !currentUtun().isEmpty else {
            return
        }

        let interval: TimeInterval =
            activeAPN.isEmpty ? 1.0 : 10.0

        if !force &&
           Date().timeIntervalSince(lastActiveAPNQuery) < interval {
            return
        }

        lastActiveAPNQuery = Date()

        guard FileManager.default.isExecutableFile(atPath: statusPath) else {
            return
        }

        let result = runCapture(statusPath, ["active"])

        guard result.0 == 0 else {
            return
        }

        for raw in result.1.split(separator: "\n") {
            let line = String(raw)
                .trimmingCharacters(in: .whitespacesAndNewlines)

            if line.hasPrefix("ACTIVE_APN=") {
                let value = String(
                    line.dropFirst("ACTIVE_APN=".count)
                )
                .trimmingCharacters(
                    in: .whitespacesAndNewlines
                )

                if !value.isEmpty {
                    activeAPN = value

                    /*
                     * Bearer-ul activ este adevarul final.
                     * Il invatam per operator pentru urmatoarea conectare.
                     */
                    saveCachedAPN(
                        provider: provider,
                        apn: value
                    )
                }

                return
            }
        }
    }

    private func queryOperator(force: Bool = false) {
        /*
         * Interogam AT numai cand engine-ul MBIM NU ruleaza.
         * Astfel nu introducem trafic de diagnostic in timpul sesiunii.
         */
        if !enginePIDs().isEmpty {
            return
        }

        if !force && Date().timeIntervalSince(lastOperatorQuery) < 30 {
            return
        }

        lastOperatorQuery = Date()

        guard FileManager.default.isExecutableFile(atPath: statusPath) else {
            return
        }

        /* "all" 一次跑运营商+信号+APN 多条 AT 命令，放宽超时 */
        let result = runCapture(statusPath, ["all"], timeout: 15.0)

        guard result.0 == 0 else {
            operatorFailures += 1

            if operatorFailures >= 3 {
                provider = "Cellular"
            }
            return
        }

        for raw in result.1.split(separator: "\n") {
            let line = String(raw)

            if line.hasPrefix("OPERATOR=") {
                let value = String(line.dropFirst("OPERATOR=".count))
                    .trimmingCharacters(in: .whitespacesAndNewlines)

                if !value.isEmpty {
                    if value != provider {
                        log("Operator: \(provider) -> \(value)")
                    }

                    provider = normalizeProvider(value)
                    refreshPreferredAPN()
                    operatorFailures = 0
                } else {
                    operatorFailures += 1

                    if operatorFailures >= 3 {
                        provider = "Cellular"
                    }
                }

                return
            }
        }
    }

    /*
     * 补丁 #14：返回 Bool，让调用方知道"启动是否真的成功"。
     *
     * 原来返回 Void，CONNECT 分支在调用前就无条件把 AUTO 写成 0
     * 并持久化；一旦 startEngine 失败（本次就是 fd 耗尽导致的
     * EBADF），AUTO 永久停在 0 —— 用户之后再关 Wi-Fi，
     * 自动回落也不会触发，表现为"完全不自动连接"。
     *
     * true  = 引擎已在运行，或本次成功启动
     * false = 引擎缺失 / 日志打不开 / process.run() 抛错
     */
    @discardableResult
    private func startEngine(reason: String) -> Bool {
        let existing = enginePIDs()

        if !existing.isEmpty {
            lastAction = "already-connected"
            return true
        }

        if provider == "Cellular" {
            queryOperator(force: true)
        } else {
            refreshPreferredAPN()
        }

        guard FileManager.default.isExecutableFile(atPath: enginePath) else {
            lastError = "LTE engine missing"
            lastAction = "connect-failed"
            log(lastError)
            return false
        }

        if !FileManager.default.fileExists(atPath: engineLogPath) {
            FileManager.default.createFile(atPath: engineLogPath, contents: nil)
        }

        guard let logHandle = FileHandle(forWritingAtPath: engineLogPath) else {
            lastError = "Cannot open engine.log"
            lastAction = "connect-failed"
            log(lastError)
            return false
        }

        let separator =
            "\n\n===== START LTE \(ISO8601DateFormatter().string(from: Date())) reason=\(reason) =====\n"

        logHandle.seekToEndOfFile()

        if let data = separator.data(using: .utf8) {
            logHandle.write(data)
        }

        activeAPN = ""
        knownUtun = ""
        lastActiveAPNQuery = Date.distantPast
        refreshPreferredAPN()

        let process = Process()
        process.executableURL = URL(fileURLWithPath: enginePath)

        var environment = ProcessInfo.processInfo.environment

        if !preferredAPN.isEmpty {
            environment["CELLULAR_APN_PREFERRED"] = preferredAPN
        } else {
            environment.removeValue(
                forKey: "CELLULAR_APN_PREFERRED"
            )
        }

        /*
         * 补丁 #13：热备模式下引擎以 standby 路由策略运行。
         * 非热备时【不动】该键——保留 plist EnvironmentVariables 里
         * 安装时选定的模式（keep/override/net:...）。
         */
        if standbyModeEnabled() {
            environment["CELLULAR_ROUTE_MODE"] = "standby"
        }

        process.environment = environment
        process.standardOutput = logHandle
        process.standardError = logHandle
        process.standardInput = FileHandle.nullDevice

        do {
            try process.run()
            let pid = process.processIdentifier

            /*
             * Parentul poate inchide handle-ul; copilul are descriptorul
             * duplicat dupa exec.
             */
            try? logHandle.close()

            engineStartedAt = Date()
            lastLoggedConnectionPhase = "connecting"

            /* 补丁 #8：记录会话来源，供自动回落策略判断能否回收 */
            engineOrigin = reason
            saveEngineOrigin(reason)

            lastError = ""
            lastAction = "connect-\(reason)"
            log(
                "Cellular start PID \(pid), reason=\(reason), preferredAPN=" +
                (preferredAPN.isEmpty ? "(discovery)" : preferredAPN)
            )

            return true
        } catch {
            try? logHandle.close()
            lastError = error.localizedDescription
            lastAction = "connect-failed"
            log("LTE start error: \(lastError)")

            return false
        }
    }

    private func stopEngine(reason: String) {
        var pids = enginePIDs()

        guard !pids.isEmpty else {
            lastAction = "already-disconnected"
            return
        }

        lastAction = "disconnect-\(reason)"
        log("LTE stop requested, PIDs=\(pids), reason=\(reason)")

        /* 补丁 #8：会话即将结束，清除来源与已学到的 utun */
        engineOrigin = ""
        saveEngineOrigin("")
        knownUtun = ""

        /*
         * Semnalul validat in v1.5.
         */
        for pid in pids {
            _ = Darwin.kill(pid, SIGUSR1)
        }

        let cleanDeadline = Date().addingTimeInterval(15)

        while Date() < cleanDeadline {
            pids = enginePIDs()

            if pids.isEmpty {
                lastError = ""
                log("LTE stopped cleanly with SIGUSR1.")
                return
            }

            Thread.sleep(forTimeInterval: 0.25)
        }

        pids = enginePIDs()

        if !pids.isEmpty {
            log("SIGUSR1 timeout; sending SIGTERM to \(pids).")

            for pid in pids {
                _ = Darwin.kill(pid, SIGTERM)
            }

            let termDeadline = Date().addingTimeInterval(2)

            while Date() < termDeadline {
                pids = enginePIDs()

                if pids.isEmpty {
                    lastError = ""
                    log("LTE stopped after SIGTERM.")
                    return
                }

                Thread.sleep(forTimeInterval: 0.20)
            }
        }

        pids = enginePIDs()

        if !pids.isEmpty {
            log("SIGTERM timeout; SIGKILL for \(pids).")

            for pid in pids {
                _ = Darwin.kill(pid, SIGKILL)
            }

            Thread.sleep(forTimeInterval: 0.5)
            lastError = "LTE required forced stop"
        }
    }

    private func processCommands() {
        guard
            let entries = try? FileManager.default.contentsOfDirectory(
                atPath: commandsDir
            )
        else {
            return
        }

        let commands = entries
            .filter { $0.hasSuffix(".command") }
            .sorted()

        for name in commands {
            let path = commandsDir + "/" + name

            guard let content = try? String(
                contentsOfFile: path,
                encoding: .utf8
            ) else {
                try? FileManager.default.removeItem(atPath: path)
                continue
            }

            let command = content
                .trimmingCharacters(in: .whitespacesAndNewlines)
                .uppercased()

            /*
             * Scoatem fisierul INAINTE de executie pentru ca aceeasi
             * comanda sa nu fie reluata dupa un restart.
             */
            try? FileManager.default.removeItem(atPath: path)

            switch command {
            case "AUTO_ON":
                autoEnabled = true
                saveAutoSetting(true)

                primaryLostSince = nil
                primaryRestoredSince = nil

                lastAction = "auto-enabled"
                lastError = ""
                log("Automatic fallback enabled.")

            case "AUTO_OFF":
                autoEnabled = false
                saveAutoSetting(false)

                primaryLostSince = nil
                primaryRestoredSince = nil

                lastAction = "auto-disabled"
                lastError = ""
                log("Automatic fallback disabled.")

            case "CONNECT":
                /*
                 * O actiune manuala inseamna mod manual.
                 * Altfel Auto ar putea opri imediat sesiunea deoarece
                 * vede Wi-Fi/Ethernet activ.
                 *
                 * 补丁 #14：先在内存里切手动（防止本轮主循环的
                 * applyAutomaticPolicy 立即回收手动会话），但
                 * AUTO=0 只在 startEngine 成功后才持久化。
                 * 失败时恢复原值——否则一次失败的点击会把自动
                 * 回落永久关掉（本次事故的直接表象之一）。
                 */
                let autoWasEnabled = autoEnabled
                autoEnabled = false

                /* 补丁 #13：手动直连时退出热备（两种模式互斥） */
                if standbyModeEnabled() {
                    writeConfig(["STANDBY": "0"])
                    writeStandbyControl(false)
                    if engineOrigin == "standby" {
                        stopEngine(reason: "standby-off")
                    }
                    log("Standby disabled by manual CONNECT.")
                }

                primaryLostSince = nil
                primaryRestoredSince = nil

                if startEngine(reason: "manual") {
                    saveAutoSetting(false)
                } else {
                    autoEnabled = autoWasEnabled
                    log(
                        "Manual CONNECT failed; AUTO restored to " +
                        (autoWasEnabled ? "1" : "0")
                    )
                }

            case "DISCONNECT":
                autoEnabled = false
                saveAutoSetting(false)
                /* 补丁 #13：手动断开时退出热备，否则主循环会立刻拉回引擎 */
                if standbyModeEnabled() {
                    writeConfig(["STANDBY": "0"])
                    log("Standby disabled by manual DISCONNECT.")
                }
                writeStandbyControl(false)

                primaryLostSince = nil
                primaryRestoredSince = nil

                stopEngine(reason: "manual")

            case "STANDBY_ON":
                /*
                 * 补丁 #13：开启热备。热备是独立机制（不受 autoEnabled
                 * 守卫），因此这里【不动】autoEnabled——两个开关互不干扰。
                 * 引擎由主循环 applyAutomaticPolicy 的 standby 分支在 0.5s
                 * 内以 reason=standby 拉起。
                 */
                writeConfig(["STANDBY": "1"])

                primaryLostSince = nil
                primaryRestoredSince = nil

                /*
                 * 已在跑的引擎可能带着旧路由策略（keep/override/manual），
                 * 回收后由主循环以 CELLULAR_ROUTE_MODE=standby 重新拉起，
                 * 全程约 10~20 秒；之后 Wi-Fi 切换才是毫秒级。
                 */
                if !enginePIDs().isEmpty {
                    stopEngine(reason: "standby-mode-switch")
                }

                standbyActive = false
                writeStandbyControl(false)  /* 初始让出，由 Wi-Fi 状态决定 */

                lastAction = "standby-enabled"
                lastError = ""
                log("Standby hot-standby enabled.")

            case "STANDBY_OFF":
                writeConfig(["STANDBY": "0"])
                writeStandbyControl(false)

                primaryLostSince = nil
                primaryRestoredSince = nil

                /* standby 会话按 standby 路由策略启动，关掉热备后
                 * 一并回收，避免留下一个"永不接管"的僵尸链路 */
                if engineOrigin == "standby" {
                    stopEngine(reason: "standby-off")
                }

                lastAction = "standby-disabled"
                lastError = ""
                log("Standby disabled.")

            case "REFRESH_OPERATOR":
                queryOperator(force: true)
                lastAction = "operator-refresh"

            default:
                log("Unknown command ignored: \(command)")
            }
        }
    }

    private func applyAutomaticPolicy() {
        let snapshot = links.snapshot()

        /*
         * Nu luam nicio decizie pana cand AMBELE monitoare au dat
         * cel putin un rezultat.
         */
        guard snapshot.ready else {
            return
        }

        let primaryAvailable = snapshot.wifi || snapshot.ethernet
        let running = !enginePIDs().isEmpty

        /*
         * 补丁 #13：standby 热备分支。
         *
         * 与冷启动回落的本质区别：引擎【始终】在跑（链路常驻），
         * Wi-Fi 事件只驱动控制文件翻转，由引擎在 250ms 内加/撤
         * 路由与 DNS。引擎意外退出（崩溃/USB 复位）时自动拉回。
         *
         * 热备是【独立机制】，放在 autoEnabled 守卫之前——用户
         * 关掉「自动回落」开关不应让热备失效（那会让常驻链路
         * 变成永不接管的僵尸）。热备只由「热备」开关本身控制。
         */
        if standbyModeEnabled() {
            if !running {
                primaryLostSince = nil
                primaryRestoredSince = nil
                startEngine(reason: "standby")
            }

            /* 沿用 1s/3s 去抖窗口：瞬断不抖路由，恢复稳定才让出 */
            if primaryAvailable {
                primaryLostSince = nil

                if primaryRestoredSince == nil {
                    primaryRestoredSince = Date()
                }

                if let since = primaryRestoredSince,
                   Date().timeIntervalSince(since) >= 3 {
                    writeStandbyControl(false)
                }
            } else {
                primaryRestoredSince = nil

                if primaryLostSince == nil {
                    primaryLostSince = Date()
                }

                if let since = primaryLostSince,
                   Date().timeIntervalSince(since) >= 1 {
                    writeStandbyControl(true)
                }
            }

            return
        }

        /* 非热备：回落到原有的「自动回落」逻辑，受 autoEnabled 守卫 */
        guard autoEnabled else {
            primaryLostSince = nil
            primaryRestoredSince = nil
            return
        }

        /*
         * 补丁 #8（U9311 适配，关键修复）：
         *
         * 上游假设"引擎在跑"就等于"是自动回落拉起的"，因此只要
         * Wi-Fi 恢复就无条件 stopEngine(reason:"primary-restored")。
         *
         * 但在本方案里，用户可以【手动】点"连接蜂窝"，此时 Wi-Fi
         * 一直在线 —— 上游逻辑会在 3 秒后把手动建立的会话掐掉，
         * 表现为"连上又立刻断开"。
         *
         * 实测 helper.log：
         *   10:10:45 Cellular start PID 84890, reason=manual
         *   10:11:10 Automatic fallback enabled.
         *   10:11:15 LTE stop, reason=primary-restored   <- 被掐断
         *
         * 修复：记录会话来源。只有当会话是由本策略以 fallback
         * 拉起时，Wi-Fi 恢复才回收；手动会话一律不动。
         */
        if primaryAvailable {
            primaryLostSince = nil

            if primaryRestoredSince == nil {
                primaryRestoredSince = Date()
            }

            if running,
               engineOrigin == "fallback",
               let since = primaryRestoredSince,
               Date().timeIntervalSince(since) >= 3 {

                stopEngine(reason: "primary-restored")
                primaryRestoredSince = nil
            }
        } else {
            primaryRestoredSince = nil

            if primaryLostSince == nil {
                primaryLostSince = Date()
            }

            if !running,
               let since = primaryLostSince,
               Date().timeIntervalSince(since) >= 1 {

                startEngine(reason: "fallback")
                primaryLostSince = nil
            }
        }
    }

    /*
     * 补丁 #7（U9311 适配，关键修复）：
     *
     * 上游用 `route -n get 1.1.1.1` 反查蜂窝网卡名。这在
     * override 模式下成立（引擎会加默认路由），但在本方案默认的
     * keep / net: 模式下引擎【不加任何路由】，该命令返回的是
     * Wi-Fi 的 en0/en1 —— 于是 currentUtun() 恒返回空，
     * connectionPhase 永远停在 "connecting"，App 一直显示
     * "未连接"，即使 utun 已经建好并拿到了 IP。
     *
     * 实测证据：
     *   route -n get 1.1.1.1 -> interface: en1   （Wi-Fi）
     *   engine.log           -> UTUN : utun4     （真正的蜂窝口）
     *
     * 改为直接从引擎日志读取 UTUN 行（权威来源），并只扫描
     * 最后一次 "===== START LTE" 分隔符之后的内容，避免读到
     * 上一次会话的残留接口名。
     */
    private func currentUtun() -> String {
        guard !enginePIDs().isEmpty else {
            return ""
        }

        if !knownUtun.isEmpty {
            return knownUtun
        }

        guard let text = try? String(
            contentsOfFile: engineLogPath,
            encoding: .utf8
        ) else {
            return ""
        }

        let marker = "===== START LTE "
        let scope: String

        if let r = text.range(of: marker, options: .backwards) {
            scope = String(text[r.lowerBound...])
        } else {
            scope = text
        }

        /*
         * 引擎输出形如（空格数不固定，故不硬匹配）：
         *   UTUN       : utun4
         * 同时必须排除这些同样含 "UTUN" 的行：
         *   * LTE UTUN BRIDGE ESTE ACTIV *   （无冒号）
         *   UTUN închis.                     （无冒号）
         *   [utun] CELLULAR_UTUN_UNIT=...    （非 UTUN 开头）
         * 规则：行首为 UTUN、含冒号、冒号后以 utun 开头。
         */
        var found = ""

        for raw in scope.split(separator: "\n") {
            let line = String(raw)
                .trimmingCharacters(in: .whitespaces)

            guard line.hasPrefix("UTUN"),
                  let colon = line.firstIndex(of: ":")
            else {
                continue
            }

            let value = line[line.index(after: colon)...]
                .trimmingCharacters(in: .whitespaces)

            if value.hasPrefix("utun") {
                found = value
            }
        }

        knownUtun = found
        return found
    }

    private func currentIPv4(interface: String) -> String {
        guard !interface.isEmpty else {
            return ""
        }

        let result = runCapture(
            "/sbin/ifconfig",
            [interface]
        )

        guard result.0 == 0 else {
            return ""
        }

        for raw in result.1.split(separator: "\n") {
            let line = String(raw)
                .trimmingCharacters(in: .whitespaces)

            if line.hasPrefix("inet ") {
                let fields = line.split(separator: " ")

                if fields.count >= 2 {
                    return String(fields[1])
                }
            }
        }

        return ""
    }

    private func currentIPv6(interface: String) -> String {
        guard !interface.isEmpty else {
            return ""
        }

        let result = runCapture(
            "/sbin/ifconfig",
            [interface]
        )

        guard result.0 == 0 else {
            return ""
        }

        for raw in result.1.split(separator: "\n") {
            let line = String(raw)
                .trimmingCharacters(in: .whitespaces)

            guard line.hasPrefix("inet6 ") else {
                continue
            }

            let fields = line.split(separator: " ")

            guard fields.count >= 2 else {
                continue
            }

            var address = String(fields[1])

            /*
             * Link-local fe80:: nu inseamna Internet IPv6 celular.
             * Eliminam si scope-ul de forma %utunX.
             */
            if let percent = address.firstIndex(of: "%") {
                address = String(address[..<percent])
            }

            let lower = address.lowercased()

            if lower.hasPrefix("fe80:") ||
               lower == "::1" ||
               lower == "::" {
                continue
            }

            return address
        }

        return ""
    }

    private func writeState() {
        let snapshot = links.snapshot()
        let pids = enginePIDs()
        let running = !pids.isEmpty
        let utun = running ? currentUtun() : ""
        let ipv4 = running ? currentIPv4(interface: utun) : ""
        let ipv6 = running ? currentIPv6(interface: utun) : ""

        let connectionPhase: String

        if !running {
            connectionPhase = "disconnected"
        } else if !utun.isEmpty && !ipv4.isEmpty {
            connectionPhase = "connected"
        } else {
            connectionPhase = "connecting"
        }

        if connectionPhase != lastLoggedConnectionPhase {
            if connectionPhase == "connected",
               let started = engineStartedAt {

                let elapsed = Date().timeIntervalSince(started)
                log(
                    String(
                        format:
                        "TIMING: engine process -> connected %.3f s, utun=%@, ipv4=%@",
                        elapsed,
                        utun,
                        ipv4
                    )
                )
            } else {
                log("TIMING: phase -> \(connectionPhase)")
            }

            lastLoggedConnectionPhase = connectionPhase

            if connectionPhase == "disconnected" {
                engineStartedAt = nil
            }
        }

        let primary: String

        if snapshot.ethernet && snapshot.wifi {
            primary = "Ethernet + Wi-Fi"
        } else if snapshot.ethernet {
            primary = "Ethernet"
        } else if snapshot.wifi {
            primary = "Wi-Fi"
        } else {
            primary = "None"
        }

        let state = LTEState(
            helperVersion: version,
            running: running,
            pids: pids,
            utun: utun,
            ipv4: ipv4,
            ipv6: ipv6,
            provider: provider,
            signalBars: signalBars,
            signalDBm: signalDBm,
            signalKnown: signalKnown,
            apnMode: "adaptive-cache-with-network-default-discovery",
            activeAPN: activeAPN,
            preferredAPN: preferredAPN,
            connectionPhase: connectionPhase,
            autoEnabled: autoEnabled,
            standbyEnabled: standbyModeEnabled(),
            standbyActive: standbyActive,
            wifi: snapshot.wifi,
            ethernet: snapshot.ethernet,
            monitorsReady: snapshot.ready,
            primary: primary,
            ipv6LTE: !ipv6.isEmpty,
            lastAction: lastAction,
            lastError: lastError,
            timestamp: Date().timeIntervalSince1970
        )

        guard let data = try? JSONEncoder().encode(state) else {
            return
        }

        let tmp = statePath + ".tmp"

        do {
            try data.write(
                to: URL(fileURLWithPath: tmp),
                options: .atomic
            )

            _ = chmod(tmp, 0o644)

            try? FileManager.default.removeItem(atPath: statePath)
            try FileManager.default.moveItem(
                atPath: tmp,
                toPath: statePath
            )

            _ = chmod(statePath, 0o644)
        } catch {
            log("State write error: \(error.localizedDescription)")
        }
    }

    func run() {
        /*
         * Dupa boot/login acordam monitoarelor timp sa publice
         * primele cai inainte de prima decizie Auto.
         */
        let startupGraceUntil = Date().addingTimeInterval(3)

        while true {
            autoreleasepool {
                processCommands()

                if Date() >= startupGraceUntil {
                    applyAutomaticPolicy()
                }

                /*
                 * 补丁 #12（U9311 适配，关键修复）：
                 *
                 * 先写一次心跳 state，再去跑可能很慢的 AT 查询
                 * （queryOperator/querySignal 要 claim USB AT 口，
                 * 引擎建链期间该口可能繁忙，单次可达数秒）。
                 *
                 * 上游顺序是先查询后写 state，于是一轮里若有慢查询，
                 * state.timestamp 就会长时间不刷新，菜单栏 App 立刻
                 * 判定"后台服务无响应"并禁用所有按钮。
                 *
                 * 现在 timestamp 每轮开头必定刷新，App 始终知道
                 * Helper 活着；查询完成后再写一次带上最新数据。
                 */
                writeState()

                queryOperator()
                querySignal()
                queryActiveAPN()
                writeState()
            }

            Thread.sleep(forTimeInterval: 0.5)
        }
    }
}

EM7430CellularHelper().run()
