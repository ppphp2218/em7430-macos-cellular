/*
 * 补丁 #15 图标渲染验证：
 * 把 CellularApp.statusIcon 的绘制逻辑原样复制过来，真渲染成位图，
 * 逐像素测亮度，证明"连接=亮 / 未连接=灭"确实成立。
 */
import AppKit

func statusIcon(
    connected: Bool,
    bars: Int,
    available: Bool = true
) -> NSImage {
    let size = NSSize(width: 18, height: 14)
    let active = max(0, min(4, bars))
    let lit = connected ? max(1, active) : 0
    let litAlpha: CGFloat = available ? 1.0 : 0.30
    let unlitAlpha: CGFloat = available ? 0.20 : 0.10

    let image = NSImage(size: size, flipped: false) { _ in
        let heights: [CGFloat] = [3.0, 6.0, 9.0, 12.0]
        let width: CGFloat = 2.6
        let gap: CGFloat = 1.4
        let startX: CGFloat = 1.2
        let baseline: CGFloat = 1.0

        for i in 0..<4 {
            let alpha = i < lit ? litAlpha : unlitAlpha
            NSColor.labelColor.withAlphaComponent(alpha).setFill()

            let barRect = NSRect(
                x: startX + CGFloat(i) * (width + gap),
                y: baseline,
                width: width,
                height: heights[i]
            )
            NSBezierPath(roundedRect: barRect, xRadius: 0.8, yRadius: 0.8).fill()
        }
        return true
    }
    image.isTemplate = false
    return image
}

/*
 * 渲染到白底（模拟亮色菜单栏）后测每根柱的感知亮度。
 *
 * 关键：图标本身是半透明填充，必须先 alpha 合成到白色画布，
 * 否则未点亮的柱（黑 + 20% alpha）取 RGB 分量仍是 0，会被误判为点亮。
 *
 * 返回 4 个值，0.0 = 纯黑（点亮），1.0 = 纯白（不可见）。
 */
func barLuminance(_ img: NSImage) -> [Double] {
    let W = Int(img.size.width), H = Int(img.size.height)
    let scale = 4  /* 4x 超采样，让 2.6pt 宽的柱有足够像素可取 */
    let pw = W * scale, ph = H * scale

    guard let rep = NSBitmapImageRep(
        bitmapDataPlanes: nil,
        pixelsWide: pw,
        pixelsHigh: ph,
        bitsPerSample: 8,
        samplesPerPixel: 4,
        hasAlpha: true,
        isPlanar: false,
        colorSpaceName: .deviceRGB,
        bytesPerRow: 0,
        bitsPerPixel: 0
    ) else { return [] }

    rep.size = NSSize(width: W, height: H)

    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)
    NSColor.white.setFill()
    NSRect(x: 0, y: 0, width: W, height: H).fill()
    img.draw(
        in: NSRect(x: 0, y: 0, width: W, height: H),
        from: .zero,
        operation: .sourceOver,
        fraction: 1.0
    )
    NSGraphicsContext.restoreGraphicsState()

    var out: [Double] = []

    /* 与绘制参数一致：startX=1.2 width=2.6 gap=1.4 */
    for i in 0..<4 {
        let x0 = 1.2 + Double(i) * (2.6 + 1.4)
        /* 取柱水平中心；纵向取 y=2pt 处（最矮的柱也有 3pt 高） */
        let px = Int((x0 + 1.3) * Double(scale))
        let py = ph - Int(2.0 * Double(scale))  /* 位图 y 轴向下 */

        guard px >= 0, px < pw, py >= 0, py < ph,
              let c = rep.colorAt(x: px, y: py),
              let rgb = c.usingColorSpace(.sRGB)
        else {
            out.append(-1)
            continue
        }

        out.append(
            0.2126 * Double(rgb.redComponent)
            + 0.7152 * Double(rgb.greenComponent)
            + 0.0722 * Double(rgb.blueComponent)
        )
    }
    return out
}

func check(_ name: String, _ cond: Bool) -> Bool {
    print("\(cond ? "PASS" : "FAIL")  \(name)")
    return cond
}

var ok = true

print("=== 补丁 #15 图标渲染验证 ===\n")

let dim = statusIcon(connected: false, bars: 4)
let lit = statusIcon(connected: true, bars: 4)
let none = statusIcon(connected: false, bars: 0, available: false)

let dL = barLuminance(dim)
let lL = barLuminance(lit)
let nL = barLuminance(none)

print("未连接(bars=4)      各柱亮度: \(dL.map { String(format: "%.3f", $0) })")
print("已连接(bars=4)      各柱亮度: \(lL.map { String(format: "%.3f", $0) })")
print("服务不可用(bars=0)  各柱亮度: \(nL.map { String(format: "%.3f", $0) })")
print()

/* 1. 已连接 -> 四柱全部点亮（白底上亮度接近 0 = 深色实心） */
ok = check("已连接时四根柱都点亮（亮度 < 0.35）",
           lL.allSatisfy { $0 >= 0 && $0 < 0.35 }) && ok

/* 2. 未连接 -> 四柱全暗（20% alpha，亮度明显更高） */
ok = check("未连接时四根柱都呈暗态（亮度 > 0.5）",
           dL.allSatisfy { $0 >= 0 && $0 > 0.5 }) && ok

/* 3. 亮灭差异必须显著 */
let litMean = lL.reduce(0, +) / Double(lL.count)
let dimMean = dL.reduce(0, +) / Double(dL.count)
ok = check("亮灭对比显著（差值 > 0.3，实测 \(String(format: "%.3f", dimMean - litMean))）",
           dimMean - litMean > 0.3) && ok

/* 4. 服务不可用 -> 比"未连接"更暗（10% alpha） */
let noneMean = nL.reduce(0, +) / Double(nL.count)
ok = check("服务不可用比未连接更暗一档（\(String(format: "%.3f", noneMean)) > \(String(format: "%.3f", dimMean))）",
           noneMean > dimMean) && ok

/* 5. 关键防歧义：已连接但信号读数 0 时，仍至少亮 1 格 */
let litZero = barLuminance(statusIcon(connected: true, bars: 0))
ok = check("已连接但 bars=0 时第 1 根柱仍点亮（避免'连上却像灭'）",
           litZero[0] >= 0 && litZero[0] < 0.35) && ok
ok = check("该情况下后 3 根柱保持暗态",
           litZero.suffix(3).allSatisfy { $0 >= 0 && $0 > 0.5 }) && ok

/* 6. 图标尺寸：宽 18pt，比"图标+运营商名"窄得多 */
ok = check("图标宽度 18pt（纯图标，无文字占位）",
           abs(statusIcon(connected: true, bars: 4).size.width - 18) < 0.01) && ok

print("\n\(ok ? "全部通过" : "存在失败项")")
exit(ok ? 0 : 1)
