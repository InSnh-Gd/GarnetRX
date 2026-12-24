// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
import AppKit
#if canImport(GarnetCore)
import GarnetCore
#endif

/// Driver health, security posture, hardware video, and live power state in one place.
struct OverviewView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var showTechnicalDetails = false
    @State private var showVideoCheckDetails = false
    @State private var showPowerDetails = false

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        VStack(spacing: 0) {
            PageHeader(title: L10n.text(.ovTitle, lang)) {
                Button(L10n.text(.commonRefresh, lang)) { model.refreshAll() }
                    .disabled(model.isBusy)
            }
            Divider()

            if let st = model.runtimeStatus, st.bootWatchdog.state == .parked {
                BootWatchdogParkedBanner(model: model, status: st.bootWatchdog)
            }

            if let bs = model.installedBundleState, bs.driverKextMatchesPayload == false {
                mismatchBanner(bs)
            }

            Form {
                summarySection
                if let st = model.runtimeStatus {
                    hardwareVideoSection(model.videoSelfcheckReport ?? st.hardwareVideo)
                    powerManagementSection(st)
                }
            }
            .formStyle(.grouped)
            .onAppear { syncExpandedDisclosures() }
            .onChange(of: model.videoSelfcheckReport) {
                if model.videoSelfcheckReport != nil {
                    showVideoCheckDetails = true
                }
            }
            .onChange(of: model.runtimeStatus?.hardwareVideo.passed) { syncExpandedDisclosures() }
            .onChange(of: model.runtimeStatus?.hardwareVideo.degraded) { syncExpandedDisclosures() }
        }
    }

    // MARK: - Sections

    private var summarySection: some View {
        Section {
            if let st = model.runtimeStatus {
                let activeVideoReport = model.videoSelfcheckReport ?? st.hardwareVideo

                LabeledContent(L10n.text(.ovDriver, lang)) {
                    HStack(spacing: 6) {
                        Text(driverLabel(st))
                            .fontWeight(.medium)
                            .foregroundColor(driverColor(st))
                        if st.runningKextVersionMismatch {
                            Badge(text: L10n.text(.ovUpdateNeeded, lang), color: .orange)
                        }
                    }
                }
                LabeledContent(L10n.text(.ovDisplays, lang)) {
                    Text(displayLabel(st))
                        .foregroundColor(multiDisplayColor(st.multiDisplay.badge))
                }
                LabeledContent(L10n.text(.ovThermalFan, lang)) {
                    Text(thermalLabel(st))
                        .foregroundColor(st.thermalStatus != nil || st.fanStatus != nil ? .primary : .secondary)
                }
                LabeledContent(L10n.text(.ovSecurity, lang)) {
                    Text(securityLabel(st))
                        .foregroundColor(securityColor(st))
                }
                LabeledContent(L10n.text(.ovHardwareVideo, lang)) {
                    HStack(spacing: 8) {
                        Text(activeVideoReport.summary)
                            .foregroundColor(videoSummaryColor(activeVideoReport))
                        if st.mediaExtension.needsUserAction {
                            Button(L10n.text(.ovOpenExtensions, lang)) {
                                model.openMediaExtensionSettings()
                            }
                            .buttonStyle(.link)
                            .font(.caption)
                        }
                    }
                }

                if let recNotice = st.recoveryCompleteNotice {
                    Label {
                        Text(L10n.format(.ovSafeBootRecovered, lang, recNotice.replacingOccurrences(of: "\\n", with: " · ")))
                            .font(.caption)
                    } icon: {
                        Image(systemName: "arrow.uturn.backward.circle.fill")
                    }
                    .foregroundColor(.blue)
                }

                if st.smuTelemetryState == .unverified {
                    Label {
                        Text(smuWarning(st))
                            .font(.caption)
                    } icon: {
                        Image(systemName: "exclamationmark.triangle.fill")
                    }
                    .foregroundColor(st.smuMetricsPlausible == false ? .red : .orange)
                }

                if st.mediaExtension.needsUserAction {
                    MediaExtensionGuidanceCard(model: model, status: st.mediaExtension)
                }

                DisclosureGroup(L10n.text(.ovTechnicalDetails, lang), isExpanded: $showTechnicalDetails) {
                    technicalDetailsGrid(st)
                        .padding(.top, 6)
                }
            } else {
                HStack(spacing: 8) {
                    ProgressView().controlSize(.small)
                    Text(L10n.text(.ovCollecting, lang))
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
            }
        }
    }

    @ViewBuilder
    private func hardwareVideoSection(_ report: HardwareVideoSelfcheckReport) -> some View {
        Section {
            HStack(spacing: 10) {
                Text(report.summary)
                    .font(.caption).bold()
                    .foregroundColor(videoSummaryColor(report))
                Spacer()
                if model.isRunningVideoSelfcheck {
                    ProgressView().controlSize(.small)
                }
                Button {
                    model.runHardwareVideoSelfcheck()
                } label: {
                    Label(L10n.text(.ovRunVideoCheck, lang), systemImage: "play.rectangle")
                }
                .disabled(model.isBusy || model.isRunningVideoSelfcheck)
            }

            ForEach(report.remedies, id: \.self) { remedy in
                Text(remedy)
                    .font(.caption)
                    .foregroundColor(.orange)
            }

            DisclosureGroup(
                L10n.format(.ovVideoCheckDetails, lang, report.checks.count),
                isExpanded: $showVideoCheckDetails
            ) {
                Grid(alignment: .leading, horizontalSpacing: 12, verticalSpacing: 6) {
                    ForEach(report.checks) { item in
                        GridRow {
                            Text(videoStatusBadge(item.status))
                                .font(.system(.caption2, design: .monospaced)).bold()
                                .foregroundColor(videoStatusColor(item.status))
                            Text(item.name).bold()
                            Text(item.detail)
                                .foregroundColor(.secondary)
                                .textSelection(.enabled)
                        }
                    }
                }
                .font(.caption)
                .padding(.top, 6)
            }
        } header: {
            Text(L10n.text(.ovHardwareVideo, lang))
        }
    }

    @ViewBuilder
    private func powerManagementSection(_ st: RuntimeStatusReport) -> some View {
        Section {
            HStack(spacing: 12) {
                Label(L10n.format(.ovIdleSleepBadge, lang, powerBadgeLabel(st.powerFeatures.gfxOffBadge)), systemImage: "moon.zzz")
                    .font(.caption)
                    .foregroundColor(powerBadgeColor(st.powerFeatures.gfxOffBadge))
                Text("·")
                    .foregroundColor(.secondary)
                Label(L10n.format(.ovDisplayFirmwareBadge, lang, powerBadgeLabel(st.powerFeatures.dalDmubBadge)), systemImage: "display")
                    .font(.caption)
                    .foregroundColor(powerBadgeColor(st.powerFeatures.dalDmubBadge))
                Spacer()
            }

            DisclosureGroup(L10n.text(.ovPowerDetails, lang), isExpanded: $showPowerDetails) {
                VStack(alignment: .leading, spacing: 8) {
                    Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
                        GridRow {
                            Text(L10n.text(.ovGfxOff, lang)).bold()
                            Text(powerBadgeLabel(st.powerFeatures.gfxOffBadge))
                                .foregroundColor(powerBadgeColor(st.powerFeatures.gfxOffBadge))
                            Text(gfxOffHint(st.powerFeatures.gfxOffBadge))
                                .foregroundColor(.secondary)
                        }
                        GridRow {
                            Text(L10n.text(.ovDmub, lang)).bold()
                            Text(powerBadgeLabel(st.powerFeatures.dalDmubBadge))
                                .foregroundColor(powerBadgeColor(st.powerFeatures.dalDmubBadge))
                            Text(dmubHint(st.powerFeatures.dalDmubBadge))
                                .foregroundColor(.secondary)
                        }
                        GridRow {
                            Text(L10n.text(.ovSubVP, lang)).bold()
                            Text(powerBadgeLabel(st.powerFeatures.subVPBadge))
                                .foregroundColor(powerBadgeColor(st.powerFeatures.subVPBadge))
                            Text(subVPHint(st.powerFeatures.subVPBadge))
                                .foregroundColor(.secondary)
                        }
                        if st.s3Telemetry.isAvailable {
                            GridRow {
                                Text(L10n.text(.ovS3, lang)).bold()
                                Text(powerBadgeLabel(st.s3Telemetry.badge))
                                    .foregroundColor(powerBadgeColor(st.s3Telemetry.badge))
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(st.s3Telemetry.summary)
                                        .font(.system(.caption, design: .monospaced))
                                    Text(s3Hint(st.s3Telemetry))
                                        .foregroundColor(.secondary)
                                }
                            }
                        }
                        if st.runPmTelemetry.isAvailable {
                            GridRow {
                                Text(L10n.text(.ovRunPM, lang)).bold()
                                Text(powerBadgeLabel(st.runPmTelemetry.badge))
                                    .foregroundColor(powerBadgeColor(st.runPmTelemetry.badge))
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(st.runPmTelemetry.summary)
                                        .font(.system(.caption, design: .monospaced))
                                    Text(runPmHint(st.runPmTelemetry))
                                        .foregroundColor(.secondary)
                                }
                            }
                        }
                        if let pat = st.patStatus {
                            GridRow {
                                Text(L10n.text(.ovPat, lang)).bold()
                                Text(pat)
                                    .font(.system(.caption, design: .monospaced))
                                    .gridCellColumns(2)
                            }
                        }
                    }
                    .font(.caption)

                    if let fams2 = st.powerFeatures.dalDmubFams2Ver {
                        Text(L10n.format(.ovFams2Version, lang, fams2))
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                }
                .padding(.top, 6)
            }
        } header: {
            Text(L10n.text(.ovPowerManagement, lang))
        }
    }

    private func mismatchBanner(_ bs: InstalledGPUBundleState) -> some View {
        let summary = bs.mismatchedLoadedKexts.isEmpty
            ? "Garnet.kext"
            : bs.mismatchedLoadedKexts.joined(separator: ", ")
        return HStack(alignment: .top, spacing: 10) {
            Image(systemName: "exclamationmark.triangle.fill")
                .foregroundColor(.orange)
            VStack(alignment: .leading, spacing: 4) {
                Text(L10n.text(.ovMismatchTitle, lang))
                    .font(.subheadline).bold()
                Text(
                    model.selectedInstallMode == .bootkc
                        ? L10n.format(.ovMismatchBootKC, lang, summary)
                        : L10n.format(.ovMismatchAux, lang, summary)
                )
                .font(.caption)
            }
            Spacer()
            Button(model.selectedInstallMode == .bootkc ? L10n.text(.ovOpenOpenCore, lang) : L10n.text(.ovOpenInstall, lang)) {
                model.selectedSection = (model.selectedInstallMode == .bootkc) ? .opencore : .install
            }
            .controlSize(.small)
        }
        .padding(12)
        .background(Color.orange.opacity(0.12))
    }

    // MARK: - Technical grid

    @ViewBuilder
    private func technicalDetailsGrid(_ st: RuntimeStatusReport) -> some View {
        Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
            GridRow {
                Text(L10n.text(.techLblGarnet, lang)).bold()
                Text(st.driverAttached ? L10n.text(.commonLoaded, lang) : (st.driverLoaded ? L10n.text(.techLoadedParked, lang) : L10n.text(.commonNotLoaded, lang)))
                    .foregroundColor(st.driverAttached ? .green : (st.driverLoaded ? .orange : .secondary))
                Text(L10n.text(.techLblAccel, lang)).bold()
                Text(st.accelLoaded ? L10n.text(.commonLoaded, lang) : L10n.text(.commonNotLoaded, lang))
                    .foregroundColor(st.accelLoaded ? .green : .secondary)
            }
            GridRow {
                Text(L10n.text(.techLblHdau, lang)).bold()
                Text(st.hdauLoaded ? (st.hdauState.map { "\(L10n.text(.commonLoaded, lang)) (\($0))" } ?? L10n.text(.commonLoaded, lang)) : L10n.text(.commonNotLoaded, lang))
                    .foregroundColor(st.hdauLoaded ? .green : .secondary)
                Text(L10n.text(.techLblSmc, lang)).bold()
                Text(st.smcLoaded ? L10n.text(.commonLoaded, lang) : L10n.text(.commonNotLoaded, lang))
                    .foregroundColor(st.smcLoaded ? .green : .secondary)
            }
            GridRow {
                Text(L10n.text(.techLblPciBar, lang)).bold()
                Text(st.pciBarCompatLoaded ? "\(L10n.text(.commonLoaded, lang)) (\(st.iopciCompatMatchMode ?? "?"))" : L10n.text(.commonNotLoaded, lang))
                Text(L10n.text(.techLblIopciUuid, lang)).bold()
                Text(st.iopciCompatUUID ?? L10n.text(.commonNotApplicable, lang))
                    .font(.system(.caption, design: .monospaced))
                    .textSelection(.enabled)
            }
            GridRow {
                Text(L10n.text(.techLblBar0, lang)).bold()
                Text(st.bar0CurrentMB.map { "\($0) MB" } ?? L10n.text(.commonUnknown, lang))
                Text(L10n.text(.techLblDisplay, lang)).bold()
                Text(st.displayPrimaryStatus ?? L10n.text(.commonUnknown, lang))
            }
            GridRow {
                Text(L10n.text(.techLblIommu, lang)).bold()
                Text(st.iommuSummary)
                    .font(.system(.caption, design: .monospaced))
                    .foregroundColor(st.iommuStatus == "refused-killswitch" ? .orange : (st.iommuActive == true ? .green : .secondary))
                    .gridCellColumns(3)
            }
            GridRow {
                Text(L10n.text(.techLblMultiDisplay, lang)).bold()
                Text(st.multiDisplay.summary)
                    .font(.system(.caption, design: .monospaced))
                    .foregroundColor(multiDisplayColor(st.multiDisplay.badge))
                    .gridCellColumns(3)
            }
            GridRow {
                Text(L10n.text(.techLblInstalledPayload, lang)).bold()
                Text(st.installedVersion ?? L10n.text(.commonNone, lang))
                Text(L10n.text(.techLblVulkanIcd, lang)).bold()
                Text(st.vulkanInstalled ? L10n.text(.commonInstalled, lang) : L10n.text(.commonNotInstalled, lang))
            }
            if let runningVer = st.loadedDriverVersion {
                GridRow {
                    Text(L10n.text(.techLblRunningKext, lang)).bold()
                    Text(st.loadedDriverBuild.map { L10n.format(.techRunningBuild, lang, runningVer, $0) } ?? runningVer)
                        .foregroundColor(st.runningKextVersionMismatch ? .orange : .green)
                        .gridCellColumns(3)
                }
                if st.runningKextVersionMismatch {
                    GridRow {
                        Text(L10n.text(.techLblVersionMismatch, lang)).bold()
                        Text(L10n.format(.techMismatchDetail, lang, runningVer, st.installedVersion ?? L10n.text(.commonNone, lang)))
                            .foregroundColor(.orange)
                            .gridCellColumns(3)
                    }
                }
            }
            GridRow {
                Text(L10n.text(.techLblVideoToolbox, lang)).bold()
                Text(st.videoToolboxBridgeInstalled ? L10n.text(.commonInstalled, lang) : L10n.text(.commonNotInstalled, lang))
                    .foregroundColor(st.videoToolboxBridgeInstalled ? .green : .secondary)
                Text(L10n.text(.techLblVtLauncher, lang)).bold()
                Text(st.videoToolboxBridgeInstalled ? "garnetctl vt-run -- <cmd>" : L10n.text(.commonNotApplicable, lang))
                    .font(.system(.caption, design: .monospaced))
            }
            GridRow {
                Text(L10n.text(.techLblVaDriver, lang)).bold()
                Text(st.vaDriverInstalled ? L10n.text(.commonInstalled, lang) : L10n.text(.commonNotInstalled, lang))
                    .foregroundColor(st.vaDriverInstalled ? .green : .secondary)
                Text("MediaExtension:").bold()
                Text(mediaExtensionLabel(st.mediaExtension))
                    .foregroundColor(mediaExtensionColor(st.mediaExtension))
            }
            if let thermal = st.thermalStatus {
                GridRow {
                    Text(L10n.text(.techLblThermal, lang)).bold()
                    Text(thermal)
                        .font(.system(.caption, design: .monospaced))
                        .gridCellColumns(3)
                }
            }
            GridRow {
                Text(L10n.text(.techLblSmuTelemetry, lang)).bold()
                Text(smuTelemetryLabel(st))
                    .foregroundColor(smuTelemetryColor(st))
                Text(L10n.text(.techLblSmuDriverIf, lang)).bold()
                Text(st.smuDriverIfVersion ?? L10n.text(.commonNotApplicable, lang))
                    .font(.system(.caption, design: .monospaced))
            }
            GridRow {
                Text(L10n.text(.techLblAmfiTrust, lang)).bold()
                Text(L10n.amfiState(st.securityPosture.amfiState, lang))
                    .foregroundColor(st.securityPosture.amfiState == .enabledViaAMFIAnchor ? .green : (st.amfiDisabledByBootArg ? .secondary : .orange))
                Text(L10n.text(.techLblAmfiAnchorStatus, lang)).bold()
                Text(st.amfiAnchorInstallStatus.map { "InstallStatus=\($0)" } ?? (st.amfiAnchorLoaded ? L10n.text(.techPresent, lang) : L10n.text(.commonNotLoaded, lang)))
                    .font(.system(.caption, design: .monospaced))
            }
            GridRow {
                Text(L10n.text(.techLblAuthenticatedRoot, lang)).bold()
                Text(L10n.authenticatedRoot(st.securityPosture.authenticatedRootState, lang))
                    .foregroundColor(authenticatedRootColor(st.securityPosture.authenticatedRootState))
                Text(L10n.text(.techLblSipPolicy, lang)).bold()
                Text(L10n.sipState(st.securityPosture.sipKextFsState, csrHex: st.securityPosture.csrActiveConfigHex, lang))
                    .font(.system(.caption, design: .monospaced))
            }
            GridRow {
                Text(L10n.text(.techLblWatchdog, lang)).bold()
                Text(watchdogLabel(st.bootWatchdog))
                    .foregroundColor(watchdogColor(st.bootWatchdog))
                Text(L10n.text(.techLblFailedBootCount, lang)).bold()
                Text("\(st.bootWatchdog.failCount)")
            }
        }
        .font(.caption)
    }

    // MARK: - Derived labels

    private func syncExpandedDisclosures() {
        guard let st = model.runtimeStatus else { return }
        let video = model.videoSelfcheckReport ?? st.hardwareVideo
        if !video.passed || video.degraded || model.videoSelfcheckReport != nil {
            showVideoCheckDetails = true
        }
        let powerAlert = [st.powerFeatures.gfxOffBadge, st.powerFeatures.dalDmubBadge, st.powerFeatures.subVPBadge]
            .contains(where: { $0 == "Faulted" || $0 == "Refused" || $0 == "Quarantined" })
            || st.s3Telemetry.isQuarantined
            || st.runPmTelemetry.isQuarantined
        if powerAlert {
            showPowerDetails = true
        }
    }

    private func driverLabel(_ st: RuntimeStatusReport) -> String {
        let state = st.driverAttached
            ? L10n.text(.ovDriverRunning, lang)
            : (st.driverLoaded ? L10n.text(.ovDriverParked, lang) : L10n.text(.commonNotLoaded, lang))
        let ver = st.loadedDriverVersion ?? st.installedVersion
        if let ver, !ver.isEmpty {
            return "\(state) (\(ver))"
        }
        return state
    }

    private func driverColor(_ st: RuntimeStatusReport) -> Color {
        if st.runningKextVersionMismatch { return .orange }
        if st.driverAttached { return .green }
        if st.driverLoaded { return .orange }
        return .secondary
    }

    private func displayLabel(_ st: RuntimeStatusReport) -> String {
        if !st.multiDisplay.summary.isEmpty && st.multiDisplay.badge != "Unavailable" {
            return st.multiDisplay.summary
        }
        return st.displayPrimaryStatus ?? L10n.text(.commonUnknown, lang)
    }

    private func thermalLabel(_ st: RuntimeStatusReport) -> String {
        if let thermal = st.thermalStatus, !thermal.isEmpty {
            return thermal
        }
        if let fan = st.fanStatus {
            let rpm = fan.fanRPM.map { "\($0) RPM" } ?? L10n.text(.commonNotApplicable, lang)
            let pwm = fan.fanPWMPct.map { "\($0)%" } ?? L10n.text(.commonNotApplicable, lang)
            return "\(rpm) (\(pwm), \(L10n.fanMode(fan, lang)))"
        }
        return L10n.text(.commonUnavailable, lang)
    }

    private func securityLabel(_ st: RuntimeStatusReport) -> String {
        let base = "\(L10n.authenticatedRoot(st.securityPosture.authenticatedRootState, lang)) · \(L10n.amfiState(st.securityPosture.amfiState, lang))"
        if st.bootWatchdog.state == .parked {
            return base + L10n.text(.ovWatchdogParkedSuffix, lang)
        }
        return base
    }

    private func securityColor(_ st: RuntimeStatusReport) -> Color {
        if st.bootWatchdog.state == .parked { return .orange }
        if st.securityPosture.authenticatedRootState == .sealed,
           st.securityPosture.amfiState == .enabledViaAMFIAnchor {
            return .green
        }
        return .primary
    }

    private func authenticatedRootColor(_ state: AuthenticatedRootState) -> Color {
        switch state {
        case .sealed: return .green
        case .unauthenticated: return .orange
        case .unknown: return .secondary
        }
    }

    private func smuTelemetryLabel(_ st: RuntimeStatusReport) -> String {
        switch st.smuTelemetryState {
        case .verified: return L10n.text(.techSmuVerified, lang)
        case .unverified: return st.smuMetricsPlausible == false ? L10n.text(.techSmuUnverifiedRange, lang) : L10n.text(.techSmuUnverified, lang)
        case .unavailable: return L10n.text(.commonUnavailable, lang)
        }
    }

    private func smuTelemetryColor(_ st: RuntimeStatusReport) -> Color {
        switch st.smuTelemetryState {
        case .verified: return .green
        case .unverified: return st.smuMetricsPlausible == false ? .red : .orange
        case .unavailable: return .secondary
        }
    }

    private func smuWarning(_ st: RuntimeStatusReport) -> String {
        let ver = st.smuDriverIfVersion ?? L10n.text(.commonUnknown, lang)
        let rangeNote = st.smuMetricsPlausible == false ? L10n.text(.ovSmuRangeFailed, lang) : ""
        return L10n.format(.ovSmuWarning, lang, ver, rangeNote)
    }

    private func watchdogLabel(_ status: BootWatchdogStatus) -> String {
        switch status.state {
        case .healthy: return L10n.text(.diagWatchdogHealthy, lang)
        case .armed: return status.failCount > 0 ? "\(L10n.text(.diagWatchdogArmed, lang)) (\(status.failCount))" : L10n.text(.diagWatchdogArmed, lang)
        case .parked: return L10n.text(.diagWatchdogParked, lang)
        case .bypassed: return L10n.text(.diagWatchdogBypassed, lang)
        case .unavailable: return L10n.text(.commonUnavailable, lang)
        }
    }

    private func watchdogColor(_ status: BootWatchdogStatus) -> Color {
        switch status.state {
        case .healthy: return .green
        case .armed: return .secondary
        case .parked: return .orange
        case .bypassed, .unavailable: return .secondary
        }
    }

    private func mediaExtensionLabel(_ status: MediaExtensionStatus) -> String {
        switch status.state {
        case .enabled: return L10n.text(.mediaBadgeEnabled, lang)
        case .disabled: return L10n.text(.mediaBadgeDisabled, lang)
        case .registeredNotEnabled: return L10n.text(.mediaBadgeNeedsApproval, lang)
        case .embeddedNotRegistered: return L10n.text(.mediaBadgeNotRegistered, lang)
        case .notEmbedded: return L10n.text(.mediaBadgeNotEmbedded, lang)
        }
    }

    private func mediaExtensionColor(_ status: MediaExtensionStatus) -> Color {
        switch status.state {
        case .enabled: return .green
        case .disabled, .registeredNotEnabled, .embeddedNotRegistered: return .orange
        case .notEmbedded: return .secondary
        }
    }

    private func videoStatusBadge(_ status: VideoCheckStatus) -> String {
        switch status {
        case .pass: return L10n.text(.techCheckPass, lang)
        case .warn: return L10n.text(.techCheckWarn, lang)
        case .fail: return L10n.text(.techCheckFail, lang)
        case .skipped: return L10n.text(.techCheckSkip, lang)
        }
    }

    private func videoStatusColor(_ status: VideoCheckStatus) -> Color {
        switch status {
        case .pass: return .green
        case .warn: return .orange
        case .fail: return .red
        case .skipped: return .secondary
        }
    }

    private func videoSummaryColor(_ report: HardwareVideoSelfcheckReport) -> Color {
        if !report.passed { return .red }
        if report.degraded { return .orange }
        return .green
    }

    private func multiDisplayColor(_ badge: String) -> Color {
        switch badge {
        case "Active": return .green
        case "Probing", "Sleep", "Unplugged": return .blue
        case "Faulted": return .orange
        default: return .secondary
        }
    }

    private func powerBadgeLabel(_ badge: String) -> String {
        L10n.powerBadge(badge, lang)
    }

    private func powerBadgeColor(_ badge: String) -> Color {
        switch badge {
        case "Active": return .green
        case "Sleeping", "Waking", "Suspended": return .blue
        case "Off", "Not needed": return .secondary
        case "Blocked", "Refused", "Faulted", "Fallback": return .orange
        case "Quarantined": return .red
        default: return .secondary
        }
    }

    private func gfxOffHint(_ badge: String) -> String {
        switch badge {
        case "Active": return L10n.text(.ovHintGfxOffActive, lang)
        case "Refused": return L10n.text(.ovHintGfxOffRefused, lang)
        case "Faulted": return L10n.text(.ovHintGfxOffFaulted, lang)
        default: return L10n.text(.ovHintGfxOffDisabled, lang)
        }
    }

    private func dmubHint(_ badge: String) -> String {
        switch badge {
        case "Active": return L10n.text(.ovHintDmubActive, lang)
        case "Fallback": return L10n.text(.ovHintDmubFallback, lang)
        default: return L10n.text(.ovHintDmubDisabled, lang)
        }
    }

    private func subVPHint(_ badge: String) -> String {
        switch badge {
        case "Active": return L10n.text(.ovHintSubVPActive, lang)
        case "Not needed": return L10n.text(.ovHintSubVPNotNeeded, lang)
        case "Fallback": return L10n.text(.ovHintSubVPFallback, lang)
        default: return L10n.text(.ovHintSubVPDeprecated, lang)
        }
    }

    private func s3Hint(_ telemetry: S3Telemetry) -> String {
        if telemetry.isQuarantined { return L10n.text(.ovHintS3Quarantined, lang) }
        if telemetry.isRefused { return L10n.text(.ovHintS3Refused, lang) }
        return L10n.text(.ovHintS3Controlled, lang)
    }

    private func runPmHint(_ telemetry: RunPmTelemetry) -> String {
        if telemetry.isQuarantined { return L10n.text(.ovHintRunPMQuarantined, lang) }
        if telemetry.audioPresent == true && telemetry.audioInD3 == false {
            return L10n.text(.ovHintRunPMWaitingAudio, lang)
        }
        return L10n.text(.ovHintRunPMIdleHeadless, lang)
    }
}

