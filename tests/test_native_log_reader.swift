// SPDX-License-Identifier: GPL-2.0-or-later
import Darwin
import Dispatch
import Foundation

@main
enum NativeLogReaderTest {
    static func main() throws {
        let url = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        try Data("first\npartial".utf8).write(to: url)
        defer { try? FileManager.default.removeItem(at: url) }
        let writer = try FileHandle(forWritingTo: url)
        try writer.seekToEnd()
        let fd = open(url.path, O_RDONLY)
        precondition(fd >= 0)
        let signal = DispatchSemaphore(value: 0)
        let longLine = String(repeating: "z", count: 40000)
        let expected = ["first", "partial line", "", longLine, "完成", "last"]
        var index = 0
        let reader = NativeLogReader(fileDescriptor: fd) { line in
            precondition(index < expected.count && line == expected[index])
            index += 1
            signal.signal()
        }
        func waitForLine() {
            precondition(signal.wait(timeout: .now() + 5) == .success, "missing native log line")
        }
        try withExtendedLifetime(reader) {
            waitForLine()
            let utf8 = Data("完成\n".utf8)
            try writer.write(contentsOf: Data(" line\n\n\(longLine)\n".utf8) + utf8.prefix(1))
            for _ in 0..<3 { waitForLine() }
            try writer.write(contentsOf: utf8.dropFirst())
            waitForLine()
            try writer.write(contentsOf: Data("last\n".utf8))
            waitForLine()
        }
        print("Native log reader: registration, split UTF-8, bursts and long lines passed")
    }
}
