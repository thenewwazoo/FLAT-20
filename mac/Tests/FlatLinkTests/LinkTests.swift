// SPDX-License-Identifier: GPL-3.0-only
// The decoder against what the firmware really sends: Fixtures/host.log is build/host/flat20's output for
// Fixtures/host-script.txt (tools/gen_link_fixture.sh makes both).
import Foundation
import Testing
@testable import FlatLink
@testable import FlatPanelUI

func fixtureMessages() throws -> [(ms: Int, bytes: [UInt8])] {
    let url = try #require(Bundle.module.url(forResource: "host", withExtension: "log", subdirectory: "Fixtures"))
    return try String(contentsOf: url, encoding: .utf8).split(separator: "\n").compactMap { line in
        guard line.contains("SysEx out") else { return nil }
        let p = line.split(separator: " ")
        return (Int(p[0])!, p.drop { $0 != "out" }.dropFirst().compactMap { UInt8($0, radix: 16) })
    }
}

@Test func everyMessageFromTheFirmwareDecodes() throws {
    let ms = try fixtureMessages()
    #expect(ms.count > 20)
    for m in ms { _ = try LinkDecoder.decode(m.bytes) }
}

@Test func bootStateIsFlatBeat() throws {
    let first = try #require(try fixtureMessages().first { $0.bytes[6] == LinkFormat.state })
    guard case .state(let s) = try LinkDecoder.decode(first.bytes) else { Issue.record("not a STATE"); return }
    #expect(s.name == "FLAT BEAT" && s.preset == 1 && s.octave == 0 && !s.hold && !s.edited)
    #expect(s.position(.v1wave) == 2 && s.position(.v1scale) == 0)
    #expect(s.cables[0] == Cable(source: .eg2Rev, destination: .lpCut))
    #expect(s.cables.dropFirst().allSatisfy { $0 == nil })
}

@Test func programChangeBringsTheSandHPatch() throws {
    let states = try fixtureMessages().compactMap { m -> PatchState? in
        if case .state(let s) = try? LinkDecoder.decode(m.bytes) { return s } else { return nil }
    }
    let sh = try #require(states.first { $0.name == "S&H RANDOM" })
    #expect(sh.preset == 6)
    #expect(Set(sh.cables.compactMap { $0 }) == [Cable(source: .white, destination: .shIn), Cable(source: .mgRect, destination: .shClock), Cable(source: .sh, destination: .total)])
}

@Test func lineOutIsNormalledUntilAPlugGoesIn() throws {
    let states = try fixtureMessages().compactMap { m -> PatchState? in
        if case .state(let s) = try? LinkDecoder.decode(m.bytes) { return s } else { return nil }
    }
    let boot = try #require(states.first), fuzz = try #require(states.first { $0.name == "ESP FUZZ" })
    #expect(Layout.lineOutNormalled(boot), "FLAT BEAT: nothing in LINE OUT, SIGNAL OUT plays")
    #expect(fuzz.preset == 26)
    #expect(Set(fuzz.cables.compactMap { $0 }) == [Cable(source: .signal, destination: .espIn), Cable(source: .espBpf, destination: .lineOut)])
    #expect(!Layout.lineOutNormalled(fuzz), "ESP FUZZ: BAND PASS OUT in LINE OUT")
}

@Test func globalSyncSettingsArriveInStateFlags() throws {
    let states = try fixtureMessages().compactMap { m -> PatchState? in
        if case .state(let s) = try? LinkDecoder.decode(m.bytes) { return s } else { return nil }
    }
    let boot = try #require(states.first), last = try #require(states.last)
    #expect(!boot.syncOut && !boot.mgSync && !Layout.syncOutNormalled(boot), "boot: SYNC OUT off, the MG free")
    #expect(last.name == "ESP FUZZ" && last.syncOut && last.mgSync, "GLOBAL: SYNC OUT on, MG CLOCK on MIDI")
    #expect(Layout.syncOutNormalled(last), "SYNC OUT on, nothing in it: MIDI CLK, its normal")
    var plugged = last
    plugged.cables[7] = Cable(source: .kbdTrig, destination: .syncOut)
    #expect(!Layout.syncOutNormalled(plugged), "a plug in SYNC OUT: the normal is broken")
    // the MG's note value from its knob, as the FM-1's screen reads it (flat20.c mg_div_of), and where each rests
    for (v, d) in [(0, 0), (9, 0), (10, 1), (54, 5), (63, 6), (127, 12)] {
        var s = last; s.values[Param.mgRate.rawValue] = UInt8(v)
        #expect(s.mgDivision() == d, "knob \(v): \(LinkFormat.mgDivisions[d])")
    }
    for d in LinkFormat.mgDivisions.indices {
        var s = last; s.values[Param.mgRate.rawValue] = UInt8(Layout.mgRest(d) * 127)
        #expect(s.mgDivision() == d, "\(LinkFormat.mgDivisions[d])'s detent reads as itself")
    }
    #expect(LinkFormat.mgDivisions[5] == "1/4", "one cycle a beat: a quarter note")
}

