// gkprof: measure GK's audio engine over USB MIDI (SysEx 23/24/25, app/transfer.c): the slowest block, per stage.
//   build: swiftc -O -o gkprof tools/gkprof/gkprof.swift   (macOS)
//   gkprof watch [SECONDS]   listen while you play (every 2 s)
//   gkprof busy [SECONDS] [MASK]  (MASK: GKE_BYPASS_* stages off meanwhile: 1 FX, 2 STRIPS, 4 lane comps, 128 the chorus,
//                                  256 the track EQs, 512 the track comps, 1024 the bass filter)
//   gkprof strips [SECONDS]  the busy song with each part of STRIPS off in turn (EQ, comps, bass filter)
//   gkprof busy [SECONDS]    play a busy song itself (8 drum lanes + bass over USB MIDI) and measure: the same on every firmware
//   gkprof [bypass ...]   each bypass mask: idle reading, then 3 drums (36 38 42 on ch 10) for 2 s
import CoreMIDI
import Foundation

var client = MIDIClientRef(); MIDIClientCreate("gkprof" as CFString, nil, nil, &client)
var outPort = MIDIPortRef(); MIDIOutputPortCreate(client, "out" as CFString, &outPort)
func named(_ e: MIDIEndpointRef) -> String {
    var n: Unmanaged<CFString>?; MIDIObjectGetStringProperty(e, kMIDIPropertyDisplayName, &n)
    return (n?.takeRetainedValue() as String?) ?? "?"
}
func isFM1(_ s: String) -> Bool { let u = s.uppercased(); return u.contains("FM1") || u.contains("FM-1") }
var dest: MIDIEndpointRef? = nil, src: MIDIEndpointRef? = nil
for i in 0..<MIDIGetNumberOfDestinations() { let d = MIDIGetDestination(i); if isFM1(named(d)) { dest = d; break } }
for i in 0..<MIDIGetNumberOfSources() { let s = MIDIGetSource(i); if isFM1(named(s)) { src = s; break } }
guard let dest = dest, let src = src else { print("FM1 not found"); exit(1) }

let lock = NSLock(); var rx: [UInt8] = []; var replies: [[UInt8]] = []
var inPort = MIDIPortRef()
MIDIInputPortCreateWithBlock(client, "in" as CFString, &inPort) { list, _ in
    var p = list.pointee.packet
    for _ in 0..<list.pointee.numPackets {
        let bytes = withUnsafeBytes(of: p.data) { Array($0.prefix(Int(p.length))) }
        lock.lock()
        for b in bytes {
            if b == 0xF0 { rx = [b] } else if !rx.isEmpty { rx.append(b); if b == 0xF7 { replies.append(rx); rx = [] } }
        }
        lock.unlock()
        p = MIDIPacketNext(&p).pointee
    }
}
MIDIPortConnectSource(inPort, src, nil)

