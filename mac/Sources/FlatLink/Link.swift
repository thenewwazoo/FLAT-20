// SPDX-License-Identifier: GPL-3.0-only
// Decoder/encoder for the FLAT-20 SysEx panel link protocol (firmware/src/ms20_link.h). Pure Swift, no UI or CoreMIDI.

/// A jack on the patch panel.
public enum JackID: Hashable, Sendable {
    case output(Source)
    case input(Destination)

    /// Firmware jack index (MS_JACK_* in ms20.h): outputs starting at 1, followed by inputs.
    public var number: Int {
        switch self {
        case .output(let s): return s.rawValue
        case .input(let d): return Source.allCases.count - 1 + d.rawValue
        }
    }
    public init?(number n: Int) {
        let ns = Source.allCases.count
        if n > 0, n < ns, let s = Source(rawValue: n) { self = .output(s) }
        else if n >= ns, let d = Destination(rawValue: n - ns + 1), d != .none { self = .input(d) }
        else { return nil }
    }
}

/// A patch cable connecting two jacks (or a dummy plug when `b` is nil).
public struct Cable: Equatable, Hashable, Sendable {
    public var a: JackID
    public var b: JackID?
    public init(_ a: JackID, _ b: JackID?) { self.a = a; self.b = b }
    /// Standard output-to-input cable.
    public init(source: Source, destination: Destination) { self.init(.output(source), .input(destination)) }
    public func touches(_ j: JackID) -> Bool { a == j || b == j }
    public var ends: [JackID] { [a] + (b.map { [$0] } ?? []) }
    /// Cables are undirected: (a, b) equals (b, a).
    public static func == (l: Cable, r: Cable) -> Bool { (l.a == r.a && l.b == r.b) || (l.b != nil && l.a == r.b && l.b == r.a) }
    public func hash(into h: inout Hasher) { h.combine(Set(ends)) }
}

/// STATE's CPU report after its peak, in microseconds: the shortest block, how many blocks, the whole audio interrupt's
/// longest and shortest pass, and a histogram of the blocks (bin k: from base + k width; the first and last also take
/// everything under and over the window); every value held at 16383 (blocks: 2^21 - 1)
public struct CPUReport: Equatable, Sendable {
    public var shortest: Int, blocks: Int, interruptLongest: Int, interruptShortest: Int, base: Int, width: Int
    public var histogram: [Int]
    public init(shortest: Int, blocks: Int, interruptLongest: Int, interruptShortest: Int, base: Int, width: Int, histogram: [Int]) {
        self.shortest = shortest; self.blocks = blocks; self.interruptLongest = interruptLongest
        self.interruptShortest = interruptShortest; self.base = base; self.width = width; self.histogram = histogram
    }
}

/// Full FM-1 patch state (decoded from a STATE SysEx message).
public struct PatchState: Equatable, Sendable {
    /// 0...127 per Param, in Param enum order.
    public var values: [UInt8]
    /// each knob's sixteenths past its value (0 ..< LinkFormat.fine; SEL held on the FM-1, or NRPN)
    public var fine: [UInt8]
    /// up to LinkFormat.cables slots; nil = the slot is empty
    public var cables: [Cable?]
    public var preset: Int
    public var name: String
    public var hold: Bool
    public var edited: Bool
    public var octave: Int
    /// the firmware takes CABLES from the computer (older firmware: a panel only shows)
    public var takesCables: Bool
    /// GLOBAL MG CLOCK on MIDI: the MG's FREQUENCY knob picks a note value (LinkFormat.mgDivisions), its scale says which
    public var mgSync: Bool
    /// GLOBAL SYNC OUT on: the FM-1's left channel is SYNC OUT *, normalled to MIDI CLK *
    public var syncOut: Bool
    /// the audio render's longest 256-frame block since boot or the last CPU message, in microseconds
    /// (of LinkFormat.cpuBudgetMicros; 16383 = that or more); nil: firmware from before STATE carried it
    public var cpuPeak: Int?
    /// the rest of the CPU report, since the same CPU message (ms20_link.h); nil: firmware from before it
    public var cpuReport: CPUReport?

    public init(values: [UInt8], fine: [UInt8]? = nil, cables: [Cable?], preset: Int, name: String, hold: Bool, edited: Bool, octave: Int,
                takesCables: Bool = false, mgSync: Bool = false, syncOut: Bool = false, cpuPeak: Int? = nil, cpuReport: CPUReport? = nil) {
        self.values = values; self.fine = fine ?? Array(repeating: 0, count: values.count); self.cables = cables
        self.preset = preset; self.name = name
        self.hold = hold; self.edited = edited; self.octave = octave; self.takesCables = takesCables; self.cpuPeak = cpuPeak
        self.mgSync = mgSync; self.syncOut = syncOut
        self.cpuReport = cpuReport
    }

