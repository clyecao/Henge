// SPDX-License-Identifier: GPL-2.0-or-later
import Darwin
import Dispatch
import Foundation

/// The caller keeps the native log descriptor open for the process lifetime.
final class NativeLogReader {
    private let source: DispatchSourceFileSystemObject
    private let fd: Int32
    private let onLine: (String) -> Void
    private var buffer = [UInt8](repeating: 0, count: 16 * 1024)
    private var partial = Data()

    init(fileDescriptor: Int32, onLine: @escaping (String) -> Void) {
        fd = fileDescriptor
        self.onLine = onLine
        let queue = DispatchQueue(label: "com.henge.log.reader", qos: .utility)
        source = DispatchSource.makeFileSystemObjectSource(
            fileDescriptor: fileDescriptor, eventMask: [.write, .extend], queue: queue)
        // The first drain covers writes before registration. Subsequent notifications
        // may coalesce, so each handler reads through the current end of the file.
        source.setRegistrationHandler { [weak self] in self?.drain() }
        source.setEventHandler { [weak self] in self?.drain() }
        source.activate()
    }

    deinit { source.cancel() }

    private func drain() {
        while true {
            let n = buffer.withUnsafeMutableBytes { read(fd, $0.baseAddress, $0.count) }
            if n < 0 && errno == EINTR { continue }
            guard n > 0 else { return }

            // Scan only the new bytes. A line or even a UTF-8 character can span reads.
            var start = 0
            for end in 0..<n where buffer[end] == 0x0a {
                partial.append(contentsOf: buffer[start..<end])
                if let line = String(data: partial, encoding: .utf8) { onLine(line) }
                partial.removeAll(keepingCapacity: true)
                start = end + 1
            }
            partial.append(contentsOf: buffer[start..<n])
        }
    }
}
