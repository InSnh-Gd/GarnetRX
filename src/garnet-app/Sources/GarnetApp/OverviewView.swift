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
                            .foregroundStyle(driverColor(st))
                        if st.runningKextVersionMismatch {
                            Badge(text: L10n.text(.ovUpdateNeeded, lang), color: .orange, systemImage: "exclamationmark.triangle.fill")
                        }
                    }
                }
                LabeledContent(L10n.text(.ovDisplays, lang)) {
                    Text(displayLabel(st))
                        .foregroundStyle(multiDisplayColor(st.multiDisplay.badge))
                }
                LabeledContent(L10n.text(.ovThermalFan, lang)) {
                    Text(thermalLabel(st))
                        .foregroundStyle(st.thermalStatus != nil || st.fanStatus != nil ? Color.primary : Color.secondary)
                }
                LabeledContent(L10n.text(.ovSecurity, lang)) {
                    Text(securityLabel(st))
                        .foregroundStyle(securityColor(st))
                }
                LabeledContent(L10n.text(.ovHardwareVideo, lang)) {
                    Text(activeVideoReport.summary)
                        .foregroundStyle(videoSummaryColor(activeVideoReport))
                }

                if let recNotice = st.recoveryCompleteNotice {
                    Label(
                        L10n.format(.ovSafeBootRecovered, lang, recNotice.replacingOccurrences(of: "\\n", with: " · ")),
                        systemImage: "arrow.uturn.backward.circle.fill"
                    )
                    .font(.callout)
                    .foregroundStyle(.blue)
                }

                if st.smuTelemetryState == .unverified {
                    Label(smuWarning(st), systemImage: "exclamationmark.triangle.fill")
                        .font(.callout)
                        .foregroundStyle(st.smuMetricsPlausible == false ? Color.red : Color.orange)
                        .help(L10n.text(.ovSmuWarningHelp, lang))
                }

                if st.mediaExtension.needsUserAction {
                    MediaExtensionGuidanceCard(model: model, status: st.mediaExtension)
                }

                DisclosureGroup(L10n.text(.ovTechnicalDetails, lang), isExpanded: $showTechnicalDetails) {
                    technicalDetails(st)
                }
            } else {
                HStack(spacing: 8) {
                    ProgressView().controlSize(.small)
                    Text(L10n.text(.ovCollecting, lang))
                        .foregroundStyle(.secondary)
                }
            }
        }
    }

    @ViewBuilder
    private func hardwareVideoSection(_ report: HardwareVideoSelfcheckReport) -> some View {
        Section {
            LabeledContent(L10n.text(.ovVideoSelfcheck, lang)) {
                HStack(spacing: 8) {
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
            }

            ForEach(report.remedies, id: \.self) { remedy in
                Label(remedy, systemImage: "wrench.and.screwdriver")
                    .font(.callout)
                    .foregroundStyle(.orange)
            }

            DisclosureGroup(
                L10n.format(.ovVideoCheckDetails, lang, report.checks.count),
                isExpanded: $showVideoCheckDetails
            ) {
                Grid(alignment: .leading, horizontalSpacing: 12, verticalSpacing: 6) {
                    ForEach(report.checks) { item in
                        GridRow {
                            Badge(text: videoStatusBadge(item.status), color: videoStatusColor(item.status))
                            Text(item.name).fontWeight(.medium)
                            Text(item.detail)
                                .foregroundStyle(.secondary)
                                .textSelection(.enabled)
                        }
                    }
                }
                .font(.callout)
                .padding(.top, 4)
            }
        } header: {
            Text(L10n.text(.ovHardwareVideo, lang))
        }
    }

    @ViewBuilder
    private func powerManagementSection(_ st: RuntimeStatusReport) -> some View {
        Section {
            powerRow(L10n.text(.ovGfxOff, lang), badge: st.powerFeatures.gfxOffBadge, hint: gfxOffHint(st.powerFeatures.gfxOffBadge))
            powerRow(L10n.text(.ovDmub, lang), badge: st.powerFeatures.dalDmubBadge, hint: dmubHint(st.powerFeatures.dalDmubBadge))
            powerRow(L10n.text(.ovSubVP, lang), badge: st.powerFeatures.subVPBadge, hint: subVPHint(st.powerFeatures.subVPBadge))
            if st.s3Telemetry.isAvailable {
                powerRow(
                    L10n.text(.ovS3, lang),
                    badge: st.s3Telemetry.badge,
                    hint: s3Hint(st.s3Telemetry),
                    forceAlert: st.s3Telemetry.isQuarantined || st.s3Telemetry.isRefused
                )
            }
            if st.runPmTelemetry.isAvailable {
                powerRow(
                    L10n.text(.ovRunPM, lang),
                    badge: st.runPmTelemetry.badge,
                    hint: runPmHint(st.runPmTelemetry),
                    forceAlert: st.runPmTelemetry.isQuarantined
                )
            }

            DisclosureGroup(L10n.text(.ovPowerDetails, lang), isExpanded: $showPowerDetails) {
                if st.s3Telemetry.isAvailable {
                    LabeledContent(L10n.text(.ovS3, lang)) {
                        Text(st.s3Telemetry.summary)
                            .font(.system(.callout, design: .monospaced))
                            .textSelection(.enabled)
                    }
                }
                if st.runPmTelemetry.isAvailable {
                    LabeledContent(L10n.text(.ovRunPM, lang)) {
                        Text(st.runPmTelemetry.summary)
                            .font(.system(.callout, design: .monospaced))
                            .textSelection(.enabled)
                    }
                }
                if let pat = st.patStatus {
                    LabeledContent(L10n.text(.ovPat, lang)) {
                        Text(pat)
                            .font(.system(.callout, design: .monospaced))
                            .textSelection(.enabled)
                    }
                    .help(L10n.text(.ovPatNote, lang))
                }
                if let fams2 = st.powerFeatures.dalDmubFams2Ver {
                    LabeledContent(L10n.text(.ovFams2Version, lang)) {
                        Text(fams2)
                            .font(.system(.callout, design: .monospaced))
                    }
                }
            }
        } header: {
            Text(L10n.text(.ovPowerManagement, lang))
        }
    }

    /// Status in the row, explanation in the tooltip; alert states also print the hint inline
    /// because it carries the recovery step.
    @ViewBuilder
    private func powerRow(_ title: String, badge: String, hint: String, forceAlert: Bool = false) -> some View {
        LabeledContent(title) {
            Text(powerBadgeLabel(badge))
                .foregroundStyle(powerBadgeColor(badge))
        }
        .help(hint)
        if forceAlert || isPowerAlert(badge) {
            Label(hint, systemImage: "exclamationmark.triangle.fill")
                .font(.callout)
                .foregroundStyle(.orange)
        }
    }

    private func mismatchBanner(_ bs: InstalledGPUBundleState) -> some View {
        let summary = bs.mismatchedLoadedKexts.isEmpty
            ? "Garnet.kext"
            : bs.mismatchedLoadedKexts.joined(separator: ", ")
        return GarnetCallout(
            kind: .warning,
            title: L10n.text(.ovMismatchTitle, lang),
            message: model.selectedInstallMode == .bootkc
                ? L10n.format(.ovMismatchBootKC, lang, summary)
                : L10n.format(.ovMismatchAux, lang, summary)
        ) {
            Button(model.selectedInstallMode == .bootkc ? L10n.text(.ovOpenOpenCore, lang) : L10n.text(.ovOpenInstall, lang)) {
                model.selectedSection = (model.selectedInstallMode == .bootkc) ? .opencore : .install
            }
            .controlSize(.small)
        }
        .padding(.horizontal, 20)
        .padding(.vertical, 10)
    }

    // MARK: - Technical details

    private struct TechRow: Identifiable {
        var id: String { label }
        let label: String
        let value: String
        var color: Color = .primary
        var monospaced: Bool = false
    }

    private struct TechGroup: Identifiable {
        var id: String { title }
        let title: String
        let rows: [TechRow]
    }

    @ViewBuilder
    private func technicalDetails(_ st: RuntimeStatusReport) -> some View {
        let groups = technicalGroups(st)
        ForEach(groups) { group in
            Text(group.title)
                .font(.subheadline.weight(.semibold))
                .foregroundStyle(.secondary)
                .padding(.top, 4)
            ForEach(group.rows) { row in
                LabeledContent(row.label) {
                    Text(row.value)
                        .font(row.monospaced ? .system(.callout, design: .monospaced) : .callout)
                        .foregroundStyle(row.color)
                        .textSelection(.enabled)
                }
            }
        }
        HStack {
            Spacer()
            Button {
                let text = groups.map { group in
                    ([group.title] + group.rows.map { "\($0.label): \($0.value)" }).joined(separator: "\n")
                }.joined(separator: "\n\n")
                NSPasteboard.general.clearContents()
                NSPasteboard.general.setString(text, forType: .string)
            } label: {
                Label(L10n.text(.ovCopyTechDetails, lang), systemImage: "doc.on.doc")
            }
            .controlSize(.small)
        }
    }

    private func technicalGroups(_ st: RuntimeStatusReport) -> [TechGroup] {
        let loaded = L10n.text(.commonLoaded, lang)
        let notLoaded = L10n.text(.commonNotLoaded, lang)
        let installed = L10n.text(.commonInstalled, lang)
        let notInstalled = L10n.text(.commonNotInstalled, lang)
        let na = L10n.text(.commonNotApplicable, lang)

        var components: [TechRow] = [
            TechRow(
                label: L10n.text(.techLblGarnet, lang),
                value: st.driverAttached ? loaded : (st.driverLoaded ? L10n.text(.techLoadedParked, lang) : notLoaded),
                color: st.driverAttached ? .green : (st.driverLoaded ? .orange : .secondary)
            ),
            TechRow(label: L10n.text(.techLblAccel, lang), value: st.accelLoaded ? loaded : notLoaded, color: st.accelLoaded ? .green : .secondary),
            TechRow(
                label: L10n.text(.techLblHdau, lang),
                value: st.hdauLoaded ? (st.hdauState.map { "\(loaded) (\($0))" } ?? loaded) : notLoaded,
                color: st.hdauLoaded ? .green : .secondary
            ),
            TechRow(label: L10n.text(.techLblSmc, lang), value: st.smcLoaded ? loaded : notLoaded, color: st.smcLoaded ? .green : .secondary),
            TechRow(label: L10n.text(.techLblPciBar, lang), value: st.pciBarCompatLoaded ? "\(loaded) (\(st.iopciCompatMatchMode ?? "?"))" : notLoaded),
            TechRow(label: L10n.text(.techLblIopciUuid, lang), value: st.iopciCompatUUID ?? na, monospaced: true),
            TechRow(label: L10n.text(.techLblInstalledPayload, lang), value: st.installedVersion ?? L10n.text(.commonNone, lang)),
        ]
        if let runningVer = st.loadedDriverVersion {
            components.append(TechRow(
                label: L10n.text(.techLblRunningKext, lang),
                value: st.loadedDriverBuild.map { L10n.format(.techRunningBuild, lang, runningVer, $0) } ?? runningVer,
                color: st.runningKextVersionMismatch ? .orange : .green
            ))
            if st.runningKextVersionMismatch {
                components.append(TechRow(
                    label: L10n.text(.techLblVersionMismatch, lang),
                    value: L10n.format(.techMismatchDetail, lang, runningVer, st.installedVersion ?? L10n.text(.commonNone, lang)),
                    color: .orange
                ))
            }
        }

        var display: [TechRow] = [
            TechRow(label: L10n.text(.techLblBar0, lang), value: st.bar0CurrentMB.map { "\($0) MB" } ?? L10n.text(.commonUnknown, lang)),
            TechRow(label: L10n.text(.techLblDisplay, lang), value: st.displayPrimaryStatus ?? L10n.text(.commonUnknown, lang)),
            TechRow(
                label: L10n.text(.techLblMultiDisplay, lang),
                value: st.multiDisplay.summary,
                color: multiDisplayColor(st.multiDisplay.badge),
                monospaced: true
            ),
            TechRow(
                label: L10n.text(.techLblIommu, lang),
                value: st.iommuSummary,
                color: st.iommuStatus == "refused-killswitch" ? .orange : (st.iommuActive == true ? .green : .secondary),
                monospaced: true
            ),
        ]
        if let thermal = st.thermalStatus {
            display.append(TechRow(label: L10n.text(.techLblThermal, lang), value: thermal, monospaced: true))
        }
        display.append(TechRow(label: L10n.text(.techLblSmuTelemetry, lang), value: smuTelemetryLabel(st), color: smuTelemetryColor(st)))
        display.append(TechRow(label: L10n.text(.techLblSmuDriverIf, lang), value: st.smuDriverIfVersion ?? na, monospaced: true))

        let video: [TechRow] = [
            TechRow(label: L10n.text(.techLblVulkanIcd, lang), value: st.vulkanInstalled ? installed : notInstalled),
            TechRow(
                label: L10n.text(.techLblVideoToolbox, lang),
                value: st.videoToolboxBridgeInstalled ? installed : notInstalled,
                color: st.videoToolboxBridgeInstalled ? .green : .secondary
            ),
            TechRow(
                label: L10n.text(.techLblVtLauncher, lang),
                value: st.videoToolboxBridgeInstalled ? "garnetctl vt-run -- <cmd>" : na,
                monospaced: true
            ),
            TechRow(
                label: L10n.text(.techLblVaDriver, lang),
                value: st.vaDriverInstalled ? installed : notInstalled,
                color: st.vaDriverInstalled ? .green : .secondary
            ),
            TechRow(
                label: L10n.text(.techLblMediaExtension, lang),
                value: mediaExtensionLabel(st.mediaExtension),
                color: mediaExtensionColor(st.mediaExtension)
            ),
        ]

        let security: [TechRow] = [
            TechRow(
                label: L10n.text(.techLblAmfiTrust, lang),
                value: L10n.amfiState(st.securityPosture.amfiState, lang),
                color: st.securityPosture.amfiState == .enabledViaAMFIAnchor ? .green : (st.amfiDisabledByBootArg ? .secondary : .orange)
            ),
            TechRow(
                label: L10n.text(.techLblAmfiAnchorStatus, lang),
                value: st.amfiAnchorInstallStatus.map { "InstallStatus=\($0)" } ?? (st.amfiAnchorLoaded ? L10n.text(.techPresent, lang) : notLoaded),
                monospaced: true
            ),
            TechRow(
                label: L10n.text(.techLblAuthenticatedRoot, lang),
                value: L10n.authenticatedRoot(st.securityPosture.authenticatedRootState, lang),
                color: authenticatedRootColor(st.securityPosture.authenticatedRootState)
            ),
            TechRow(
                label: L10n.text(.techLblSipPolicy, lang),
                value: L10n.sipState(st.securityPosture.sipKextFsState, csrHex: st.securityPosture.csrActiveConfigHex, lang),
                monospaced: true
            ),
            TechRow(label: L10n.text(.techLblWatchdog, lang), value: watchdogLabel(st.bootWatchdog), color: watchdogColor(st.bootWatchdog)),
            TechRow(label: L10n.text(.techLblFailedBootCount, lang), value: "\(st.bootWatchdog.failCount)"),
        ]

        return [
            TechGroup(title: L10n.text(.techGroupComponents, lang), rows: components),
            TechGroup(title: L10n.text(.techGroupDisplay, lang), rows: display),
            TechGroup(title: L10n.text(.techGroupVideo, lang), rows: video),
            TechGroup(title: L10n.text(.techGroupSecurity, lang), rows: security),
        ]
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

    private func isPowerAlert(_ badge: String) -> Bool {
        badge == "Faulted" || badge == "Refused" || badge == "Quarantined"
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

// MARK: - Shared components

/// Meaning of a `GarnetCallout`. Each kind has one tint and one symbol across every page.
enum GarnetCalloutKind {
    /// Blocks the next action until the user fixes something.
    case blocking
    /// Needs attention but does not block.
    case warning
    /// Neutral information, such as "written, restart to apply".
    case info
    /// A completed step that unlocks the next one.
    case success

    var tint: Color {
        switch self {
        case .blocking: return .red
        case .warning: return .orange
        case .info: return .blue
        case .success: return .green
        }
    }

    var symbol: String {
        switch self {
        case .blocking: return "xmark.octagon.fill"
        case .warning: return "exclamationmark.triangle.fill"
        case .info: return "info.circle.fill"
        case .success: return "checkmark.circle.fill"
        }
    }
}

/// The one tinted card used for blocking states, warnings, and next steps on every page.
struct GarnetCallout<Actions: View>: View {
    let kind: GarnetCalloutKind
    let title: String
    var message: String? = nil
    var systemImage: String? = nil
    @ViewBuilder var actions: Actions

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            Label(title, systemImage: systemImage ?? kind.symbol)
                .font(.callout.weight(.semibold))
                .foregroundStyle(kind.tint)
            if let message, !message.isEmpty {
                Text(message)
                    .font(.callout)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
                    .textSelection(.enabled)
            }
            if Actions.self != EmptyView.self {
                HStack(spacing: 8) {
                    actions
                }
            }
        }
        .padding(10)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(kind.tint.opacity(0.10), in: RoundedRectangle(cornerRadius: 8, style: .continuous))
    }
}

extension GarnetCallout where Actions == EmptyView {
    init(kind: GarnetCalloutKind, title: String, message: String? = nil, systemImage: String? = nil) {
        self.init(kind: kind, title: title, message: message, systemImage: systemImage) { EmptyView() }
    }
}

/// Small tinted label used for inline state, categories, and capabilities.
struct Badge: View {
    let text: String
    let color: Color
    var systemImage: String? = nil

    var body: some View {
        HStack(spacing: 3) {
            if let systemImage {
                Image(systemName: systemImage)
            }
            Text(text)
        }
        .font(.caption.weight(.semibold))
        .padding(.horizontal, 6)
        .padding(.vertical, 2)
        .background(color.opacity(0.16), in: RoundedRectangle(cornerRadius: 4, style: .continuous))
        .foregroundStyle(color)
    }
}

/// Result line for an action: spinner while running, then a success or failure symbol so the
/// outcome does not depend on color alone.
struct StatusMessage: View {
    let text: String
    var failed: Bool = false
    var inProgress: Bool = false

    var body: some View {
        if !text.isEmpty {
            if inProgress {
                HStack(spacing: 6) {
                    ProgressView().controlSize(.small)
                    Text(text)
                        .foregroundStyle(.secondary)
                }
                .font(.callout)
            } else {
                Label(text, systemImage: failed ? "xmark.octagon.fill" : "checkmark.circle.fill")
                    .font(.callout)
                    .foregroundStyle(failed ? Color.red : Color.green)
                    .textSelection(.enabled)
            }
        }
    }
}

/// Scrollable, selectable activity log shared by the Diagnostics page and the Install sheet.
struct ActivityLogView: View {
    let log: String
    let emptyText: String
    var height: CGFloat = 200

    var body: some View {
        ScrollView {
            Text(log.isEmpty ? emptyText : log)
                .font(.system(.caption, design: .monospaced))
                .textSelection(.enabled)
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(6)
        }
        .frame(height: height)
        .background(Color(nsColor: .textBackgroundColor), in: RoundedRectangle(cornerRadius: 6, style: .continuous))
    }
}

/// Banner shown on any page while the boot watchdog has paused GPU acceleration.
struct BootWatchdogParkedBanner: View {
    @ObservedObject var model: GarnetAppModel
    let status: BootWatchdogStatus

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        GarnetCallout(
            kind: .warning,
            title: L10n.text(.diagParkedTitle, lang),
            message: L10n.format(.diagParkedBody, lang, status.failCount)
        ) {
            Button {
                model.resetBootWatchdog()
            } label: {
                Label(L10n.text(.diagParkedReset, lang), systemImage: "arrow.clockwise.circle.fill")
            }
            .buttonStyle(.borderedProminent)
            .disabled(model.isBusy)
            .help(L10n.text(.diagResetWatchdogNote, lang))

            Button {
                model.exportDiagnosticsOneClick()
            } label: {
                Label(L10n.text(.diagExportButton, lang), systemImage: "square.and.arrow.up")
            }
            .disabled(model.isExportingDiag)

            if model.isBusy || model.isExportingDiag {
                ProgressView().controlSize(.small)
            }
        }
        .padding(.horizontal, 20)
        .padding(.vertical, 10)
    }
}
