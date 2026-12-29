import Foundation

@main
struct AppMemoryTests {
    static func main() {
        let mib: UInt64 = 1 << 20
        let limit = 16_384 * mib
        let beforeJIT = AppMemorySnapshot(used: 68 * mib, available: limit - 68 * mib)
        let afterJIT = AppMemorySnapshot(used: 1_581 * mib, available: limit - 1_581 * mib)
        precondition(beforeJIT.estimatedLimit == limit && afterJIT.estimatedLimit == limit)
        precondition(AppMemorySnapshot.display(15_709 * mib) == "15.34 GiB")
        precondition(AppMemorySnapshot.display(beforeJIT.estimatedLimit) == "16.00 GiB")
        precondition(AppMemorySnapshot.display(beforeJIT.used) == "0.07 GiB")
        precondition(AppMemorySnapshot.display(beforeJIT.available) == "15.93 GiB")
        precondition(AppMemorySnapshot.display(4 * mib) == "<0.01 GiB")

        let reduced = AppMemorySnapshot(used: mib, available: 2 * mib)
        precondition(reduced.estimatedLimit == 3 * mib)
        let unknown = AppMemorySnapshot(used: nil, available: mib)
        precondition(unknown.estimatedLimit == nil && AppMemorySnapshot.display(unknown.used) == "—")
        let exhausted = AppMemorySnapshot(used: limit, available: 0)
        precondition(exhausted.estimatedLimit == nil && AppMemorySnapshot.display(exhausted.available) == "0.00 GiB")
        precondition(AppMemorySnapshot(used: .max, available: 1).estimatedLimit == nil)
        print("App memory: GiB formatting, changing limits and unavailable readings passed")
    }
}
