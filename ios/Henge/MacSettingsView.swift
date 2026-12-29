import SwiftUI

/// One Mac: what it has, and what can be done with it.
struct MacSettingsView: View {
    @ObservedObject private var machines = Machines.shared
    @Environment(\.dismiss) private var dismiss
    @State private var mac: VirtualMac
    @State private var confirmDelete = false
    @State private var movingExport = false
    @State private var growTo: Int?
    @State private var growthError: String?
    @State private var grewDisk = false
    @State private var askingAboutAccount = false
    @AppStorage("henge.cpus") private var cpus = 4

    init(mac: VirtualMac) { _mac = State(initialValue: mac) }

    private var accountSheet: some View {
        AccountCompatibilitySheet { save() }
    }

    var body: some View {
        ScrollView {
            VStack(spacing: 0) {
                DeskHeading("Name")
                TextField("Name", text: $mac.name)
                    .font(.system(size: 16))
                    .submitLabel(.done)
                    .padding(.horizontal, 17)
                    .padding(.vertical, 14)
                    .deskCard()
                    .onSubmit(save)

                DeskHeading("Memory")
                VStack(alignment: .leading, spacing: 12) {
                    HStack(alignment: .firstTextBaseline) {
                        Text("\(mac.ramMB / 1024) GB").font(.system(size: 26, weight: .bold))
                        Spacer()
                        Text(Entitlements.increasedMemory ? "Outside the app's limit once JIT is on" : "Used from free storage if needed")
                            .font(.system(size: 13)).foregroundStyle(Desk.dim).multilineTextAlignment(.trailing)
                    }
                    Stepper("Memory", value: Binding(get: { mac.ramMB / 1024 }, set: { mac.ramMB = $0 * 1024; save() }), in: Device.memoryChoices)
                        .font(.system(size: 16))
                    if let note = Device.memoryNote(mac.ramMB / 1024) {
                        Text(note).font(.system(size: 13)).foregroundStyle(Desk.dim)
                    }
                }
                .padding(17)
                .deskCard()

                DeskHeading("Processors")
                VStack(alignment: .leading, spacing: 8) {
                    Stepper(value: $cpus, in: 1...Device.maxCPUs) {
                        HStack {
                            Text("CPUs").font(.system(size: 16))
                            Spacer()
                            Text("\(cpus)").font(.system(size: 16, weight: .semibold))
                        }
                    }
                    Text("Up to one per core: this \(Device.name) has \(Device.coreDescription ?? "\(Device.maxCPUs) cores"). Applies the next time a Mac starts, and to every Mac.")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                }
                .padding(.horizontal, 17)
                .padding(.vertical, 10)
                .deskCard()

                hardwareSettings
                if mac.effectiveHardwareMode != .native {
                    DeskHeading("Apple Account")
                    VStack(alignment: .leading, spacing: 12) {
                        Toggle(isOn: Binding(get: { AccountCompatibility.isAccepted }, set: { wantsAccount in
                            if wantsAccount { askingAboutAccount = true } else { AccountCompatibility.isAccepted = false }
                        })) {
                            Text("Sign in to iCloud inside this Mac").font(.system(size: 16))
                        }
                        Text(AccountCompatibility.isAccepted
                             ? "On. Apple's account services see this Mac as a real Mac. May breach Apple's terms and put the account at risk."
                             : "Off. iCloud, the App Store and Family Sharing will not sign in from inside this Mac.")
                            .font(.system(size: 13)).foregroundStyle(Desk.dim)
                        if AccountCompatibility.isAccepted {
                            Text("Changes apply the next time this Mac starts.").font(.system(size: 13)).foregroundStyle(Desk.dim)
                        }
                    }
                    .padding(17)
                    .deskCard()
                }

                if Device.fittingScreen.height != 1080 {
                    DeskHeading("Screen")
                    VStack(alignment: .leading, spacing: 12) {
                        Picker("Screen", selection: Binding(get: {
                            if mac.isRetina { return "retina" }
                            if mac.screen.width == Device.performanceScreen.width,
                               mac.screen.height == Device.performanceScreen.height { return "performance" }
                            if mac.screen.width == 1920, mac.screen.height == 1080 { return "wide" }
                            return "fit"
                        }, set: { choice in
                            mac.retina = choice == "retina"
                            switch choice {
                            case "retina": break
                            case "performance": (mac.screenWidth, mac.screenHeight) = Device.performanceScreen
                            case "wide": (mac.screenWidth, mac.screenHeight) = (1920, 1080)
                            default: (mac.screenWidth, mac.screenHeight) = Device.fittingScreen
                            }
                            save()
                        })) {
                            if Device.isPad {
                                Text("Retina").tag("retina")
                                Text("Performance").tag("performance")
                            }
                            Text("Fit this \(Device.name)").tag("fit")
                            Text("16:9").tag("wide")
                        }
                        .pickerStyle(.segmented)
                        Text("\(mac.screen.width) × \(mac.screen.height). \(Device.isPad ? "Performance renders about 30% fewer pixels. " : "")Changes apply the next time this Mac starts.")
                            .font(.system(size: 13)).foregroundStyle(Desk.dim)
                    }
                    .padding(17)
                    .deskCard()
                }

                DeskHeading("Storage")
                VStack(spacing: 11) {
                    HStack {
                        Text("\(ByteText.string(UInt64(max(mac.bytesUsed, 0)))) used").font(.system(size: 16))
                        Spacer()
                        Text("of \(ByteText.string(UInt64(max(mac.diskBytes, 0))))").font(.system(size: 16)).foregroundStyle(Desk.dim)
                    }
                    DeskBar(fraction: Double(mac.bytesUsed) / Double(max(mac.diskBytes, 1)))
                    if machines.growing == mac.id {
                        HStack {
                            ProgressView()
                            Text("Making the disk larger… Keep Henge open.").font(.system(size: 15))
                        }
                    } else {
                        let sizes = DiskGrowth.choices(currentBytes: mac.diskBytes)
                        if !sizes.isEmpty {
                            Menu {
                                ForEach(sizes, id: \.self) { gb in Button("\(gb) GB") { growTo = gb } }
                            } label: {
                                Text("Make the Disk Larger…")
                                    .font(.system(size: 15, weight: .semibold)).foregroundStyle(Desk.accentLight)
                                    .frame(maxWidth: .infinity, alignment: .leading)
                            }
                            .disabled(machines.exporting != nil || machines.importing != nil)
                        }
                    }
                    Text("After making the disk larger, start the Mac and run this in its Terminal to use the new space:")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                    Text(DiskGrowth.guestCommand)
                        .font(.system(size: 12, design: .monospaced)).textSelection(.enabled)
                        .frame(maxWidth: .infinity, alignment: .leading)
                    Button("Copy Command") { UIPasteboard.general.string = DiskGrowth.guestCommand }
                        .font(.system(size: 14, weight: .semibold)).foregroundStyle(Desk.accentLight)
                }
                .padding(17)
                .deskCard()

                DeskHeading("Manage")
                manage
            }
            .padding(.horizontal, 16)
            .padding(.bottom, 24)
            .deskColumn()
        }
        .background(Desk.page)
        .navigationTitle(mac.name)
        .navigationBarTitleDisplayMode(.inline)
        .navigationBarBackButtonHidden(machines.growing != nil)
        .interactiveDismissDisabled(machines.growing != nil)
        .onDisappear(perform: save)
        .sheet(isPresented: $askingAboutAccount) { accountSheet }
        .fileMover(isPresented: $movingExport, file: machines.lastExport) { result in
            switch result {
            case .success: machines.lastExport = nil
            case .failure(let error): machines.lastError = error.localizedDescription
            }
        }
        .confirmationDialog("Make the disk \(growTo ?? 0) GB?", isPresented: Binding(get: { growTo != nil }, set: { if !$0 { growTo = nil } }), titleVisibility: .visible) {
            if let gb = growTo {
                Button("Make It Larger") {
                    growTo = nil
                    save()
                    Task {
                        do {
                            mac = try await machines.growDisk(mac, toGB: gb)
                            grewDisk = true
                        } catch {
                            growthError = error.localizedDescription
                            machines.lastError = error.localizedDescription
                        }
                    }
                }
            }
            Button("Cancel", role: .cancel) { growTo = nil }
        } message: {
            Text("Stop the Mac and back it up first. Disks can only grow. A successful resize discards the instant-resume save. Keep Henge open and leave free storage for moving the recovery partition. Then start the Mac and run: \(DiskGrowth.guestCommand)")
        }
        .alert("Could Not Make the Disk Larger", isPresented: Binding(get: { growthError != nil }, set: { if !$0 { growthError = nil } })) {
            Button("OK", role: .cancel) { growthError = nil }
        } message: {
            Text(growthError ?? "")
        }
        .alert("Disk Is Larger", isPresented: $grewDisk) {
            Button("Copy Command") { UIPasteboard.general.string = DiskGrowth.guestCommand }
            Button("Done", role: .cancel) { }
        } message: {
            Text("Start the Mac and run this in its Terminal to finish: \(DiskGrowth.guestCommand)")
        }
        .confirmationDialog("Delete \(mac.name)?", isPresented: $confirmDelete, titleVisibility: .visible) {
            Button("Delete", role: .destructive) {
                machines.delete(mac.id)
                dismiss()
            }
        } message: {
            Text("Its disk is removed from this \(Device.name).")
        }
    }