@MainActor @Test func fineTurnArrivesWithItsSixteenths() throws {
    let states = try fixtureMessages().compactMap { m -> PatchState? in
        if case .state(let s) = try? LinkDecoder.decode(m.bytes) { return s } else { return nil }
    }
    let sh = try #require(states.first { $0.name == "S&H RANDOM" })
    #expect(sh.fine.allSatisfy { $0 == 0 } && sh[.lpPeak] == 76)          // a factory preset: whole steps
    let f = try #require(states.last { $0.name == "S&H RANDOM" })   // (ESP FUZZ comes after it)
    #expect(f[.lpPeak] == 76 && f.fine[Param.lpPeak.rawValue] == 5 && f.edited)   // SEL held, KNOB 2 five detents
    #expect(abs(f.knob(.lpPeak) - (76 + 5.0 / 16) / 127) < 1e-12)
    #expect(f.fine.enumerated().allSatisfy { $0.offset == Param.lpPeak.rawValue || $0.element == 0 })
    let m = PanelModel(); m.animates = false
    m.receive(try #require(try fixtureMessages().last {
        if $0.bytes[6] == LinkFormat.state, case .state(let s) = try? LinkDecoder.decode($0.bytes) { return s.name == "S&H RANDOM" } else { return false }
    }).bytes, from: "x")
    #expect(abs(m.shown[Param.lpPeak.rawValue] - (76 + 5.0 / 16) / 127) < 1e-12)
}

@Test func liveFollowsTheKey() throws {
    let lives = try fixtureMessages().compactMap { m -> LiveState? in
        if case .live(let l) = try? LinkDecoder.decode(m.bytes) { return l } else { return nil }
    }
    #expect(lives.contains { $0.gate && $0.note == 53 })
    #expect(lives.contains { $0.wheel != 0 })
}

@MainActor @Test func viewFollowsTheScreen() throws {
    let views = try fixtureMessages().compactMap { m -> (Int, ViewState)? in
        if case .view(let v) = try? LinkDecoder.decode(m.bytes) { return (m.ms, v) } else { return nil }
    }
    let first = try #require(views.first)
    #expect(first.1 == ViewState(page: 4, cable: 0, fine: false))       // the low-pass filter's page, as it starts
    #expect(views.contains { $0.0 >= 1800 && $0.0 < 2000 && $0.1.fine })   // SEL held
    #expect(views.last?.1.fine == false)
    let m = PanelModel()
    m.receive(try #require(try fixtureMessages().first { $0.bytes[6] == LinkFormat.view }).bytes, from: "x")
    #expect(m.view?.page == 4)
    #expect(throws: LinkError.malformed("VIEW is 2 bytes, not 3")) {
        try LinkDecoder.decode([0xF0, 0x7D, 0x46, 0x32, 0x30, LinkFormat.version, LinkFormat.view, 4, 0, 0xF7])
    }
}

@Test func stateCarriesTheCPUPeak() throws {
    var m = try #require(try fixtureMessages().first { $0.bytes[6] == LinkFormat.state }).bytes
    guard case .state(let s) = try LinkDecoder.decode(m) else { Issue.record("not a STATE"); return }
    #expect(s.cpuPeak == 0)                                             // (the host build does not time its render)
    let c = 7 + 3 + 2 * Param.allCases.count + 2 * LinkFormat.cables + 3 + 12   // cpu: after the name
    #expect(m.count == c + 2 + 13 + 2 * LinkFormat.cpuHistBins + 1)
    m[c] = 0x2D; m[c + 1] = 0x28                                        // 0x2D << 7 | 0x28 = 5800 us: the whole budget
    guard case .state(let t) = try LinkDecoder.decode(m) else { Issue.record("not a STATE"); return }
    #expect(t.cpuPeak == 5800 && t.cpuLoad == 1.0)
    #expect(t.values == s.values && t.cables == s.cables && t.name == s.name)
    m[c] = 0x7F; m[c + 1] = 0x7F
    guard case .state(let u) = try LinkDecoder.decode(m) else { Issue.record("not a STATE"); return }
    #expect(u.cpuPeak == 16383)
    m.removeSubrange((c + 2)..<(m.count - 1))                           // a STATE from before the CPU report: cpu alone
    guard case .state(let w) = try LinkDecoder.decode(m) else { Issue.record("not a STATE"); return }
    #expect(w.cpuPeak == 16383 && w.cpuReport == nil && w.values == s.values)
    m.removeSubrange(c..<(c + 2))                                       // a STATE from before cpu: read, no cpu
    guard case .state(let v) = try LinkDecoder.decode(m) else { Issue.record("not a STATE"); return }
    #expect(v.cpuPeak == nil && v.cpuLoad == nil && v.cpuReport == nil && v.values == s.values && v.name == s.name)
    m.remove(at: m.count - 2)                                           // shorter than that: malformed
    #expect { try LinkDecoder.decode(m) } throws: { e in if case LinkError.malformed = e { return true } else { return false } }
    #expect(LinkEncoder.cpuReset() == [0xF0, 0x7D, 0x46, 0x32, 0x30, LinkFormat.version, 5, 0xF7])
}