func send(_ bytes: [UInt8]) {
    var list = MIDIPacketList(); let p = MIDIPacketListInit(&list)
    _ = MIDIPacketListAdd(&list, 1024, p, 0, bytes.count, bytes)
    MIDISend(outPort, dest, &list)
}
var token: UInt16 = UInt16(truncatingIfNeeded: Int(Date().timeIntervalSince1970))
func request(_ cmd: UInt8, _ data: [UInt8]) -> [UInt8]? {
    token = token &+ 1
    var m: [UInt8] = [0xF0, 0x7D, 0x46, 0x4D, 2, cmd, UInt8(token & 127), UInt8((token >> 7) & 127)]
    var value = 0, bits = 0
    for d in data { value |= Int(d) << bits; bits += 8; while bits >= 7 { m.append(UInt8(value & 127)); value >>= 7; bits -= 7 } }
    if bits > 0 { m.append(UInt8(value & 127)) }
    let sum = m[1...].reduce(0) { $0 + Int($1) }
    m.append(UInt8((128 - sum % 128) % 128)); m.append(0xF7)
    lock.lock(); replies = []; lock.unlock()
    send(m)
    let until = Date().addingTimeInterval(1.5)
    while Date() < until {
        RunLoop.current.run(until: Date().addingTimeInterval(0.01))
        lock.lock(); let r = replies.first { $0.count > 9 && $0[1] == 0x7D && $0[5] == (cmd | 64) && $0[6] == m[6] && $0[7] == m[7] }; lock.unlock()
        if let r = r {
            var out: [UInt8] = []; var v = 0, b = 0
            for x in r[8..<(r.count - 2)] { v |= Int(x) << b; b += 7; if b >= 8 { out.append(UInt8(v & 255)); v >>= 8; b -= 8 } }
            return out
        }
    }
    return nil
}
func wait(_ s: Double) { RunLoop.current.run(until: Date().addingTimeInterval(s)) }
let names = ["setup", "DRUMS", "bass+click", "COMP", "STRIPS", "FX", "out"]
func report(_ label: String) {
    guard let r = request(23, []), r.count >= 1 + 14 + 5, r[0] == 0 else { print(label, ": no reply"); return }
    var parts: [String] = []; var total = 0
    for i in 0..<7 { let v = Int(r[1 + 2 * i]) | Int(r[2 + 2 * i]) << 8; total += v; parts.append("\(names[i]) \(Double(v) / 10)") }
    let voices = r[15]; let over = Int(r[16]) | Int(r[17]) << 8 | Int(r[18]) << 16 | Int(r[19]) << 24
    print(String(format: "%-22@ total %5.1f%%  voices %2d  overruns %d", label as NSString, Double(total) / 10, voices, over))
    print("    " + parts.joined(separator: "  "))
}
func drums(_ seconds: Double) {
    let start = Date()
    while Date().timeIntervalSince(start) < seconds {
        for n: UInt8 in [36, 38, 42] { send([0x99, n, 110]) }
        wait(0.05)
        for n: UInt8 in [36, 38, 42] { send([0x89, n, 0]) }
        wait(0.2)
    }
}
if CommandLine.arguments.contains("samples") {
    guard let r = request(11, []), r.count >= 10, r[0] == 0 else { print("samples: no reply"); exit(1) }
    let size = Int(r[2]) | Int(r[3]) << 8 | Int(r[4]) << 16 | Int(r[5]) << 24
    let region = Int(r[6]) | Int(r[7]) << 8 | Int(r[8]) << 16 | Int(r[9]) << 24
    print("sample bank: status \(r[1]) (0 none, 2 ready), \(size) bytes of \(region)")
    exit(0)
}
if CommandLine.arguments.contains("bench") {
    guard let r = request(26, []), r.count >= 29, r[0] == 0 else { print("bench: no reply"); exit(1) }
    func u(_ i: Int) -> Double { Double(Int(r[1 + 4*i]) | Int(r[2 + 4*i]) << 8 | Int(r[3 + 4*i]) << 16 | Int(r[4 + 4*i]) << 24) }
    let block = u(0), n = u(1), perSec = block * 44100.0 / 128.0
    print(String(format: "timer %.1f MHz, block %.0f ticks", perSec / 1e6, block))
    for (i, name) in ["int add (volatile)", "float mul-add chain", "float divide chain", "RAM read", "Flash read (miss)"].enumerated() {
        let ns = u(2 + i) / n / perSec * 1e9
        print(String(format: "  %-20@ %7.1f ns/op  (%5.1f cycles at 180 MHz, %5.1f at 360)", name as NSString, ns, ns * 0.18, ns * 0.36))
    }
    exit(0)
}
/* A GKE_BYPASS_* mask as SysEx 25's bytes: 7 bits each, low bits first. */
func mask7(_ m: Int) -> [UInt8] {
    var b: [UInt8] = [UInt8(m & 127)]
    if m > 127 { b.append(UInt8((m >> 7) & 127)) }
    if m > 16383 { b.append(UInt8((m >> 14) & 127)) }
    return b
}
if CommandLine.arguments.count > 1 && CommandLine.arguments[1] == "strips" {
    /* Re-run this tool as "busy" for each part of STRIPS off in turn (each run measures every 2 s). */
    let secs = CommandLine.arguments.count > 2 ? CommandLine.arguments[2] : "10"
    for (name, m) in [("all on", 0), ("EQ off", 256), ("track comps off", 512), ("bass filter off", 1024), ("STRIPS off", 2)] {
        print("== \(name) (bypass \(m))")
        let p = Process(); p.executableURL = URL(fileURLWithPath: CommandLine.arguments[0])
        p.arguments = ["busy", secs, String(m)]
        try? p.run(); p.waitUntilExit()
    }
    exit(0)
}
if let i = CommandLine.arguments.firstIndex(of: "busy") {
    /* A busy song played from here (the same on every firmware): 120 BPM 16ths, all 8 lanes of the standard kit (GM
     * notes on channel 10) and a 16th-note bass line (channel 1), as GK listens by default; measured every 2 s. */
    let secs = i + 1 < CommandLine.arguments.count ? Double(CommandLine.arguments[i + 1]) ?? 30 : 30
    let kick: UInt8 = 36, snare: UInt8 = 38, chh: UInt8 = 42, ohh: UInt8 = 46, ftom: UInt8 = 43, htom: UInt8 = 50, crash: UInt8 = 49, ride: UInt8 = 51
    let line: [UInt8] = [36, 36, 48, 36, 43, 36, 46, 48, 34, 34, 46, 34, 41, 43, 46, 48]
    /* busy SECONDS [MASK]: with a GKE_BYPASS_* mask (128: the chorus alone) the stage is off while it plays */
    let bmask = i + 2 < CommandLine.arguments.count ? Int(CommandLine.arguments[i + 2]) ?? 0 : 0
    _ = request(25, mask7(bmask)); _ = request(24, [])
    let start = Date(); var lastReport = start; var step = 0; var next = start
    while Date().timeIntervalSince(start) < secs {
        let s = step % 16, bar = step / 16
        var hits: [(UInt8, UInt8)] = []
        if s % 4 == 0 { hits.append((kick, 115)) }
        if s == 4 || s == 12 { hits.append((snare, 110)) }
        hits.append(s % 4 == 2 ? (ohh, 90) : (chh, UInt8(70 + 10 * (s % 3))))
        if s % 2 == 1 { hits.append((ride, 70)) }
        if bar % 2 == 1 && s >= 12 { hits.append((s % 2 == 0 ? htom : ftom, 100)) }
        if s == 0 && bar % 4 == 0 { hits.append((crash, 110)) }
        for (n, v) in hits { send([0x99, n, v]) }
        send([0x90, line[s], 100])
        next = next.addingTimeInterval(0.125 * 0.5)          /* half a 16th: the bass note's length */
        RunLoop.current.run(until: next)
        for (n, _) in hits { send([0x89, n, 0]) }
        send([0x80, line[s], 0])
        next = next.addingTimeInterval(0.125 * 0.5)
        RunLoop.current.run(until: next)
        step += 1
        if Date().timeIntervalSince(lastReport) >= 2 {
            lastReport = Date(); report(String(format: "busy t=%4.0fs", Date().timeIntervalSince(start))); _ = request(24, [])
            next = Date()
        }
    }
    _ = request(25, [0])   /* every stage back on */
    exit(0)
}
if let i = CommandLine.arguments.firstIndex(of: "watch") {
    /* Listen only: the slowest block of each 2 s while the user plays. */
    let secs = i + 1 < CommandLine.arguments.count ? Double(CommandLine.arguments[i + 1]) ?? 30 : 30
    _ = request(25, [0]); _ = request(24, [])
    let start = Date()
    while Date().timeIntervalSince(start) < secs {
        wait(2.0); report(String(format: "t=%4.0fs", Date().timeIntervalSince(start))); _ = request(24, [])
    }
    exit(0)
}
let masks = CommandLine.arguments.dropFirst().compactMap { UInt8($0) }
for mask in (masks.isEmpty ? [0] : masks) {
    _ = request(25, [mask]); wait(0.3)
    _ = request(24, []); wait(0.5); report("bypass \(mask) idle")
    _ = request(24, []); drums(2.0); report("bypass \(mask) 3 drums")
}
_ = request(25, [0])