    @ViewBuilder private var hardwareSettings: some View {
        DeskHeading("Mac Hardware Identity")
        VStack(alignment: .leading, spacing: 12) {
            Picker("Mode", selection: Binding(get: { mac.effectiveHardwareMode }, set: { mode in
                mac.selectHardwareMode(mode)
                save()
            })) {
                Text("Native virtual hardware").tag(MacHardwareMode.native)
                Text("Automatic").tag(MacHardwareMode.automatic)
                Text("Report this \(Device.name)").tag(MacHardwareMode.host)
                Text("Custom").tag(MacHardwareMode.custom)
            }
            .pickerStyle(.menu)
            .frame(maxWidth: .infinity, alignment: .leading)
            Group {
                switch mac.effectiveHardwareMode {
                case .native:
                    Text("Uses the original VirtualMac2,1 hardware and leaves the firmware device tree unchanged. Recommended for macOS Sequoia or repeated startup failures. Apple Account compatibility is off in this mode.")
                case .automatic:
                    Text("Henge chooses a Mac profile from this virtual machine’s ECID.")
                case .host:
                    Text("Reports \(Device.marketingName) and its chip to macOS.")
                case .custom:
                    Text("Use the hardware details below. Switching modes keeps your custom values.")
                }
                Text("Changes apply at the next cold start. The disk and ECID stay the same.")
            }
            .font(.system(size: 13)).foregroundStyle(Desk.dim)
            if mac.effectiveHardwareMode == .host {
                Toggle("Also report a model identifier", isOn: Binding(
                    get: { mac.reportHostModelID ?? false },
                    set: { mac.reportHostModelID = $0; save() }))
                Text("Reports \(Device.snappedModelIdentifier(forOS: mac.osName)). This may affect how macOS detects hardware.")
                    .font(.system(size: 13)).foregroundStyle(Desk.dim)
            }
        }
        .padding(17)
        .deskCard()
        if mac.effectiveHardwareMode == .custom { customHardware }
    }

