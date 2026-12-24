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
        Form {
            if let fan = model.runtimeStatus?.fanStatus {
                fanSection(fan)
                if let od = fan.od, od.available {
                    overDriveSections(od)
                }
                startupSection(fan)
            } else if let saved = model.savedTuningStatus,
                      saved.profileExists || saved.daemon.installed {
                Section {
                    savedTuningStatusBlock(saved, allowApplyNow: false)
                } header: {
                    Text(L10n.text(.coolSavedProfileTitle, lang))
                }
            } else {
                Section {
                    HStack(spacing: 8) {
                        ProgressView().controlSize(.small)
                        Text(L10n.text(.coolWaitingForGPU, lang))
                            .foregroundStyle(.secondary)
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

    // MARK: - Fan

    @ViewBuilder
    private func fanSection(_ fan: GarnetFanSnapshot) -> some View {
        let bounds = fan.sliderBounds
        let lo = Double(bounds.lowerBound)
        let hi = Double(max(bounds.lowerBound + 1, bounds.upperBound))
        let effectiveTarget = min(hi, max(lo, fanSliderInitialized ? fanTargetPct : Double(fan.userPct > 0 ? fan.userPct : bounds.lowerBound)))

        Section {
            LabeledContent(L10n.text(.coolMode, lang)) {
                Text(L10n.fanMode(fan, lang))
                    .foregroundStyle(fan.overrideActive ? Color.orange : (fan.allowed ? Color.primary : Color.secondary))
            }
            LabeledContent(L10n.text(.coolCurrentSpeed, lang)) {
                Text("\(fan.fanRPM.map { "\($0) RPM" } ?? L10n.text(.commonNotApplicable, lang)) (\(fan.fanPWMPct.map { "\($0)%" } ?? L10n.text(.commonNotApplicable, lang)))")
                    .font(.system(.body, design: .monospaced))
            }
            LabeledContent(L10n.text(.coolSafeRange, lang)) {
                Text(L10n.format(.coolRangeValue, lang, bounds.lowerBound, bounds.upperBound))
                    .font(.system(.body, design: .monospaced))
            }
            LabeledContent(L10n.text(.coolControlSource, lang)) {
                Text(fan.source)
                    .font(.system(.body, design: .monospaced))
                    .foregroundStyle(.secondary)
                    .textSelection(.enabled)
            }

            if fan.allowed {
                LabeledContent(L10n.text(.coolTargetSpeed, lang)) {
                    HStack(spacing: 8) {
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
                            .font(.system(.body, design: .monospaced))
                            .frame(width: 44, alignment: .trailing)
                    }
                }

                HStack(spacing: 10) {
                    Spacer()
                    Button(L10n.text(.coolRestoreAuto, lang)) {
                        fanSliderInitialized = false
                        model.resetFanAuto()
                    }
                    .disabled(model.isBusy)
                    Button(L10n.text(.coolApplyFanSpeed, lang)) {
                        model.setFanSpeed(pct: Int(effectiveTarget.rounded()))
                    }
                    .buttonStyle(.borderedProminent)
                    .disabled(model.isBusy)
                }
            } else {
                Label(
                    L10n.format(.coolManualUnavailable, lang, fan.reason ?? L10n.text(.commonReadOnly, lang)),
                    systemImage: "lock"
                )
                .foregroundStyle(.secondary)
            }
        } header: {
            Text(L10n.text(.coolFanSection, lang))
        } footer: {
            if fan.allowed {
                Text(L10n.text(.coolManualFloorNote, lang))
            }
        }
    }

    // MARK: - OverDrive

    @ViewBuilder
    private func overDriveSections(_ od: GarnetOdSnapshot) -> some View {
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

        if od.allowed && od.fanCurveSupported {
            Section {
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
                .font(.system(.body, design: .monospaced))
                .textFieldStyle(.roundedBorder)
                .disabled(model.isBusy)

                if let err = odCurveValidationError {
                    Label(err, systemImage: "xmark.octagon.fill")
                        .font(.callout)
                        .foregroundStyle(.red)
                }

                HStack {
                    Spacer()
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
                    .buttonStyle(.borderedProminent)
                    .disabled(model.isBusy)
                }
            } header: {
                Text(L10n.text(.coolCurveSection, lang))
            } footer: {
                Text(L10n.format(.coolCurveLabel, lang, od.tempMinC, od.tempMaxC, od.pwmMinPct, od.pwmMaxPct))
            }
        }

        Section {
            if od.allowed && od.zeroRpmSupported {
                Toggle(L10n.text(.coolEnableZeroRpm, lang), isOn: Binding(
                    get: { activeZeroEnable },
                    set: {
                        odZeroRpmInitialized = true
                        odZeroRpmEnable = $0
                    }
                ))
                .disabled(model.isBusy)

                Stepper(L10n.format(.coolStopTemp, lang, activeStopTemp), value: Binding(
                    get: { activeStopTemp },
                    set: {
                        odZeroRpmInitialized = true
                        odZeroRpmStopTempC = $0
                    }
                ), in: stopLo...stopHi)
                .disabled(model.isBusy)

                Stepper(L10n.format(.coolHysteresis, lang, activeHyst), value: Binding(
                    get: { activeHyst },
                    set: {
                        odZeroRpmInitialized = true
                        odZeroRpmHysteresisC = $0
                    }
                ), in: 0...GarnetFanControl.maxZeroRpmHysteresisC)
                .disabled(model.isBusy)

                HStack {
                    Spacer()
                    Button(L10n.text(.coolApplyZeroRpm, lang)) {
                        model.setFanZeroRpm(
                            enable: activeZeroEnable,
                            stopTempC: activeStopTemp,
                            hysteresisC: activeHyst
                        )
                    }
                    .buttonStyle(.borderedProminent)
                    .disabled(model.isBusy)
                }
            } else {
                Text(L10n.text(.coolZeroRpmUnavailable, lang))
                    .foregroundStyle(.secondary)
            }
        } header: {
            Text(L10n.text(.coolZeroRpmSection, lang))
        } footer: {
            if od.allowed && od.zeroRpmSupported {
                Text(L10n.format(.coolZeroRpmLabel, lang, stopLo, stopHi, od.baselineZeroRpmStopTempC))
            }
        }

        Section {
            if od.pptAllowed && od.pptSupported && od.pptMinPct < od.pptMaxPct {
                let roundedPpt = Int(activePpt.rounded())
                LabeledContent(L10n.text(.coolPptOffset, lang)) {
                    HStack(spacing: 8) {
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
                        Text(L10n.format(.coolPptValue, lang, roundedPpt > 0 ? "+" : "", roundedPpt))
                            .font(.system(.body, design: .monospaced))
                            .frame(width: 52, alignment: .trailing)
                    }
                }

                HStack(spacing: 10) {
                    Spacer()
                    Button(L10n.text(.coolResetPowerLimit, lang)) {
                        odPptInitialized = false
                        model.resetPptLimit()
                    }
                    .disabled(model.isBusy)
                    Button(L10n.text(.coolApplyPowerLimit, lang)) {
                        model.setPptLimit(offsetPct: Int(activePpt.rounded()))
                    }
                    .buttonStyle(.borderedProminent)
                    .disabled(model.isBusy)
                }
            } else {
                Text(L10n.text(.coolPptUnavailable, lang))
                    .foregroundStyle(.secondary)
            }
        } header: {
            Text(L10n.text(.coolPptSection, lang))
        } footer: {
            if od.pptAllowed && od.pptSupported && od.pptMinPct < od.pptMaxPct {
                Text(L10n.format(.coolPptLabel, lang, od.pptMinPct, od.pptMaxPct))
            }
        }
    }

    // MARK: - Startup restore and defaults

    @ViewBuilder
    private func startupSection(_ fan: GarnetFanSnapshot) -> some View {
        let tunable = fan.allowed || (fan.od?.available == true)
        let od = fan.od
        let canResetStock = (od?.available == true) && ((od?.allowed == true) || (od?.pptAllowed == true))

        if tunable || model.savedTuningStatus != nil || canResetStock {
            Section {
                if tunable {
                    Toggle(L10n.text(.coolPersistToggle, lang), isOn: $model.persistFanSettingsAcrossReboots)
                        .disabled(model.isBusy)
                        .help(L10n.text(.coolPersistNote, lang))
                }

                if let od, od.available, od.s3ReapplyCount > 0 {
                    LabeledContent(L10n.text(.coolS3ReapplyLabel, lang)) {
                        Text(L10n.format(.coolS3Reapply, lang, od.s3ReapplyCount))
                            .foregroundStyle(.secondary)
                    }
                }

                if let saved = model.savedTuningStatus {
                    savedTuningStatusBlock(saved, allowApplyNow: tunable)
                }

                if canResetStock {
                    HStack {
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
            } header: {
                Text(L10n.text(.coolStartupSection, lang))
            }
        }
    }

    @ViewBuilder
    private func savedTuningStatusBlock(_ saved: GarnetTuningSavedStatus, allowApplyNow: Bool) -> some View {
        if let loadErr = saved.profileLoadError {
            Label(L10n.format(.coolSavedProfileInvalid, lang, loadErr), systemImage: "xmark.octagon.fill")
                .font(.callout)
                .foregroundStyle(.red)
        } else if let file = saved.profileFile, !file.profiles.isEmpty {
            LabeledContent(
                file.profiles.count == 1
                    ? L10n.text(.coolSavedBootProfileOne, lang)
                    : L10n.format(.coolSavedBootProfileMany, lang, file.profiles.count)
            ) {
                Label(daemonLabel(saved.daemon), systemImage: daemonSymbol(saved.daemon))
                    .foregroundStyle(daemonColor(saved.daemon))
            }

            ForEach(file.profiles.indices, id: \.self) { idx in
                LabeledContent(file.profiles[idx].gpu.displayLabel) {
                    Text(profileSummaryLine(file.profiles[idx]))
                        .foregroundStyle(.secondary)
                        .textSelection(.enabled)
                }
            }
        } else {
            LabeledContent(L10n.text(.coolNoSavedProfile, lang)) {
                if saved.daemon.installed || saved.daemon.isSymlink {
                    Label(daemonLabel(saved.daemon), systemImage: daemonSymbol(saved.daemon))
                        .foregroundStyle(daemonColor(saved.daemon))
                }
            }
        }

        if saved.profileExists || saved.daemon.installed || saved.daemon.isSymlink {
            HStack(spacing: 10) {
                Spacer()
                Button(role: .destructive) {
                    showClearSavedTuningConfirm = true
                } label: {
                    Label(L10n.text(.coolClearSavedProfile, lang), systemImage: "trash")
                }
                .disabled(model.isBusy)

                if allowApplyNow {
                    Button {
                        model.applySavedTuningProfile()
                    } label: {
                        Label(L10n.text(.coolApplySavedNow, lang), systemImage: "play.circle")
                    }
                    .disabled(model.isBusy || saved.profileFile == nil)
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

    private func daemonSymbol(_ daemon: GarnetFanDaemonStatus) -> String {
        if daemon.isSymlink { return "xmark.octagon.fill" }
        if daemon.installed { return "checkmark.circle.fill" }
        return "exclamationmark.triangle.fill"
    }

    private func daemonColor(_ daemon: GarnetFanDaemonStatus) -> Color {
        if daemon.isSymlink { return .red }
        if daemon.installed { return .green }
        return .orange
    }

    /// Localized one-line summary of a saved GPU profile; the raw curve spec stays as typed.
    private func profileSummaryLine(_ profile: GarnetGpuTuningProfile) -> String {
        var parts: [String] = []
        if let curve = profile.fanCurve {
            parts.append(L10n.format(.coolSumCurve, lang, curve.formatSpec()))
        }
        if let floor = profile.fanFloorPct {
            parts.append(L10n.format(.coolSumFloor, lang, floor))
        }
        if let zr = profile.zeroRpm {
            if zr.enable {
                let stopText = zr.stopTempC.map { "\($0) °C" } ?? L10n.text(.coolSumStockStop, lang)
                parts.append(L10n.format(.coolSumZeroOn, lang, stopText, zr.hysteresisC))
            } else {
                parts.append(L10n.text(.coolSumZeroOff, lang))
            }
        }
        if let ppt = profile.pptOffsetPct {
            parts.append(L10n.format(.coolSumPpt, lang, ppt > 0 ? "+" : "", ppt))
        }
        return parts.isEmpty ? L10n.text(.coolProfileEmpty, lang) : parts.joined(separator: " · ")
    }
}