/// Shared page header: title, optional subtitle, trailing actions.
struct PageHeader<Actions: View>: View {
    let title: String
    var subtitle: String? = nil
    @ViewBuilder var actions: Actions

    var body: some View {
        HStack(alignment: .center) {
            VStack(alignment: .leading, spacing: 3) {
                Text(title)
                    .font(.title2).bold()
                if let subtitle, !subtitle.isEmpty {
                    Text(subtitle)
                        .font(.subheadline)
                        .foregroundColor(.secondary)
                }
            }
            Spacer()
            actions
        }
        .padding(.horizontal, 20)
        .padding(.vertical, 12)
    }
}

/// Small tinted capsule used for inline state labels.
struct Badge: View {
    let text: String
    let color: Color

    var body: some View {
        Text(text)
            .font(.caption2.weight(.semibold))
            .padding(.horizontal, 6)
            .padding(.vertical, 1)
            .background(color.opacity(0.18))
            .foregroundColor(color)
            .cornerRadius(4)
    }
}

/// Orange banner shown on any page while the boot watchdog has paused GPU acceleration.
struct BootWatchdogParkedBanner: View {
    @ObservedObject var model: GarnetAppModel
    let status: BootWatchdogStatus

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            Label(
                L10n.text(.diagParkedTitle, lang),
                systemImage: "exclamationmark.triangle.fill"
            )
            .font(.headline)
            .foregroundColor(.orange)

            Text(L10n.format(.diagParkedBody, lang, status.failCount))
                .font(.callout)

            HStack(spacing: 10) {
                Button {
                    model.resetBootWatchdog()
                } label: {
                    Label(L10n.text(.diagParkedReset, lang), systemImage: "arrow.clockwise.circle.fill")
                }
                .buttonStyle(.borderedProminent)
                .disabled(model.isBusy)

                Button(L10n.text(.diagExportSection, lang)) {
                    model.exportDiagnosticsOneClick()
                }
                .disabled(model.isExportingDiag)

                if model.isBusy {
                    ProgressView().controlSize(.small)
                }
            }

            Text(L10n.text(.diagResetWatchdogNote, lang))
                .font(.caption)
                .foregroundColor(.secondary)
        }
        .padding(14)
        .background(Color.orange.opacity(0.12))
        .overlay(
            RoundedRectangle(cornerRadius: 8)
                .stroke(Color.orange.opacity(0.45), lineWidth: 1)
        )
        .padding(.horizontal, 20)
        .padding(.vertical, 12)
    }
}