    private var customHardware: some View {
        VStack(alignment: .leading, spacing: 12) {
            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 8) {
                    ForEach(MacHardwareIdentity.presets) { preset in
                        let selected = mac.resolvedModelID == preset.modelID && mac.resolvedProductName == preset.productName
                        Button(preset.title) {
                            mac.hardwareProductName = preset.productName
                            mac.hardwareModelID = preset.modelID
                            mac.hardwareBoardID = preset.boardID
                            mac.hardwareChipName = preset.chipName
                            mac.hardwareMLB = MacHardwareIdentity.generateMLB(serial: mac.resolvedSerial, boardID: preset.boardID)
                            save()
                        }
                        .font(.system(size: 13, weight: .semibold))
                        .padding(.horizontal, 11)
                        .padding(.vertical, 6)
                        .background(selected ? Desk.accent : Desk.raised.opacity(0.6), in: Capsule())
                        .foregroundStyle(selected ? Color.white : Desk.text)
                    }
                }
            }

            identityField(title: "Model Name", text: Binding(
                get: { mac.hardwareProductName ?? MacHardwareIdentity.defaultProductName },
                set: { mac.hardwareProductName = String($0.prefix(23)); save() }), monospaced: false)

            HStack(spacing: 10) {
                identityField(title: "Model ID", text: Binding(
                    get: { mac.hardwareModelID ?? MacHardwareIdentity.defaultModelID },
                    set: { mac.hardwareModelID = String($0.prefix(13)); save() }), monospaced: true)
                identityField(title: "Board ID", text: Binding(
                    get: { mac.hardwareBoardID ?? MacHardwareIdentity.defaultBoardID },
                    set: { mac.hardwareBoardID = String($0.prefix(16)); save() }), monospaced: true)
            }

