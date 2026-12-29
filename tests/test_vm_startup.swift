import Foundation

// Minimal host services used by VirtualMac when built outside the iOS app.
enum Device {
    static let isPad = true
    static let retinaScreen = (width: 2732, height: 2048)
    static let marketingName = "Test iPad"
    static let chipName: String? = "Apple M2"
    static func snappedModelIdentifier(forOS osName: String?) -> String { "iPad14,6" }
}

enum Machines {
    static func directory(for id: UUID) -> URL {
        FileManager.default.temporaryDirectory.appendingPathComponent(id.uuidString)
    }
}

@main
struct TestVMStartup {
    static func main() throws {
        var guest = VirtualMac(name: "Test", ecid: 42, seed: 0, ramMB: 4096, diskBytes: 1 << 35)
        let encoder = JSONEncoder(), decoder = JSONDecoder()
        guest.osName = "macOS Sequoia 15.6.1"
        var mac = try decoder.decode(VirtualMac.self, from: encoder.encode(guest))
        precondition(mac.hardwareMode == nil && mac.effectiveHardwareMode == .native)
        precondition(mac.resolvedSerial.isEmpty && mac.resolvedMLB.isEmpty && mac.resolvedMacAddress.isEmpty)
        mac.osName = nil
        precondition(mac.effectiveHardwareMode == .native)
        mac.osName = "macOS 26.6.2"
        precondition(mac.effectiveHardwareMode == .automatic)
        mac.hardwareSerial = "C02ABC1234"
        precondition(mac.effectiveHardwareMode == .custom)
        mac.reportHostIdentity = true
        precondition(mac.effectiveHardwareMode == .host)
        mac.selectHardwareMode(.custom)
        let key = mac.hardwareResumeKey
        precondition(mac.resolvedSerial == "C02ABC1234" && !mac.resolvedMLB.isEmpty && !mac.resolvedMacAddress.isEmpty)
        mac.selectHardwareMode(.native)
        precondition(mac.hardwareResumeKey != key)
        mac = try decoder.decode(VirtualMac.self, from: encoder.encode(mac))
        precondition(mac.effectiveHardwareMode == .native && mac.ecid == guest.ecid && mac.disk == guest.disk)
        mac.selectHardwareMode(.automatic)
        mac.selectHardwareMode(.host)
        mac.selectHardwareMode(.custom)
        precondition(mac.hardwareResumeKey == key)
        mac.hardwareBoardID = "TEST"
        precondition(mac.hardwareResumeKey != key)

        var guardState = GuestRestartGuard()
        for t in 0...10 { precondition(guardState.shouldRestart(afterPanic: false, at: Double(t))) }
        precondition(guardState.shouldRestart(afterPanic: true, at: 12))
        precondition(guardState.shouldRestart(afterPanic: true, at: 18))
        precondition(!guardState.shouldRestart(afterPanic: true, at: 24) && guardState.blocked)
        guardState = GuestRestartGuard() // manual Start
        precondition(!guardState.blocked)
        precondition(guardState.shouldRestart(afterPanic: true, at: 25))
        precondition(guardState.shouldRestart(afterPanic: true, at: 26))
        precondition(guardState.shouldRestart(afterPanic: false, at: 27))
        precondition(guardState.shouldRestart(afterPanic: true, at: 28))
        precondition(guardState.shouldRestart(afterPanic: true, at: 30))
        precondition(guardState.shouldRestart(afterPanic: true, at: 89))
        precondition(!guardState.shouldRestart(afterPanic: true, at: 90))
        print("VM startup: hardware settings and panic restart guard passed")
    }
}
