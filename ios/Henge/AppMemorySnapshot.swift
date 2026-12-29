import Foundation

/// What the system charges to Henge and how much more it currently allows.
struct AppMemorySnapshot {
    let used: UInt64?
    let available: UInt64

    // At zero headroom the process may already be over its limit.
    var estimatedLimit: UInt64? {
        guard let used, available > 0 else { return nil }
        let (limit, overflow) = used.addingReportingOverflow(available)
        return overflow ? nil : limit
    }

    static func display(_ bytes: UInt64?) -> String {
        guard let bytes else { return "—" }
        let gib = Double(bytes) / 1_073_741_824
        if gib > 0 && gib < 0.01 { return "<0.01 GiB" }
        return String(format: "%.2f GiB", gib)
    }
}