            identityField(title: "Processor / Chip", text: Binding(
                get: { mac.hardwareChipName ?? MacHardwareIdentity.defaultChipName },
                set: { mac.hardwareChipName = String($0.prefix(31)); save() }), monospaced: false)

            identityField(title: "Serial Number", text: Binding(
                get: { mac.hardwareSerial ?? mac.resolvedSerial },
                set: { mac.hardwareSerial = String($0.uppercased().prefix(20)); save() }), monospaced: true)

            identityField(title: "Board Serial (MLB)", text: Binding(
                get: { mac.hardwareMLB ?? mac.resolvedMLB },
                set: { mac.hardwareMLB = String($0.uppercased().prefix(24)); save() }), monospaced: true)

            identityField(title: "Ethernet MAC (en0)", text: Binding(
                get: { mac.hardwareMacAddress ?? mac.resolvedMacAddress },
                set: { mac.hardwareMacAddress = String($0.uppercased().prefix(17)); save() }), monospaced: true)

            HStack {
                Text("ECID (Boot Signature)").font(.system(size: 13)).foregroundStyle(Desk.dim)
                Spacer()
                Text(mac.formattedECID).font(.system(size: 13, design: .monospaced))
                    .foregroundStyle(Desk.text).textSelection(.enabled)
            }
            .padding(.top, 2)

            divider.padding(.vertical, 2)

            Button {
                UIImpactFeedbackGenerator(style: .medium).impactOccurred()
                mac.regenerateHardwareIdentity(resetECID: false)
                save()
            } label: {
                Label("Regenerate Serial, MLB & MAC", systemImage: "arrow.triangle.2.circlepath")
                    .font(.system(size: 15, weight: .semibold)).foregroundStyle(Desk.accentLight)
            }
        }
        .padding(17)
        .deskCard()
    }

    private var manage: some View {
        VStack(spacing: 0) {
            if let name = machines.exporting {
                VStack(alignment: .leading, spacing: 9) {
                    Text("Exporting \(name)… keep Henge open").font(.system(size: 15))
                    DeskBar(fraction: machines.exported)
                }
                .padding(17)
            } else {
                row("Export", symbol: "square.and.arrow.up", tint: Desk.accentLight) { machines.export(mac) }
            }
            if let folder = machines.lastExport {
                divider
                VStack(alignment: .leading, spacing: 8) {
                    Text("Saved in Files, under Henge, Exports, \(folder.lastPathComponent). Deleting Henge deletes it too, so move it somewhere else first.")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                    Button("Move Out of Henge…") { movingExport = true }
                        .font(.system(size: 15, weight: .semibold)).foregroundStyle(Desk.accentLight)
                }
                .padding(17)
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            divider
            row("Delete this Mac", symbol: nil, tint: Desk.bad) { confirmDelete = true }
        }
        .deskCard()
    }

    private func identityField(title: String, text: Binding<String>, monospaced: Bool) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            Text(title).font(.system(size: 12)).foregroundStyle(Desk.dim)
            TextField(title, text: text)
                .font(.system(size: 15, design: monospaced ? .monospaced : .default))
                .textInputAutocapitalization(.characters)
                .autocorrectionDisabled()
                .padding(.horizontal, 11)
                .padding(.vertical, 9)
                .background(Desk.raised.opacity(0.5), in: RoundedRectangle(cornerRadius: 9))
        }
    }

    private var divider: some View { Rectangle().fill(Desk.hairline).frame(height: 0.5) }

    private func row(_ title: String, symbol: String?, tint: Color, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack {
                Text(title).font(.system(size: 16)).foregroundStyle(tint)
                Spacer()
                if let symbol { Image(systemName: symbol).foregroundStyle(tint) }
            }
            .padding(.horizontal, 17)
            .padding(.vertical, 14)
            .contentShape(Rectangle())
        }
    }

    private func save() {
        if mac.name.isEmpty { mac.name = "Mac" }
        machines.update(mac)
    }
}
