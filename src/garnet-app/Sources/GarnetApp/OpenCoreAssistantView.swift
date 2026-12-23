import SwiftUI
import AppKit
import UniformTypeIdentifiers
#if canImport(GarnetCore)
import GarnetCore
#endif

struct OpenCoreAssistantView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var exportStatus: String = ""
    @State private var exportFailed: Bool = false
    @State private var copiedBanner: String?
    @State private var showConfigureDetails: Bool = false
    @State private var showModifiedFiles: Bool = false
    @State private var showPassedFindings: Bool = false
    @State private var showAdvancedDisplay: Bool = false
    @State private var showExperimentalPower: Bool = false
    @State private var showManualSetup: Bool = false

    var body: some View {
        VStack(spacing: 0) {
            VStack(alignment: .leading, spacing: 4) {
                Text("OpenCore")
                    .font(.title2).bold()
                Text("Mount your EFI partition, configure boot settings, and adjust display or power options.")
                    .font(.subheadline)
                    .foregroundColor(.secondary)
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 20)
            .padding(.vertical, 14)
            Divider()

            Form {
                Section("1. EFI Partition") {
                    if model.efiPartitions.isEmpty {
                        HStack {
                            Text("No EFI partitions detected.")
                                .font(.caption)
                                .foregroundColor(.secondary)
                            Spacer()
                            Button {
                                model.refreshEFIPartitions()
                            } label: {
                                Label("Refresh", systemImage: "arrow.clockwise")
                            }
                        }
                    } else {
                        Picker("Target EFI", selection: $model.selectedEFIDeviceID) {
                            ForEach(model.efiPartitions) { part in
                                Text(part.displayLabel).tag(part.deviceIdentifier)
                            }
                        }

                        HStack(spacing: 10) {
                            if let part = model.selectedEFIPartition {
                                if part.isMounted {
                                    Button {
                                        model.unmountSelectedEFI()
                                    } label: {
                                        Label("Unmount EFI", systemImage: "eject")
                                    }
                                    .disabled(model.isMountingEFI)

                                    if let mp = part.mountPoint {
                                        Button {
                                            NSWorkspace.shared.open(URL(fileURLWithPath: mp))
                                        } label: {
                                            Label("Open in Finder", systemImage: "folder")
                                        }
                                    }
                                } else {
                                    Button {
                                        model.mountSelectedEFI()
                                    } label: {
                                        Label("Mount EFI", systemImage: "externaldrive.badge.plus")
                                    }
                                    .buttonStyle(.borderedProminent)
                                    .disabled(model.isMountingEFI)
                                }
                            }

                            Button {
                                model.refreshEFIPartitions()
                            } label: {
                                Label("Refresh", systemImage: "arrow.clockwise")
                            }
                            .disabled(model.isMountingEFI)

                            Spacer()
                        }
                    }

                    if let activeURL = model.activeOpenCoreConfigURL {
                        Label("Config ready: \(activeURL.path)", systemImage: "checkmark.circle.fill")
                            .font(.caption)
                            .foregroundColor(.green)
                    }
                    if !model.efiStatusMessage.isEmpty {
                        Text(model.efiStatusMessage)
                            .font(.caption)
                            .foregroundColor(model.efiStatusFailed ? .red : .secondary)
                    }
                }

                Section("2. Boot Configuration") {
                    Picker("BAR Mode", selection: Binding(
                        get: { model.selectedOCMode },
                        set: { newValue in
                            model.selectedOCMode = newValue
                            model.markOCModeEditedByUser()
                        }
                    )) {
                        Text(OpenCoreMode.full.displayName).tag(OpenCoreMode.full)
                        Text(OpenCoreMode.modeSmall.displayName).tag(OpenCoreMode.modeSmall)
                    }
                    .pickerStyle(.segmented)

                    Picker("AMFI Mode", selection: Binding(
                        get: { model.selectedAMFIMode },
                        set: { newValue in
                            model.selectedAMFIMode = newValue
                            model.markAMFIModeEditedByUser()
                        }
                    )) {
                        Text(OpenCoreAMFIMode.anchor.displayName).tag(OpenCoreAMFIMode.anchor)
                        Text(OpenCoreAMFIMode.legacy.displayName).tag(OpenCoreAMFIMode.legacy)
                    }
                    .pickerStyle(.segmented)

                    if !model.amfiRecommendationNote.isEmpty {
                        let noteIsWarning = model.amfiRecommendationNote.contains("older than required")
                            || model.amfiRecommendationNote.contains("missing a valid")
                            || model.amfiRecommendationNote.contains("Advisory:")
                        Text(model.amfiRecommendationNote)
                            .font(.caption)
                            .foregroundColor(noteIsWarning ? .orange : (model.selectedAMFIMode == .anchor ? .green : .secondary))
                    }

                    Picker("Install Mode", selection: Binding(
                        get: { model.selectedInstallMode },
                        set: { model.setInstallModeByUser($0) }
                    )) {
                        Text("AuxKC").tag(OpenCoreInstallMode.auxkc)
                        Text("Full SIP (BootKC)").tag(OpenCoreInstallMode.bootkc)
                    }
                    .pickerStyle(.segmented)

                    Text(
                        model.selectedInstallMode == .bootkc
                            ? "Stages Garnet kexts into your EFI so macOS runs with full SIP enabled. Requires AMFIAnchor and Lilu 1.7.2 or newer."
                            : "Keeps Garnet kexts in macOS extensions with a sealed system volume and partial SIP."
                    )
                    .font(.caption)
                    .foregroundColor(.secondary)

                    let showBootKCSelfLockoutWarning = OpenCoreValidator.shouldWarnBootKCSelfLockout(
                        installMode: model.selectedInstallMode,
                        bundleState: model.installedBundleState,
                        sip: model.preflight?.sip
                    )

                    if showBootKCSelfLockoutWarning {
                        VStack(alignment: .leading, spacing: 4) {
                            Label("Install Driver Files Before Locking Full SIP", systemImage: "exclamationmark.triangle.fill")
                                .font(.caption).bold()
                                .foregroundColor(.orange)
                            Text("Your macOS graphics bundle is missing or outdated. Install it on the Install tab first, or keep filesystem protection unlocked below until installation completes.")
                                .font(.caption)
                                .foregroundColor(.secondary)
                        }
                        .padding(8)
                        .background(Color.orange.opacity(0.1))
                        .cornerRadius(6)
                    }

                    if model.selectedInstallMode == .bootkc {
                        Toggle("Keep filesystem protection unlocked until driver install completes", isOn: Binding(
                            get: { model.keepFsSipUnlockedInBootKC },
                            set: { newValue in
                                model.keepFsSipUnlockedInBootKC = newValue
                                model.markKeepFsSipEditedByUser()
                            }
                        ))
                    }

                    let sipSummary = model.selectedInstallMode == .bootkc
                        ? (model.keepFsSipUnlockedInBootKC ? "Filesystem protection unlocked temporarily" : "Full SIP enabled")
                        : "Partial SIP (SSV sealed)"
                    let amfiSummary = model.selectedAMFIMode == .anchor ? "AMFI enabled" : "AMFI disabled"
                    Text("Security: \(sipSummary) · \(amfiSummary) · SecureBootModel kept")
                        .font(.caption)
                        .foregroundColor(.secondary)

                    let bootKCRequiresAnchor = (model.selectedInstallMode == .bootkc && model.selectedAMFIMode == .legacy)
                    let needsPayloadForConfigure = (model.selectedOCMode == .full || model.selectedInstallMode == .bootkc) && model.payloadURL == nil
                    let configureBlocked = needsPayloadForConfigure || bootKCRequiresAnchor

                    if bootKCRequiresAnchor {
                        VStack(alignment: .leading, spacing: 6) {
                            Label("Full SIP (BootKC) Requires AMFIAnchor", systemImage: "xmark.octagon.fill")
                                .font(.caption).bold()
                                .foregroundColor(.red)
                            Text("Full SIP cannot be paired with Legacy AMFI mode. Switch AMFI Mode to AMFIAnchor (with Lilu 1.7.2 or newer), or choose AuxKC mode.")
                                .font(.caption)
                                .foregroundColor(.secondary)
                            Button("Switch to AMFIAnchor") {
                                model.selectedAMFIMode = .anchor
                                model.markAMFIModeEditedByUser()
                            }
                            .controlSize(.small)
                        }
                        .padding(8)
                        .background(Color.red.opacity(0.1))
                        .cornerRadius(6)
                    }

                    HStack(spacing: 10) {
                        Button {
                            applyConfigurationToActiveOrPick()
                        } label: {
                            Label(
                                model.activeOpenCoreConfigURL != nil ? "Apply to Mounted Config" : "Configure OpenCore…",
                                systemImage: "slider.horizontal.3"
                            )
                        }
                        .buttonStyle(.borderedProminent)
                        .disabled(configureBlocked)

                        if model.activeOpenCoreConfigURL != nil {
                            Button {
                                pickAndConfigureOpenCore()
                            } label: {
                                Label("Choose Other…", systemImage: "doc")
                            }
                            .disabled(configureBlocked)
                        }

                        Spacer()

                        Button(role: .destructive) {
                            pickAndRestoreOpenCore()
                        } label: {
                            Label("Restore OpenCore…", systemImage: "arrow.uturn.backward.circle")
                        }
                    }

                    if let res = model.ocConfigureResult {
                        VStack(alignment: .leading, spacing: 6) {
                            Label(
                                "Updated \(URL(fileURLWithPath: res.configPath).lastPathComponent) (\(res.mode.displayName), \(res.installMode == .bootkc ? "Full SIP BootKC" : "AuxKC")). Reboot to apply.",
                                systemImage: "checkmark.circle.fill"
                            )
                            .font(.caption)
                            .foregroundColor(.green)

                            DisclosureGroup("Modified Files & Backups", isExpanded: $showModifiedFiles) {
                                VStack(alignment: .leading, spacing: 3) {
                                    Text("Config: \(res.configPath)")
                                    Text("Backup: \(res.backupPath)")
                                    if let base = res.baselineBackupPath {
                                        Text("Baseline backup: \(base)")
                                    }
                                    if let kextPath = res.kextInstalledPath {
                                        Text("PCI BAR compat kext: \(kextPath)")
                                    }
                                    if let gPath = res.bootKCGarnetInstalledPath {
                                        Text("BootKC Garnet.kext: \(gPath)")
                                    }
                                    if let hPath = res.bootKCHdauInstalledPath {
                                        Text("BootKC GarnetHDAU.kext: \(hPath)")
                                    }
                                    if let aPath = res.bootKCAccelInstalledPath {
                                        Text("BootKC GarnetAccel.kext: \(aPath)")
                                    }
                                    if let sPath = res.smcGarnetInstalledPath {
                                        Text("SMC sensor kext: \(sPath)")
                                    }
                                    if let recPath = res.recoverToolInstalledPath {
                                        Text("Recovery tool: \(recPath)")
                                    }
                                    if let injPath = res.anchorInjectorInstalledPath {
                                        Text("Trust anchor injector: \(injPath)")
                                    }
                                }
                                .font(.system(.caption, design: .monospaced))
                                .foregroundColor(.secondary)
                                .textSelection(.enabled)
                                .padding(.top, 2)
                            }
                            .font(.caption)
                        }
                    }

                    if let rest = model.ocRestoreResult {
                        VStack(alignment: .leading, spacing: 4) {
                            Label("Restored \(URL(fileURLWithPath: rest.configPath).lastPathComponent)", systemImage: "arrow.uturn.backward.circle.fill")
                                .font(.caption)
                                .foregroundColor(.green)
                            if let src = rest.restoredFromBackupPath {
                                Text("Restored from baseline backup: \(src)")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            } else {
                                Text("Removed Garnet entries in place (no baseline backup found).")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                            Text("Pre-restore backup: \(rest.preRestoreBackupPath)")
                                .font(.caption)
                                .foregroundColor(.secondary)
                            if !rest.disabledKexts.isEmpty {
                                Text("Disabled because their files are missing from EFI/OC/Kexts: \(rest.disabledKexts.joined(separator: ", "))")
                                    .font(.caption)
                                    .foregroundColor(.orange)
                            }
                            if !rest.removedArtifacts.isEmpty {
                                Text("Removed \(rest.removedArtifacts.count) Garnet EFI file(s).")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                        }
                    }

                    if let ocErr = model.ocError {
                        Text(ocErr)
                            .font(.caption)
                            .foregroundColor(.red)
                    }

                    if let rep = model.ocReport {
                        validationReportView(rep)
                    }

                    DisclosureGroup("What Configure & Restore Change (and Emergency Recovery)", isExpanded: $showConfigureDetails) {
                        VStack(alignment: .leading, spacing: 8) {
                            Text(
                                model.selectedInstallMode == .bootkc
                                    ? "Configure saves a one-time baseline backup (config.plist.garnet-pre-garnet), stages verified BootKC Garnet, GarnetHDAU, and GarnetAccel kexts, GarnetPCIBarCompat.kext (Full-BAR), optional SMCGarnetGPU.kext (when Lilu and VirtualSMC are enabled), GarnetRecover.efi, and GarnetAnchorInjector.kext (AMFIAnchor mode). Restore removes Garnet kexts without touching Lilu or AMFIAnchor, then restores your baseline backup or strips Garnet entries."
                                    : "Configure saves a one-time baseline backup (config.plist.garnet-pre-garnet), installs GarnetPCIBarCompat.kext (Full-BAR), optional SMCGarnetGPU.kext (when Lilu and VirtualSMC are enabled), GarnetRecover.efi, and GarnetAnchorInjector.kext (AMFIAnchor mode). Restore reverts to your baseline backup or strips Garnet entries."
                            )
                            Text("Boot watchdog: after two consecutive incomplete boots, Garnet automatically pauses GPU acceleration on the third boot so macOS reaches a safe desktop. Reset it on the Status tab or run sudo garnetctl watchdog reset, then reboot.")
                            Text("OpenCore recovery tool: pick GarnetRecover.efi [2] Safe Boot & Uninstall Garnet in the OpenCore boot picker to restore your validated pre-Garnet config backup on the booted EFI.")
                        }
                        .font(.caption)
                        .foregroundColor(.secondary)
                        .padding(.top, 4)
                    }
                    .font(.caption)
                }

                BootKCMigrationSectionView(model: model)

                Section("3. Display Settings") {
                    VStack(alignment: .leading, spacing: 4) {
                        Toggle("Automatic Multi-Display (DP & HDMI)", isOn: Binding(
                            get: { model.multiDisplayEnabled },
                            set: { newValue in
                                toggleMultiDisplayOneClick(enabled: newValue)
                            }
                        ))
                        Text("Supports up to 4 displays with independent refresh rates, HiDPI, and HDR. Saves to config.plist immediately; reboot to apply.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    if let st = model.runtimeStatus {
                        HStack(spacing: 8) {
                            Text("Connected Displays:")
                                .font(.caption).bold()
                            Text(st.multiDisplay.summary)
                                .font(.caption)
                                .foregroundColor(multiDisplayBadgeColor(st.multiDisplay.badge))
                        }
                    }

                    if let res = model.multiDisplayToggleResult {
                        VStack(alignment: .leading, spacing: 4) {
                            Label(
                                "Reboot required. Multi-Display is now \(res.enabled ? "enabled" : "disabled") in \(URL(fileURLWithPath: res.configPath).lastPathComponent).",
                                systemImage: "arrow.triangle.2.circlepath.circle.fill"
                            )
                            .font(.caption)
                            .foregroundColor(.orange)
                            Text("Backup: \(res.backupPath)")
                                .font(.caption)
                                .foregroundColor(.secondary)
                            if !res.removedLegacyTokens.isEmpty {
                                Text("Cleaned old boot-args: \(res.removedLegacyTokens.joined(separator: " "))")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                        }
                        .padding(8)
                        .background(Color.orange.opacity(0.10))
                        .cornerRadius(6)
                    }

                    if let err = model.multiDisplayToggleError {
                        Text(err)
                            .font(.caption)
                            .foregroundColor(.red)
                    }

                    Divider()

                    VStack(alignment: .leading, spacing: 2) {
                        Toggle("HDR10 & 10-bit Color", isOn: Binding(
                            get: { model.displayOptions.hdrEnabled },
                            set: { newValue in
                                model.displayOptions.hdrEnabled = newValue
                                if newValue && model.displayOptions.linkBpcCap < 10 {
                                    model.displayOptions.linkBpcCap = 10
                                }
                                model.markDisplayOptionsEdited()
                            }
                        ))
                        Text("Enables 10-bit HDR10 output and the macOS High Dynamic Range toggle in System Settings.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    VStack(alignment: .leading, spacing: 6) {
                        HStack {
                            Text("HDR SDR Reference White")
                            Spacer()
                            Text(model.displayOptions.hdrRefWhiteNits == 0
                                 ? "Auto (203 nits)"
                                 : "\(model.displayOptions.hdrRefWhiteNits) nits")
                                .font(.caption)
                                .foregroundColor(.secondary)
                        }

                        HStack(spacing: 6) {
                            ForEach([0, 250, 300, 350, 400, 500], id: \.self) { preset in
                                Button(preset == 0 ? "Auto (203)" : "\(preset)") {
                                    model.displayOptions.hdrRefWhiteNits = preset
                                    model.markDisplayOptionsEdited()
                                }
                                .buttonStyle(.bordered)
                                .tint(model.displayOptions.hdrRefWhiteNits == preset ? .accentColor : .secondary)
                                .controlSize(.small)
                            }
                            Spacer()
                            Button("Apply Live") {
                                model.applyHdrRefWhiteLive(nits: model.displayOptions.hdrRefWhiteNits)
                            }
                            .buttonStyle(.bordered)
                            .controlSize(.small)
                            .disabled(model.isBusy)
                        }

                        Slider(
                            value: Binding<Double>(
                                get: {
                                    let cur = model.displayOptions.hdrRefWhiteNits
                                    return Double(cur == 0 ? GarnetHdrRefWhiteControl.defaultNits : cur)
                                },
                                set: { raw in
                                    let snapped = Int((raw / 5.0).rounded()) * 5
                                    let normalized = (abs(snapped - GarnetHdrRefWhiteControl.defaultNits) <= 3)
                                        ? 0
                                        : GarnetHdrRefWhiteControl.normalizeBootArgNits(snapped)
                                    model.displayOptions.hdrRefWhiteNits = normalized
                                    model.markDisplayOptionsEdited()
                                }
                            ),
                            in: Double(GarnetHdrRefWhiteControl.minNits)...Double(GarnetHdrRefWhiteControl.maxNits),
                            step: 5
                        )

                        Text("Sets SDR desktop white luminance in HDR10 mode with a soft highlight roll-off to panel peak. Auto (203 nits) uses hardware bypass.")
                            .font(.caption)
                            .foregroundColor(.secondary)

                        if let liveMsg = model.hdrRefWhiteLiveMessage {
                            Text(liveMsg)
                                .font(.caption)
                                .foregroundColor(.green)
                        }
                        if let liveErr = model.hdrRefWhiteLiveError {
                            Text(liveErr)
                                .font(.caption)
                                .foregroundColor(.red)
                        }
                    }

                    Picker("Adaptive Sync (VRR)", selection: Binding(
                        get: { model.displayOptions.vrrMode },
                        set: { newValue in
                            model.displayOptions.vrrMode = newValue
                            model.markDisplayOptionsEdited()
                        }
                    )) {
                        Text("Off").tag(0)
                        Text("Standby").tag(1)
                        Text("Force Active").tag(2)
                    }
                    .pickerStyle(.segmented)

                    DisclosureGroup("Advanced Display Options", isExpanded: $showAdvancedDisplay) {
                        VStack(alignment: .leading, spacing: 10) {
                            Picker("Color Depth Cap", selection: Binding(
                                get: { model.displayOptions.linkBpcCap },
                                set: { newValue in
                                    model.displayOptions.linkBpcCap = newValue
                                    if newValue < 10 {
                                        model.displayOptions.hdrEnabled = false
                                    }
                                    model.markDisplayOptionsEdited()
                                }
                            )) {
                                Text("8-bit (SDR)").tag(8)
                                Text("10-bit (Default)").tag(10)
                                Text("12-bit").tag(12)
                            }
                            .pickerStyle(.segmented)

                            VStack(alignment: .leading, spacing: 2) {
                                Toggle("High-Refresh Mode Synthesis", isOn: Binding(
                                    get: { model.displayOptions.highRefreshSynth },
                                    set: { newValue in
                                        model.displayOptions.highRefreshSynth = newValue
                                        model.markDisplayOptionsEdited()
                                    }
                                ))
                                Text("Adds safe high-refresh steps (such as 120, 144, 165, and 240 Hz) within your cable bandwidth.")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }

                            VStack(alignment: .leading, spacing: 2) {
                                Toggle("HiDPI Scaled Resolutions", isOn: Binding(
                                    get: { model.displayOptions.hidpiScaler },
                                    set: { newValue in
                                        model.displayOptions.hidpiScaler = newValue
                                        model.markDisplayOptionsEdited()
                                    }
                                ))
                                Text("Enables Retina-style scaled resolutions on primary and secondary monitors.")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }

                            VStack(alignment: .leading, spacing: 2) {
                                Toggle("DisplayPort 2.1 UHBR", isOn: Binding(
                                    get: { model.displayOptions.dpUhbr },
                                    set: { newValue in
                                        model.displayOptions.dpUhbr = newValue
                                        model.markDisplayOptionsEdited()
                                    }
                                ))
                                Text("Allows ultra-high-bandwidth DisplayPort 2.1 link rates for 4K 240 Hz without compression.")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }

                            VStack(alignment: .leading, spacing: 2) {
                                Toggle("HDMI 2.1 FRL", isOn: Binding(
                                    get: { model.displayOptions.hdmiFrlOptIn },
                                    set: { newValue in
                                        model.displayOptions.hdmiFrlOptIn = newValue
                                        model.markDisplayOptionsEdited()
                                    }
                                ))
                                Text("Enables high-bandwidth HDMI 2.1 modes (such as 4K 120 Hz and above) on compatible displays. Turn off to fall back to HDMI 2.0.")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }

                            VStack(alignment: .leading, spacing: 4) {
                                Picker("HDR10 Brightness Slider Bridge", selection: Binding(
                                    get: { model.displayOptions.hdrSliderMode },
                                    set: { newValue in
                                        model.displayOptions.hdrSliderMode = newValue
                                        model.markDisplayOptionsEdited()
                                    }
                                )) {
                                    Text("Off").tag(0)
                                    Text("Auto (Locked)").tag(1)
                                    Text("Force in HDR10").tag(2)
                                }
                                .pickerStyle(.segmented)
                                Text("Auto maps the macOS brightness slider to HDR SDR reference white only when a monitor locks DDC/CI brightness in HDR10. Force bridges it in HDR10 even on unlocked monitors, while keeping SDR physical backlight isolated.")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                        }
                        .padding(.top, 6)
                    }

                    HStack(spacing: 10) {
                        Button {
                            applyDisplayOptionsToActiveOrPick()
                        } label: {
                            Label(
                                model.activeOpenCoreConfigURL != nil ? "Save Display Settings" : "Save Display Settings…",
                                systemImage: "display.2"
                            )
                        }
                        .buttonStyle(.borderedProminent)

                        if model.displayOptionsEditedByUser {
                            Text("Unsaved changes. Save Display Settings, then reboot.")
                                .font(.caption)
                                .foregroundColor(.orange)
                        } else if let res = model.displayOptionsUpdateResult {
                            Text("Saved to \(URL(fileURLWithPath: res.configPath).lastPathComponent). Reboot to apply.")
                                .font(.caption)
                                .foregroundColor(.green)
                        }
                        Spacer()
                    }

                    if let dispErr = model.displayOptionsUpdateError {
                        Text(dispErr)
                            .font(.caption)
                            .foregroundColor(.red)
                    }

                    Text("Only updates display boot options in config.plist with a backup. Choose resolution, refresh rate, and HDR in System Settings > Displays.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                Section("4. Power Saving") {
                    VStack(alignment: .leading, spacing: 2) {
                        Toggle("Idle GPU Sleep (GFXOFF)", isOn: Binding(
                            get: { model.powerOptions.idleGpuSleep },
                            set: { newValue in
                                model.powerOptions.idleGpuSleep = newValue
                                model.markPowerOptionsEdited()
                            }
                        ))
                        Text("Lowers idle GPU temperature and power draw. On by default; turn off if you notice wake issues.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    VStack(alignment: .leading, spacing: 2) {
                        Toggle("Display Power Firmware (DMUB)", isOn: Binding(
                            get: { model.powerOptions.displayPowerFirmware },
                            set: { newValue in
                                model.powerOptions.displayPowerFirmware = newValue
                                if !newValue { model.powerOptions.highRefreshMemorySaving = false }
                                model.markPowerOptionsEdited()
                            }
                        ))
                        Text("Uses AMD display firmware for power management. Recommended for daily use.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    VStack(alignment: .leading, spacing: 2) {
                        Toggle("ACPI S3 Deep Sleep", isOn: Binding(
                            get: { model.powerOptions.acpiS3Sleep },
                            set: { newValue in
                                model.powerOptions.acpiS3Sleep = newValue
                                model.markPowerOptionsEdited()
                            }
                        ))
                        Text("Allows macOS system sleep and wake. On by default; turn off if your system has wake issues.")
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }

                    DisclosureGroup("Experimental Power Options", isExpanded: $showExperimentalPower) {
                        VStack(alignment: .leading, spacing: 10) {
                            VStack(alignment: .leading, spacing: 2) {
                                Toggle(isOn: Binding(
                                    get: { model.powerOptions.highRefreshMemorySaving },
                                    set: { newValue in
                                        model.powerOptions.highRefreshMemorySaving = newValue
                                        if newValue { model.powerOptions.displayPowerFirmware = true }
                                        model.markPowerOptionsEdited()
                                    }
                                )) {
                                    HStack(spacing: 6) {
                                        Text("High-Refresh Memory Saving (SubVP)")
                                        Text("Deprecated")
                                            .font(.caption2.weight(.semibold))
                                            .padding(.horizontal, 6)
                                            .padding(.vertical, 1)
                                            .background(Color.orange.opacity(0.18))
                                            .foregroundColor(.orange)
                                            .cornerRadius(4)
                                    }
                                }
                                Text("May cause occasional horizontal flicker during 4K high-refresh memory clock switches. Leave off for daily use.")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }

                            VStack(alignment: .leading, spacing: 2) {
                                Toggle("Runtime Power Management (BACO)", isOn: Binding(
                                    get: { model.powerOptions.runtimePM },
                                    set: { newValue in
                                        model.powerOptions.runtimePM = newValue
                                        model.markPowerOptionsEdited()
                                    }
                                ))
                                Text("Powers down an idle headless or secondary GPU when no displays or HDMI audio streams are active.")
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                        }
                        .padding(.top, 6)
                    }

                    HStack(spacing: 10) {
                        Button {
                            applyPowerOptionsToActiveOrPick()
                        } label: {
                            Label(
                                model.activeOpenCoreConfigURL != nil ? "Save Power Settings" : "Save Power Settings…",
                                systemImage: "checkmark.circle.fill"
                            )
                        }
                        .buttonStyle(.borderedProminent)

                        if model.powerOptionsEditedByUser {
                            Text("Unsaved changes. Save Power Settings, then reboot.")
                                .font(.caption)
                                .foregroundColor(.orange)
                        } else if let res = model.powerOptionsUpdateResult {
                            Text("Saved to \(URL(fileURLWithPath: res.configPath).lastPathComponent). Reboot to apply.")
                                .font(.caption)
                                .foregroundColor(.green)
                        }
                        Spacer()
                    }

                    if let powerErr = model.powerOptionsUpdateError {
                        Text(powerErr)
                            .font(.caption)
                            .foregroundColor(.red)
                    }

                    Text("Only updates power boot options in config.plist with a backup. Reboot to apply.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                Section {
                    DisclosureGroup("Manual Setup & Config Inspector", isExpanded: $showManualSetup) {
                        VStack(alignment: .leading, spacing: 12) {
                            FileDropRow(
                                systemImage: "doc.badge.gearshape",
                                message: "Drop config.plist here to inspect it without making changes",
                                buttonTitle: "Inspect Read-Only…",
                                onPick: pickConfigPlist,
                                onDropURL: { model.validateOpenCoreConfig(at: $0) }
                            )

                            Divider()

                            HStack {
                                Button {
                                    chooseAndExportPCIBarCompat()
                                } label: {
                                    Label("Export GarnetPCIBarCompat.kext…", systemImage: "folder.badge.plus")
                                }
                                .disabled(model.payloadURL == nil)

                                if !exportStatus.isEmpty {
                                    Text(exportStatus)
                                        .font(.caption)
                                        .foregroundColor(exportFailed ? .red : .green)
                                }

                                Spacer()

                                Button("Copy Config Snippet") {
                                    NSPasteboard.general.clearContents()
                                    NSPasteboard.general.setString(
                                        OpenCoreValidator.sampleConfigSnippet(
                                            mode: model.selectedOCMode,
                                            amfiMode: model.selectedAMFIMode,
                                            installMode: model.selectedInstallMode
                                        ),
                                        forType: .string
                                    )
                                    copiedBanner = "Copied snippet for \(model.selectedOCMode.displayName) (\(model.selectedInstallMode == .bootkc ? "Full SIP BootKC" : "AuxKC"))"
                                }
                                if let copiedBanner {
                                    Text(copiedBanner).font(.caption).foregroundColor(.green)
                                }
                            }

                            ScrollView {
                                Text(
                                    OpenCoreValidator.sampleConfigSnippet(
                                        mode: model.selectedOCMode,
                                        amfiMode: model.selectedAMFIMode,
                                        installMode: model.selectedInstallMode
                                    )
                                )
                                .font(.system(.caption, design: .monospaced))
                                .textSelection(.enabled)
                                .frame(maxWidth: .infinity, alignment: .leading)
                            }
                            .frame(height: 140)
                            .padding(6)
                            .background(Color(nsColor: .textBackgroundColor))
                            .cornerRadius(6)

                            Text("Recovery Boot-Arg Reference")
                                .font(.caption).bold()
                            Text(OpenCoreValidator.emergencyKillSwitchesText())
                                .font(.system(.caption, design: .monospaced))
                                .textSelection(.enabled)
                                .foregroundColor(.secondary)
                        }
                        .padding(.top, 6)
                    }
                }
            }
            .formStyle(.grouped)
            .onAppear {
                if hasActiveExperimentalPower {
                    showExperimentalPower = true
                }
            }
            .onChange(of: model.powerOptions) {
                if hasActiveExperimentalPower {
                    showExperimentalPower = true
                }
            }
            .onChange(of: model.selectedOCMode) {
                copiedBanner = nil
            }
            .onChange(of: model.selectedAMFIMode) {
                copiedBanner = nil
            }
            .onChange(of: model.selectedInstallMode) {
                copiedBanner = nil
            }
        }
    }

    private var hasActiveExperimentalPower: Bool {
        model.powerOptions.highRefreshMemorySaving
            || model.powerOptions.runtimePM
    }

    @ViewBuilder
    private func validationReportView(_ rep: OpenCoreReport) -> some View {
        let issues = rep.findings.filter { $0.severity == .warn || $0.severity == .error }
        let passed = rep.findings.filter { $0.severity == .pass || $0.severity == .info }

        VStack(alignment: .leading, spacing: 6) {
            HStack {
                Label(
                    rep.valid
                        ? "Config matches \(rep.mode.displayName) (\(rep.installMode == .bootkc ? "Full SIP BootKC" : "AuxKC"))"
                        : "\(rep.errorCount) error(s), \(rep.warnCount) warning(s) found",
                    systemImage: rep.valid ? "checkmark.seal.fill" : "xmark.octagon.fill"
                )
                .foregroundColor(rep.valid ? .green : .red)
                .bold()
                Spacer()
                Text(URL(fileURLWithPath: rep.configPath).lastPathComponent)
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            ForEach(issues.indices, id: \.self) { idx in
                findingRow(issues[idx])
            }

            if !passed.isEmpty {
                DisclosureGroup("Passed Checks (\(passed.count))", isExpanded: $showPassedFindings) {
                    VStack(alignment: .leading, spacing: 4) {
                        ForEach(passed.indices, id: \.self) { idx in
                            findingRow(passed[idx])
                        }
                    }
                    .padding(.top, 4)
                }
                .font(.caption)
            }
        }
    }

    @ViewBuilder
    private func findingRow(_ f: OpenCoreFinding) -> some View {
        HStack(alignment: .top, spacing: 6) {
            Text("[\(f.severity.rawValue)]")
                .font(.system(.caption, design: .monospaced))
                .foregroundColor(f.severity == .pass ? .green : (f.severity == .info ? .blue : (f.severity == .warn ? .orange : .red)))
            Text(f.keyPath).font(.system(.caption, design: .monospaced)).bold()
            Text(f.message).font(.caption).foregroundColor(.secondary)
        }
    }

    private func multiDisplayBadgeColor(_ badge: String) -> Color {
        switch badge {
        case "Active": return .green
        case "Probing", "Sleep", "Unplugged": return .blue
        case "Faulted": return .orange
        default: return .secondary
        }
    }

    private func toggleMultiDisplayOneClick(enabled: Bool) {
        if let active = model.activeOpenCoreConfigURL,
           FileManager.default.fileExists(atPath: active.path) {
            model.setMultiDisplay(enabled, at: active)
        } else {
            let panel = NSOpenPanel()
            panel.canChooseFiles = true
            panel.canChooseDirectories = true
            panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
            panel.prompt = enabled ? "Enable Multi-Display" : "Disable Multi-Display"
            panel.message = "Select your mounted EFI folder, OC folder, or config.plist"
            if panel.runModal() == .OK, let u = panel.url {
                model.setMultiDisplay(enabled, at: u)
            }
        }
    }

    private func applyConfigurationToActiveOrPick() {
        if let active = model.activeOpenCoreConfigURL,
           FileManager.default.fileExists(atPath: active.path) {
            model.configureOpenCore(at: active)
        } else {
            pickAndConfigureOpenCore()
        }
    }

    private func applyPowerOptionsToActiveOrPick() {
        if let active = model.activeOpenCoreConfigURL,
           FileManager.default.fileExists(atPath: active.path) {
            model.applyPowerOptionsOnly(at: active)
        } else {
            let panel = NSOpenPanel()
            panel.canChooseFiles = true
            panel.canChooseDirectories = true
            panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
            panel.prompt = "Save Power Settings"
            panel.message = "Select your mounted EFI folder, OC folder, or config.plist"
            if panel.runModal() == .OK, let u = panel.url {
                model.applyPowerOptionsOnly(at: u)
            }
        }
    }

    private func applyDisplayOptionsToActiveOrPick() {
        if let active = model.activeOpenCoreConfigURL {
            model.applyDisplayOptionsOnly(at: active)
        } else {
            let panel = NSOpenPanel()
            panel.canChooseFiles = true
            panel.canChooseDirectories = true
            panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
            panel.prompt = "Save Display Settings"
            panel.message = "Select your mounted EFI folder, OC folder, or config.plist"
            if panel.runModal() == .OK, let u = panel.url {
                model.applyDisplayOptionsOnly(at: u)
            }
        }
    }

    private func pickAndConfigureOpenCore() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
        panel.prompt = "Configure"
        panel.message = "Select your mounted EFI folder, OC folder, or config.plist"
        if panel.runModal() == .OK, let u = panel.url {
            model.configureOpenCore(at: u)
        }
    }

    private func pickAndRestoreOpenCore() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.allowedContentTypes = [UTType.propertyList, UTType.folder]
        panel.prompt = "Restore"
        panel.message = "Select your mounted EFI folder, OC folder, or config.plist to restore from backup or strip Garnet entries"
        if panel.runModal() == .OK, let u = panel.url {
            model.restoreOpenCore(at: u)
        }
    }

    private func chooseAndExportPCIBarCompat() {
        guard let pURL = model.payloadURL else { return }
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.canCreateDirectories = true
        panel.prompt = "Export Here"
        panel.message = "Choose destination folder for GarnetPCIBarCompat.kext (for example EFI/OC/Kexts)"
        if panel.runModal() == .OK, let dstDir = panel.url {
            do {
                let dst = try SystemDiskInstaller.exportPCIBarCompat(fromPayload: pURL, toDestination: dstDir)
                exportFailed = false
                exportStatus = "Exported to \(dst.path)"
            } catch {
                exportFailed = true
                exportStatus = "Export failed: \(error)"
            }
        }
    }

    private func pickConfigPlist() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowedContentTypes = [UTType.propertyList]
        panel.prompt = "Inspect Read-Only"
        if panel.runModal() == .OK, let u = panel.url {
            model.validateOpenCoreConfig(at: u)
        }
    }
}