    /// the CPU peak as a share of the render's budget: 1 = 100 %, a dropout
    public var cpuLoad: Double? { cpuPeak.map { Double($0) / Double(LinkFormat.cpuBudgetMicros) } }

    public subscript(_ p: Param) -> UInt8 { values[p.rawValue] }
    /// a knob with its sixteenths: 0...1
    public func knob(_ p: Param) -> Double {
        let i = p.rawValue, f = i < fine.count ? Double(fine[i]) / Double(LinkFormat.fine) : 0
        return min(1, (Double(values[i]) + f) / 127.0)
    }
    /// a knob as its scale reads: 0...10
    public func dial(_ p: Param) -> Double { knob(p) * 10.0 }
    /// the MG's note value while it follows MIDI clock: an index into LinkFormat.mgDivisions (flat20.c mg_div_of)
    public func mgDivision() -> Int { min((Int(values[Param.mgRate.rawValue]) * LinkFormat.mgDivisions.count) >> 7, LinkFormat.mgDivisions.count - 1) }
    /// a four-way switch's position: 0...3
    public func position(_ p: Param) -> Int { Int(values[p.rawValue] >> 5) & 3 }
}

/// what is happening now (a LIVE message)
public struct LiveState: Equatable, Sendable {
    public var gate: Bool
    /// the key that counts (MIDI note); nil = none yet
    public var note: Int?
    /// -127...127 = -5...+5 V
    public var wheel: Int
    public var button: Bool
    public var lamps: Lamps

    public init(gate: Bool = false, note: Int? = nil, wheel: Int = 0, button: Bool = false, lamps: Lamps = []) {
        self.gate = gate; self.note = note; self.wheel = wheel; self.button = button; self.lamps = lamps
    }
    public var wheelVolts: Double { Double(wheel) * 5.0 / 127.0 }
}

/// what the FM-1's screen shows (a VIEW message)
public struct ViewState: Equatable, Sendable {
    /// the page (the firmware's order: VCO 1 ... ESP, the patch panel last)
    public var page: Int
    /// the patch page's chosen cable
    public var cable: Int
    /// SEL held on a knob page: the knobs turn, and read, to the sixteenth
    public var fine: Bool

    public init(page: Int = 4, cable: Int = 0, fine: Bool = false) { self.page = page; self.cable = cable; self.fine = fine }
}

public struct Lamps: OptionSet, Equatable, Sendable {
    public let rawValue: UInt8
    public init(rawValue: UInt8) { self.rawValue = rawValue }
    public static let mg = Lamps(rawValue: 1)
    public static let trigger = Lamps(rawValue: 2)
    public static let espTrigger = Lamps(rawValue: 4)
    public static let espPeak = Lamps(rawValue: 8)
}

public enum LinkMessage: Equatable, Sendable {
    case state(PatchState)
    case live(LiveState)
    case view(ViewState)
}

public enum LinkError: Error, Equatable, Sendable {
    /// not this link's message at all (another device's SysEx): ignore quietly
    case notOurs
    /// ours, but from firmware built with a different message format or different lists of knobs and jacks
    case incompatible(String)
    case malformed(String)
}

public enum LinkDecoder {
    static let head: [UInt8] = [0xF0, LinkFormat.id, 0x46, 0x32, 0x30]

    /// one complete SysEx message, F0 through F7
    public static func decode(_ m: [UInt8]) throws(LinkError) -> LinkMessage {
        guard m.count >= 8, Array(m.prefix(5)) == head, m.last == 0xF7 else { throw .notOurs }
        guard m[5] == LinkFormat.version else {
            throw .incompatible("the FM-1 sends format \(m[5]); this app reads format \(LinkFormat.version)")
        }
        let body = m[7..<(m.count - 1)]
        if body.contains(where: { $0 >= 0x80 }) { throw .malformed("a byte with bit 7 inside the message") }
        let b = Array(body)
        switch m[6] {
        case LinkFormat.state: return .state(try state(b))
        case LinkFormat.live: return .live(try live(b))
        case LinkFormat.view: return .view(try view(b))
        default: throw .malformed("unknown message type \(m[6])")
        }
    }

