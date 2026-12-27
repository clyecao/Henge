// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import StikJIT

/// The debugger half of Built-in StikJIT (docs/06-built-in-jit.md).
///
/// A process cannot synchronously debug itself, so Henge starts this extension,
/// sends it its PID, the pairing file and henge-jit.js, and StikJIT attaches over
/// LocalDevVPN and services the script's trap requests until Henge detaches.
private enum HengeJITWork {
    /// One request at a time: enabling JIT holds this queue while the debugger is attached.
    static let queue = DispatchQueue(label: "com.henge.app.jit-helper")

    static func handle(_ request: HengeJITRequest) -> HengeJITRequest.Response {
        let manager = FileManager.default
        let root = manager.urls(for: .libraryDirectory, in: .userDomainMask)[0]
            .appendingPathComponent("StikJIT", isDirectory: true)
        let paths = DDIPaths.default(in: root)
        var configuration = StikJIT.Configuration.default
        /// Appended to the reply so Henge's log shows how the port was chosen.
        var portNote = ""

        do {
            try manager.createDirectory(at: root, withIntermediateDirectories: true)
            if request.operation == .resetDDI {
                try StikJIT.resetCachedDDI(at: paths)
                return .init(success: true, message: "Developer Disk Image cache reset.",
                             txmPresent: StikJIT.isTXMPresent)
            }

            guard let pairingData = request.pairingData, !pairingData.isEmpty else {
                throw NSError(domain: "HengeJITHelper", code: 1,
                              userInfo: [NSLocalizedDescriptionKey: "The pairing file was not provided."])
            }
            let pairingURL = root.appendingPathComponent("pairingFile-\(UUID().uuidString).plist")
            try pairingData.write(to: pairingURL, options: .atomic)
            defer { try? manager.removeItem(at: pairingURL) }
            if let port = findRSDPort(pairingFile: pairingURL, base: configuration, preferred: request.rsdPort) {
                configuration.rsdPort = port
                portNote = " [verified RemotePairing port: \(port)]"
            } else {
                portNote = " [no verified RemotePairing port, using StikJIT default]"
            }

            switch request.operation {
            case .prepare:
                let readiness = StikJIT.prepareDevice(
                    pairingFile: pairingURL, paths: paths, configuration: configuration,
                    progress: { NSLog("[HengeJIT] prepare: %@", String(describing: $0)) })
                switch readiness {
                case .ready(let security):
                    return .init(success: true,
                                 message: "LocalDevVPN is reachable and the Developer Disk Image is ready." + portNote,
                                 txmPresent: security.isTXMPresent)
                case .unreachable(let reason), .preparationFailed(let reason):
                    return .init(success: false, message: reason + portNote, txmPresent: StikJIT.isTXMPresent)
                @unknown default:
                    return .init(success: false, message: "StikJIT returned an unknown preparation state.",
                                 txmPresent: StikJIT.isTXMPresent)
                }
            case .enable:
                guard let targetPID = request.targetPID,
                      let scriptBase64 = request.scriptBase64, !scriptBase64.isEmpty else {
                    throw NSError(domain: "HengeJITHelper", code: 2,
                                  userInfo: [NSLocalizedDescriptionKey:
                                    "The target process or Henge's JIT script was not provided."])
                }
                try StikJIT.enableJIT(
                    targetPID: targetPID,
                    pairingFile: pairingURL,
                    ddiPaths: paths,
                    configuration: configuration,
                    script: .customBase64(scriptBase64),
                    forceScript: true,
                    preparationProgress: { NSLog("[HengeJIT] prepare: %@", String(describing: $0)) },
                    progress: { NSLog("[HengeJIT] %@", $0) })
                return .init(success: true, message: "Henge detached cleanly from its built-in JIT helper." + portNote,
                             txmPresent: StikJIT.isTXMPresent)
            case .resetDDI:
                preconditionFailure("Handled above")
            }
        } catch {
            return .init(success: false, message: error.localizedDescription + portNote,
                         txmPresent: StikJIT.isTXMPresent)
        }
    }

    private static let lastPortKey = "henge.lastRSDPort"

    /// A Bonjour reply may come from another Apple device. Only use a port after StikJIT
    /// answers on the local tunnel. A successful "not mounted" reply also verifies the service.
    private static func findRSDPort(pairingFile: URL, base: StikJIT.Configuration, preferred: UInt16?) -> UInt16? {
        var tried = Set<UInt16>()
        func works(_ port: UInt16) -> Bool {
            guard port != 0, tried.insert(port).inserted else { return false }
            var probe = base
            probe.rsdPort = port
            probe.connectionTimeout = 2
            guard (try? StikJIT.isDDIMounted(pairingFile: pairingFile, configuration: probe)) != nil else { return false }
            UserDefaults.standard.set(Int(port), forKey: lastPortKey)
            return true
        }
        if let preferred, works(preferred) { return preferred }
        if let last = UInt16(exactly: UserDefaults.standard.integer(forKey: lastPortKey)), works(last) { return last }

        let lookup = RSDPortResolver.resolve()
        NSLog("[HengeJIT] RemotePairing port: %@", lookup.detail)
        if let port = lookup.candidates.first(where: works) { return port }
        return RSDPortScanner.openPorts(host: base.deviceAddress).first(where: works)
    }
}

/// NSExtensionPrincipalClass (Info.plist). The request arrives as JSON in the
/// first input item; the response goes back as JSON in the item the request
/// completes with. Enable completes only once Henge's script has detached, so
/// the request, and this process, last as long as the debugger does.
@objc(HengeJITHelperHandler)
final class HengeJITHelperHandler: NSObject, NSExtensionRequestHandling {
    func beginRequest(with context: NSExtensionContext) {
        let info = (context.inputItems.first as? NSExtensionItem)?.userInfo
        let data = info?[HengeJITRequest.itemKey] as? Data
        HengeJITWork.queue.async {
            let response: HengeJITRequest.Response
            if let data, let request = try? JSONDecoder().decode(HengeJITRequest.self, from: data) {
                response = HengeJITWork.handle(request)
            } else {
                response = .init(success: false, message: "Henge's JIT helper received no request.",
                                 txmPresent: nil)
            }
            let item = NSExtensionItem()
            item.userInfo = [HengeJITRequest.Response.itemKey: (try? JSONEncoder().encode(response)) ?? Data()]
            context.completeRequest(returningItems: [item], completionHandler: nil)
        }
    }
}