@Test func stateCarriesTheCPUReport() throws {
    var m = try #require(try fixtureMessages().first { $0.bytes[6] == LinkFormat.state }).bytes
    guard case .state(let s) = try LinkDecoder.decode(m) else { Issue.record("not a STATE"); return }
    // (the host build counts no block: all 0, the window the firmware's own, 0 .. 6400 us in 200 us bins)
    #expect(s.cpuReport == CPUReport(shortest: 0, blocks: 0, interruptLongest: 0, interruptShortest: 0, base: 0, width: 200,
                                     histogram: Array(repeating: 0, count: LinkFormat.cpuHistBins)))
    let c = 7 + 3 + 2 * Param.allCases.count + 2 * LinkFormat.cables + 3 + 12 + 2
    let put = { (k: Int, v: Int) in m[c + k] = UInt8(v >> 7); m[c + k + 1] = UInt8(v & 127) }
    put(0, 3000); m[c + 2] = 1; m[c + 3] = 2; m[c + 4] = 3; put(5, 4100); put(7, 3050); put(9, 2900); put(11, 25)
    put(13, 7); put(13 + 2 * (LinkFormat.cpuHistBins - 1), 16383)
    guard case .state(let t) = try LinkDecoder.decode(m) else { Issue.record("not a STATE"); return }
    let r = try #require(t.cpuReport)
    #expect(r.shortest == 3000 && r.blocks == 1 << 14 | 2 << 7 | 3 && r.interruptLongest == 4100 && r.interruptShortest == 3050)
    #expect(r.base == 2900 && r.width == 25 && r.histogram.first == 7 && r.histogram.last == 16383 && r.histogram.count == LinkFormat.cpuHistBins)
    #expect(t.values == s.values && t.name == s.name)
}

@Test func otherSysExIsNotOurs() {
    #expect(throws: LinkError.notOurs) { try LinkDecoder.decode([0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7]) }
    #expect(throws: LinkError.notOurs) { try LinkDecoder.decode([0xF0, 0x22, 0x24, 0x35, 0x7D, 0xF7]) }
}

@Test func anotherFormatIsReportedNotDrawn() throws {
    var m = try #require(try fixtureMessages().first { $0.bytes[6] == LinkFormat.state }).bytes
    m[5] = LinkFormat.version + 1
    #expect { try LinkDecoder.decode(m) } throws: { e in if case LinkError.incompatible = e { return true } else { return false } }
    m[5] = LinkFormat.version; m[7] = 35
    #expect { try LinkDecoder.decode(m) } throws: { e in if case LinkError.incompatible = e { return true } else { return false } }
}

@Test func assemblerCopesWithSplitsRealtimeAndAborts() {
    var a = SysExAssembler()
    #expect(a.feed([0xF0, 0x01, 0xF8, 0x02]).isEmpty)          // a clock byte inside
    #expect(a.feed([0x03, 0xF7]) == [[0xF0, 0x01, 0x02, 0x03, 0xF7]])
    #expect(a.feed([0xF0, 0x01, 0x90, 0x40, 0x40, 0xF7]).isEmpty)   // a note-on ends it unfinished
    #expect(a.feed([0x01, 0x02]).isEmpty)
}

@MainActor @Test func modelGoesQuietAfterSilence() throws {
    let ms = try fixtureMessages()
    let m = PanelModel(); m.animates = false
    let t0 = Date()
    m.receive(ms[0].bytes, from: "x", at: t0)
    #expect(m.connected)
    m.tick(now: t0.addingTimeInterval(2.0)); #expect(m.connected)
    m.tick(now: t0.addingTimeInterval(3.0)); #expect(!m.connected)
}

@MainActor @Test func everyCableEndHasAJackOnThePanel() {
    for s in Source.allCases where s != .none { #expect(Layout.jack(.output(s)) != nil, "no jack for \(s)") }
    for d in Destination.allCases where d != .none { #expect(Layout.jack(.input(d)) != nil, "no jack for \(d)") }
    #expect(Set(Layout.knobs.map(\.param)) == Set(Param.allCases))
}
