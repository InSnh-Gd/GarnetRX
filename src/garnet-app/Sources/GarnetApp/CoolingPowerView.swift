// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
#if canImport(GarnetCore)
import GarnetCore
#endif

/// Live fan control, Zero-RPM, fan curves, and the OverDrive / PPT power limit.
struct CoolingPowerView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var showClearSavedTuningConfirm = false
    @State private var fanTargetPct: Double = 50.0
    @State private var fanSliderInitialized = false
    @State private var odCurveSpecText: String = ""
    @State private var odCurveInitialized = false
    @State private var odCurveValidationError: String?
    @State private var odZeroRpmEnable = false
    @State private var odZeroRpmStopTempC = 0
    @State private var odZeroRpmHysteresisC = 0
    @State private var odZeroRpmInitialized = false
    @State private var odPptOffsetPct: Double = 0.0
    @State private var odPptInitialized = false

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        VStack(spacing: 0) {
            PageHeader(
                title: L10n.text(.coolTitle, lang),
                subtitle: L10n.text(.coolSubtitle, lang)
            ) {
                Button(L10n.text(.commonRefresh, lang)) { model.refreshAll() }
                    .disabled(model.isBusy)
            }
            Divider()

            Form {
                if let fan = model.runtimeStatus?.fanStatus {
                    fanControlSection(fan)
                } else if let saved = model.savedTuningStatus,
                          saved.profileExists || saved.daemon.installed {
                    savedTuningFallbackSection(saved)
                } else {
                    Section {
                        HStack(spacing: 8) {
                            ProgressView().controlSize(.small)
                            Text(L10n.text(.coolWaitingForGPU, lang))
                                .font(.caption)
                                .foregroundColor(.secondary)
                        }
                    }
                }
            }
            .formStyle(.grouped)
            .confirmationDialog(
                L10n.text(.coolClearSavedTitle, lang),
                isPresented: $showClearSavedTuningConfirm,
                titleVisibility: .visible
            ) {
                Button(L10n.text(.coolClearSavedConfirm, lang), role: .destructive) {
                    model.clearSavedTuningProfile()
                }
                Button(L10n.text(.commonCancel, lang), role: .cancel) {}
            } message: {
                Text(L10n.text(.coolClearSavedMessage, lang))
            }
        }
    }

    // MARK: - Fan control

    @ViewBuilder
    private func fanControlSection(_ fan: GarnetFanSnapshot) -> some View {
        let bounds = fan.sliderBounds
        let lo = Double(bounds.lowerBound)
        let hi = Double(max(bounds.lowerBound + 1, bounds.upperBound))
        let effectiveTarget = min(hi, max(lo, fanSliderInitialized ? fanTargetPct : Double(fan.userPct > 0 ? fan.userPct : bounds.lowerBound)))

        Section {
            Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
                GridRow {
                    Text(L10n.text(.coolMode, lang)).bold()
                    Text(fan.modeDisplayLabel)
                        .foregroundColor(fan.overrideActive ? .orange : (fan.allowed ? .primary : .secondary))
                    Text(L10n.text(.coolCurrentSpeed, lang)).bold()
                    Text("\(fan.fanRPM.map { "\($0) RPM" } ?? L10n.text(.commonNotApplicable, lang)) (\(fan.fanPWMPct.map { "\($0)%" } ?? L10n.text(.commonNotApplicable, lang)))")
                        .font(.system(.caption, design: .monospaced))
                }
                GridRow {
                    Text(L10n.text(.coolSafeRange, lang)).bold()
                    Text(L10n.format(.coolRangeValue, lang, bounds.lowerBound, bounds.upperBound))
                        .font(.system(.caption, design: .monospaced))
                    Text(L10n.text(.coolControlSource, lang)).bold()
                    Text(fan.source)
                        .font(.system(.caption, design: .monospaced))
                        .foregroundColor(.secondary)
                }
            }
            .font(.caption)

            if fan.allowed {
                HStack(spacing: 12) {
                    Text(L10n.text(.coolTargetSpeed, lang))
                        .font(.caption)
                    Slider(
                        value: Binding(
                            get: { effectiveTarget },
                            set: {
                                fanSliderInitialized = true
                                fanTargetPct = $0.rounded()
                            }
                        ),
                        in: lo...hi,
                        step: 1
                    )
                    .disabled(model.isBusy)
                    Text(L10n.format(.coolPercentValue, lang, Int(effectiveTarget.rounded())))
                        .font(.system(.caption, design: .monospaced))
                        .frame(width: 40, alignment: .trailing)
                    Button(L10n.text(.coolApplyFanSpeed, lang)) {
                        model.setFanSpeed(pct: Int(effectiveTarget.rounded()))
                    }
                    .disabled(model.isBusy)
                    Button(L10n.text(.coolRestoreAuto, lang)) {
                        fanSliderInitialized = false
                        model.resetFanAuto()
                    }
                    .disabled(model.isBusy)
                }
                Text(L10n.text(.coolManualFloorNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
            } else {
                Text(L10n.format(.coolManualUnavailable, lang, fan.reason ?? "read-only"))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            if fan.allowed || (fan.od?.available == true) {
                VStack(alignment: .leading, spacing: 2) {
                    Toggle(L10n.text(.coolPersistToggle, lang), isOn: $model.persistFanSettingsAcrossReboots)
                        .disabled(model.isBusy)
                    Text(L10n.text(.coolPersistNote, lang))
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
            }

            if let od = fan.od, od.available {
                overDriveControls(od)
            }

            if let saved = model.savedTuningStatus {
                Divider()
                savedTuningStatusBlock(saved, allowApplyNow: fan.allowed || (fan.od?.available == true))
            }
        } header: {
            Text(L10n.text(.coolFanSection, lang))
        }
    }

    @ViewBuilder
    private func savedTuningFallbackSection(_ saved: GarnetTuningSavedStatus) -> some View {
        Section {
            savedTuningStatusBlock(saved, allowApplyNow: false)
        } header: {
            Text(L10n.text(.coolSavedProfileTitle, lang))
        }
    }

    @ViewBuilder
    private func savedTuningStatusBlock(_ saved: GarnetTuningSavedStatus, allowApplyNow: Bool) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            if let loadErr = saved.profileLoadError {
                Label(L10n.format(.coolSavedProfileInvalid, lang, loadErr), systemImage: "xmark.octagon.fill")
                    .font(.caption)
                    .foregroundColor(.red)
            } else if let file = saved.profileFile, !file.profiles.isEmpty {
                HStack(spacing: 8) {
                    Label(
                        file.profiles.count == 1
                            ? L10n.text(.coolSavedBootProfileOne, lang)
                            : L10n.format(.coolSavedBootProfileMany, lang, file.profiles.count),
                        systemImage: "checkmark.circle.fill"
                    )
                    .font(.caption).bold()
                    .foregroundColor(.green)

                    Text(daemonLabel(saved.daemon))
                        .font(.caption)
                        .foregroundColor(daemonColor(saved.daemon))
                    Spacer()
                }

                ForEach(file.profiles.indices, id: \.self) { idx in
                    Text(profileSummaryLine(file.profiles[idx]))
                        .font(.system(.caption, design: .monospaced))
                        .foregroundColor(.secondary)
                        .textSelection(.enabled)
                }
            } else {
                HStack(spacing: 8) {
                    Text(L10n.text(.coolNoSavedProfile, lang))
                        .font(.caption)
                        .foregroundColor(.secondary)
                    if saved.daemon.installed || saved.daemon.isSymlink {
                        Text(daemonLabel(saved.daemon))
                            .font(.caption)
                            .foregroundColor(daemonColor(saved.daemon))
                    }
                    Spacer()
                }
            }

            if saved.profileExists || saved.daemon.installed || saved.daemon.isSymlink {
                HStack(spacing: 10) {
                    if allowApplyNow {
                        Button {
                            model.applySavedTuningProfile()
                        } label: {
                            Label(L10n.text(.coolApplySavedNow, lang), systemImage: "play.circle")
                        }
                        .controlSize(.small)
                        .disabled(model.isBusy || saved.profileFile == nil)
                    }

                    Button(role: .destructive) {
                        showClearSavedTuningConfirm = true
                    } label: {
                        Label(L10n.text(.coolClearSavedProfile, lang), systemImage: "trash")
                    }
                    .controlSize(.small)
                    .disabled(model.isBusy)

                    Spacer()
                }
            }
        }
    }

    private func daemonLabel(_ daemon: GarnetFanDaemonStatus) -> String {
        if daemon.isSymlink { return L10n.text(.coolBootDaemonBlocked, lang) }
        if daemon.installed && daemon.loaded { return L10n.text(.coolBootDaemonActive, lang) }
        if daemon.installed { return L10n.text(.coolBootDaemonInstalled, lang) }
        return L10n.text(.coolBootDaemonMissing, lang)
    }

    private func daemonColor(_ daemon: GarnetFanDaemonStatus) -> Color {
        if daemon.isSymlink { return .red }
        if daemon.installed { return .green }
        return .orange
    }

    private func profileSummaryLine(_ profile: GarnetGpuTuningProfile) -> String {
        var parts: [String] = []
        if let curve = profile.fanCurve {
            parts.append("curve=\(curve.formatSpec())")
        }
        if let floor = profile.fanFloorPct {
            parts.append("floor=\(floor)%")
        }
        if let zr = profile.zeroRpm {
            if zr.enable {
                let stopText = zr.stopTempC.map { "\($0)C" } ?? "stock"
                parts.append("zero-rpm=on(\(stopText), hyst=\(zr.hysteresisC)C)")
            } else {
                parts.append("zero-rpm=off")
            }
        }
        if let ppt = profile.pptOffsetPct {
            parts.append("ppt=\(ppt > 0 ? "+" : "")\(ppt)%")
        }
        let body = parts.isEmpty ? L10n.text(.coolProfileEmpty, lang) : parts.joined(separator: ", ")
        return "\(profile.gpu.displayLabel): \(body)"
    }

    // MARK: - OverDrive

    @ViewBuilder
    private func overDriveControls(_ od: GarnetOdSnapshot) -> some View {
        let defaultCurveSpec = od.curvePoints.isEmpty
            ? ""
            : GarnetFanCurve(points: od.curvePoints).formatSpec()
        let activeCurveSpec = odCurveInitialized ? odCurveSpecText : defaultCurveSpec
        let safeStopMax = min(od.tempMaxC, GarnetFanControl.safeZeroRpmStopMaxC)
        let stopLo = min(od.tempMinC, safeStopMax)
        let stopHi = max(stopLo, safeStopMax)
        let activeZeroEnable = odZeroRpmInitialized ? odZeroRpmEnable : od.zeroRpmEnable
        let activeStopTemp = min(stopHi, max(stopLo, odZeroRpmInitialized ? odZeroRpmStopTempC : (od.zeroRpmStopTempC > 0 ? od.zeroRpmStopTempC : od.baselineZeroRpmStopTempC)))
        let activeHyst = min(GarnetFanControl.maxZeroRpmHysteresisC, max(0, odZeroRpmInitialized ? odZeroRpmHysteresisC : od.zeroRpmHysteresisC))
        let pptLo = Double(od.pptMinPct)
        let pptHi = Double(max(od.pptMinPct + 1, od.pptMaxPct))
        let activePpt = min(pptHi, max(pptLo, odPptInitialized ? odPptOffsetPct : Double(od.pptOffsetPct)))

        DisclosureGroup(L10n.text(.coolCurvePower, lang)) {
            VStack(alignment: .leading, spacing: 10) {
                if od.allowed && od.fanCurveSupported {
                    VStack(alignment: .leading, spacing: 4) {
                        Text(L10n.format(.coolCurveLabel, lang, od.tempMinC, od.tempMaxC, od.pwmMinPct, od.pwmMaxPct))
                            .font(.caption).bold()
                        HStack(spacing: 8) {
                            TextField(
                                L10n.text(.coolCurvePlaceholder, lang),
                                text: Binding(
                                    get: { activeCurveSpec },
                                    set: {
                                        odCurveInitialized = true
                                        odCurveSpecText = $0
                                        odCurveValidationError = nil
                                    }
                                )
                            )
                            .font(.system(.caption, design: .monospaced))
                            .textFieldStyle(.roundedBorder)
                            .disabled(model.isBusy)

                            Button(L10n.text(.coolApplyCurve, lang)) {
                                do {
                                    let parsed = try GarnetFanControl.parseFanCurveSpec(activeCurveSpec)
                                    try GarnetFanControl.validateFanCurve(
                                        parsed,
                                        tempMin: od.tempMinC,
                                        tempMax: od.tempMaxC,
                                        pwmMin: od.pwmMinPct,
                                        pwmMax: od.pwmMaxPct
                                    )
                                    odCurveValidationError = nil
                                    model.setFanCurve(parsed)
                                } catch {
                                    odCurveValidationError = error.localizedDescription
                                }
                            }
                            .disabled(model.isBusy)
                        }
                        if let err = odCurveValidationError {
                            Text(err)
                                .font(.caption)
                                .foregroundColor(.red)
                        }
                    }
                }

                if od.allowed && od.zeroRpmSupported {
                    VStack(alignment: .leading, spacing: 4) {
                        Text(L10n.format(.coolZeroRpmLabel, lang, stopLo, stopHi, od.baselineZeroRpmStopTempC))
                            .font(.caption).bold()
                        HStack(spacing: 12) {
                            Toggle(L10n.text(.coolEnableZeroRpm, lang), isOn: Binding(
                                get: { activeZeroEnable },
                                set: {
                                    odZeroRpmInitialized = true
                                    odZeroRpmEnable = $0
                                }
                            ))
                            .font(.caption)
                            .disabled(model.isBusy)

                            Stepper(L10n.format(.coolStopTemp, lang, activeStopTemp), value: Binding(
                                get: { activeStopTemp },
                                set: {
                                    odZeroRpmInitialized = true
                                    odZeroRpmStopTempC = $0
                                }
                            ), in: stopLo...stopHi)
                            .font(.caption)
                            .disabled(model.isBusy)

                            Stepper(L10n.format(.coolHysteresis, lang, activeHyst), value: Binding(
                                get: { activeHyst },
                                set: {
                                    odZeroRpmInitialized = true
                                    odZeroRpmHysteresisC = $0
                                }
                            ), in: 0...GarnetFanControl.maxZeroRpmHysteresisC)
                            .font(.caption)
                            .disabled(model.isBusy)

                            Button(L10n.text(.coolApplyZeroRpm, lang)) {
                                model.setFanZeroRpm(
                                    enable: activeZeroEnable,
                                    stopTempC: activeStopTemp,
                                    hysteresisC: activeHyst
                                )
                            }
                            .disabled(model.isBusy)
                        }
                    }
                } else {
                    Text(L10n.text(.coolZeroRpmUnavailable, lang))
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                if od.pptAllowed && od.pptSupported && od.pptMinPct < od.pptMaxPct {
                    VStack(alignment: .leading, spacing: 4) {
                        Text(L10n.format(.coolPptLabel, lang, od.pptMinPct, od.pptMaxPct))
                            .font(.caption).bold()
                        HStack(spacing: 12) {
                            Slider(
                                value: Binding(
                                    get: { activePpt },
                                    set: {
                                        odPptInitialized = true
                                        odPptOffsetPct = $0.rounded()
                                    }
                                ),
                                in: pptLo...pptHi,
                                step: 1
                            )
                            .disabled(model.isBusy)

                            let roundedPpt = Int(activePpt.rounded())
                            Text(L10n.format(.coolPptValue, lang, roundedPpt > 0 ? "+" : "", roundedPpt))
                                .font(.system(.caption, design: .monospaced))
                                .frame(width: 48, alignment: .trailing)

                            Button(L10n.text(.coolApplyPowerLimit, lang)) {
                                model.setPptLimit(offsetPct: Int(activePpt.rounded()))
                            }
                            .disabled(model.isBusy)

                            Button(L10n.text(.coolResetPowerLimit, lang)) {
                                odPptInitialized = false
                                model.resetPptLimit()
                            }
                            .disabled(model.isBusy)
                        }
                    }
                } else {
                    Text(L10n.text(.coolPptUnavailable, lang))
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                if od.allowed || od.pptAllowed {
                    HStack {
                        Text(L10n.format(.coolS3Reapply, lang, od.s3ReapplyCount))
                            .font(.caption)
                            .foregroundColor(.secondary)
                        Spacer()
                        Button(L10n.text(.coolResetStock, lang)) {
                            fanSliderInitialized = false
                            odCurveInitialized = false
                            odZeroRpmInitialized = false
                            odPptInitialized = false
                            odCurveValidationError = nil
                            model.resetOdStock()
                        }
                        .disabled(model.isBusy)
                    }
                }
            }
            .padding(.top, 6)
        }
        .font(.caption)
    }
}
