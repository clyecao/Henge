import Foundation

/// One per open Mac. The engine reports both clean and panic resets as restarts.
struct GuestRestartGuard {
    private var panicTimes: [TimeInterval] = []

    var blocked: Bool { panicTimes.count >= 3 }

    mutating func shouldRestart(afterPanic: Bool, at now: TimeInterval) -> Bool {
        guard afterPanic else {
            panicTimes.removeAll()
            return true
        }
        panicTimes.removeAll { now - $0 > 60 }
        panicTimes.append(now)
        return !blocked
    }
}
