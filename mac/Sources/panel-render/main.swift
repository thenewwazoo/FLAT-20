// SPDX-License-Identifier: GPL-3.0-only
// Offline PNG renderer for testing panel layout without the GUI app or an FM-1:
//   panel-render OUT.png LOG [MS] [WIDTH]
//   panel-render --dump-layout
// Reads "SysEx out" lines from build/host/flat20 log output up to timestamp MS (default: end of log).
import AppKit
import Foundation
import SwiftUI
import FlatLink
import FlatPanelUI

private struct RectDTO: Encodable { let x, y, width, height: Double }
private struct KnobDTO: Encodable {
    let param: Int
    let name: String
    let label: String
    let x, y, diameter, labelDrop: Double
    let isSelector: Bool
}
private struct JackDTO: Encodable {
    let number: Int
    let label: String
    let x, y: Double
    let extra: Bool
}
private struct LayoutDTO: Encodable {
    let size: RectDTO
    let panel: RectDTO
    let strip: RectDTO
    let keys: RectDTO
    let patchPanelX: Double
    let knobs: [KnobDTO]
    let jacks: [JackDTO]
}

private func rectDTO(_ r: CGRect) -> RectDTO {
    RectDTO(x: r.origin.x, y: r.origin.y, width: r.size.width, height: r.size.height)
}

private func dumpLayout() -> Int32 {
    let dto = LayoutDTO(
        size: RectDTO(x: 0, y: 0, width: Geometry.size.width, height: Geometry.size.height),
        panel: rectDTO(Geometry.panel),
        strip: rectDTO(Geometry.strip),
        keys: rectDTO(Geometry.keys),
        patchPanelX: Geometry.patchPanelX,
        knobs: Layout.knobs.map { k in
            let isSel: Bool = switch k.size { case .selector: true; default: false }
            return KnobDTO(param: k.param.rawValue, name: String(describing: k.param), label: k.label,
                           x: k.center.x, y: k.center.y, diameter: k.size.diameter, labelDrop: k.size.labelDrop, isSelector: isSel)
        },
        jacks: Layout.jacks.map { j in
            JackDTO(number: j.id.number, label: j.label, x: j.center.x, y: j.center.y, extra: j.extra)
        }
    )
    let enc = JSONEncoder()
    enc.outputFormatting = [.prettyPrinted, .sortedKeys]
    guard let data = try? enc.encode(dto), let str = String(data: data, encoding: .utf8) else { return 1 }
    print(str)
    return 0
}

@MainActor func run() -> Int32 {
    let a = CommandLine.arguments
    if a.count == 2 && a[1] == "--dump-layout" {
        return dumpLayout()
    }
    guard a.count >= 3 else {
        FileHandle.standardError.write("panel-render OUT.png LOG [MS] [WIDTH]\npanel-render --dump-layout\n".data(using: .utf8)!)
        return 2
    }
    let until = a.count > 3 ? Int(a[3]) ?? Int.max : Int.max
    let width = a.count > 4 ? Double(a[4]) ?? 1545 : 1545
    guard let log = try? String(contentsOfFile: a[2], encoding: .utf8) else { return 1 }
    let model = PanelModel()
    model.animates = false
    var n = 0
    for line in log.split(separator: "\n") where line.contains("SysEx out") {
        let parts = line.split(separator: " ")
        guard let ms = Int(parts[0]), ms <= until else { continue }
        let bytes = parts.drop { $0 != "out" }.dropFirst().compactMap { UInt8($0, radix: 16) }
        model.receive(bytes, from: "host build", at: Date())
        n += 1
    }
    let view = PanelView(model: model).frame(width: width, height: width * 800 / 1545)
    let r = ImageRenderer(content: view)
    r.scale = 2
    guard let img = r.nsImage, let tiff = img.tiffRepresentation, let rep = NSBitmapImageRep(data: tiff),
          let png = rep.representation(using: .png, properties: [:]) else { return 1 }
    try? png.write(to: URL(fileURLWithPath: a[1]))
    print("\(n) messages, \(a[1])")
    return 0
}
exit(MainActor.assumeIsolated { run() })