    static func state(_ b: [UInt8]) throws(LinkError) -> PatchState {
        let np = Param.allCases.count, ns = Source.allCases.count, nd = Destination.allCases.count, nc = LinkFormat.cables
        guard b.count >= 3 else { throw .malformed("STATE too short") }
        guard Int(b[0]) == np, Int(b[1]) == ns, Int(b[2]) == nd else {
            throw .incompatible("the FM-1 has \(b[0]) knobs, \(b[1]) outputs, \(b[2]) inputs; this app knows \(np), \(ns), \(nd)")
        }
        // (STATE may grow at its end within a version: the fields known here are read, more let be; cpu came so)
        guard b.count >= 3 + 2 * np + 2 * nc + 3 + 12 else { throw .malformed("STATE is \(b.count) bytes, not \(3 + 2 * np + 2 * nc + 15) or more") }
        var i = 3
        let values = Array(b[i..<(i + np)]); i += np
        let fine = b[i..<(i + np)].map { min($0, UInt8(LinkFormat.fine - 1)) }; i += np
        var cables: [Cable?] = []
        for _ in 0..<nc {
            let x = JackID(number: Int(b[i])), y = JackID(number: Int(b[i + 1])); i += 2
            if let x { cables.append(Cable(x, y)) } else if let y { cables.append(Cable(y, nil)) } else { cables.append(nil) }
        }
        let preset = Int(b[i]), flags = b[i + 1], octave = Int(b[i + 2]) - 3; i += 3
        let name = String(decoding: b[i..<(i + 12)].prefix { $0 != 0 }, as: UTF8.self); i += 12
        let cpu = b.count >= i + 2 ? Int(b[i]) << 7 | Int(b[i + 1]) : nil
        i += 2
        var report: CPUReport? = nil
        if b.count >= i + 13 + 2 * LinkFormat.cpuHistBins {
            let u = { (k: Int) in Int(b[i + k]) << 7 | Int(b[i + k + 1]) }
            report = CPUReport(shortest: u(0), blocks: Int(b[i + 2]) << 14 | Int(b[i + 3]) << 7 | Int(b[i + 4]),
                               interruptLongest: u(5), interruptShortest: u(7), base: u(9), width: u(11),
                               histogram: (0..<LinkFormat.cpuHistBins).map { u(13 + 2 * $0) })
        }
        return PatchState(values: values, fine: fine, cables: cables, preset: preset, name: name,
                          hold: flags & 1 != 0, edited: flags & 2 != 0, octave: octave, takesCables: flags & LinkFormat.takesCables != 0,
                          mgSync: flags & LinkFormat.mgSync != 0, syncOut: flags & LinkFormat.syncOut != 0,
                          cpuPeak: cpu, cpuReport: report)
    }

    static func live(_ b: [UInt8]) throws(LinkError) -> LiveState {
        guard b.count == 6 else { throw .malformed("LIVE is \(b.count) bytes, not 6") }
        let gate = b[0] != 0, note = Int(b[1])
        let wheel = (Int(b[2]) << 7 | Int(b[3])) - 127
        return LiveState(gate: gate, note: (note == 127 && !gate) ? nil : note, wheel: max(-127, min(127, wheel)),
                         button: b[4] != 0, lamps: Lamps(rawValue: b[5] & 0x0F))
    }
}

extension LinkDecoder {
    static func view(_ b: [UInt8]) throws(LinkError) -> ViewState {
        guard b.count == 3 else { throw .malformed("VIEW is \(b.count) bytes, not 3") }
        return ViewState(page: Int(b[0]), cable: Int(b[1]), fine: b[2] & 1 != 0)
    }
}

public enum LinkEncoder {
    /// the CABLES message (computer -> FM-1): the whole patch panel, slot by slot (nil: empty)
    public static func cables(_ c: [Cable?]) -> [UInt8] {
        var m: [UInt8] = LinkDecoder.head + [LinkFormat.version, LinkFormat.cableSet, UInt8(Source.allCases.count), UInt8(Destination.allCases.count)]
        for i in 0..<LinkFormat.cables {
            let x = i < c.count ? c[i] : nil
            m += [UInt8(x?.a.number ?? 0), UInt8(x?.b?.number ?? 0)]
        }
        return m + [0xF7]
    }
    /// the CPU message (computer -> FM-1): STATE's cpu peak starts over
    public static func cpuReset() -> [UInt8] { LinkDecoder.head + [LinkFormat.version, LinkFormat.cpuReset, 0xF7] }
}

/// SysEx messages out of a MIDI byte stream: realtime bytes may sit inside a message, any other status byte ends an
/// unfinished one, and a message that grows past `limit` is dropped (not ours: ours are under 128 bytes).
public struct SysExAssembler: Sendable {
    var buf: [UInt8] = []
    var on = false
    let limit: Int
    public init(limit: Int = 512) { self.limit = limit }

    public mutating func feed(_ bytes: some Sequence<UInt8>) -> [[UInt8]] {
        var out: [[UInt8]] = []
        for b in bytes {
            if b >= 0xF8 { continue }
            if b == 0xF0 { buf = [0xF0]; on = true; continue }
            guard on else { continue }
            if b == 0xF7 {
                buf.append(b); out.append(buf); buf = []; on = false
            } else if b & 0x80 != 0 {
                buf = []; on = false
            } else if buf.count < limit {
                buf.append(b)
            } else {
                buf = []; on = false
            }
        }
        return out
    }
}
