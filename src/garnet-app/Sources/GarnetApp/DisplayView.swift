// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
#if canImport(GarnetCore)
import GarnetCore
#endif

/// Live rotation and HDR10 reference white. Boot-time display flags stay on OpenCore & EFI so a
/// plist rewrite never hides inside this page.
struct DisplayView: View {
    @ObservedObject var model: GarnetAppModel
    /// Live reference white chosen on this page. Kept apart from `displayOptions` so adjusting the
    /// live value never marks the OpenCore boot flags as unsaved.
    @State private var liveRefWhiteNits: Int?

    private static let refWhitePresets = [0, 250, 300, 350, 400, 500]
    private static let customPresetTag = -1

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    private var effectiveLiveNits: Int {
        liveRefWhiteNits ?? model.displayOptions.hdrRefWhiteNits
    }

    var body: some View {
        Form {
            rotationSection
            hdrSection
            bootFlagsSection
        }
        .formStyle(.grouped)
        .onAppear { model.refreshOnlineDisplays() }
    }

    // MARK: - Rotation

    private var rotationSection: some View {
        Section {
            if model.onlineDisplays.isEmpty {
                HStack {
                    Text(L10n.text(.dispNoDisplays, lang))
                        .foregroundStyle(.secondary)
                    Spacer()
                    Button(L10n.text(.dispRefreshDisplays, lang)) { model.refreshOnlineDisplays() }
                        .controlSize(.small)
                }
            } else {
                Picker(L10n.text(.dispTargetDisplay, lang), selection: Binding(
                    get: { model.selectedDisplayID ?? model.onlineDisplays.first?.displayID ?? 0 },
                    set: { id in
                        model.selectedDisplayID = id
                        if let selected = model.onlineDisplays.first(where: { $0.displayID == id }) {
                            model.displayRotationAngle = DisplayRotationAngle(rawValue: selected.rotationDegrees) ?? .deg0
                        }
                    }
                )) {
                    ForEach(model.onlineDisplays, id: \.displayID) { display in
                        Text(displayLabel(display)).tag(display.displayID)
                    }
                }

                Picker(L10n.text(.dispRotation, lang), selection: $model.displayRotationAngle) {
                    ForEach(DisplayRotationAngle.allCases, id: \.self) { angle in
                        Text("\(angle.rawValue)°").tag(angle)
                    }
                }
                .pickerStyle(.segmented)

                HStack(spacing: 10) {
                    StatusMessage(
                        text: model.displayRotationMessage,
                        failed: model.displayRotationFailed,
                        inProgress: model.isRotatingDisplay
                    )
                    Spacer()
                    Button(L10n.text(.dispRefreshDisplays, lang)) { model.refreshOnlineDisplays() }
                        .disabled(model.isRotatingDisplay)
                    Button {
                        guard let selected = selectedDisplay else { return }
                        model.rotateDisplay(selected, to: model.displayRotationAngle)
                    } label: {
                        Label(L10n.text(.dispApplyRotation, lang), systemImage: "rotate.right")
                    }
                    .buttonStyle(.borderedProminent)
                    .disabled(model.isBusy || model.isRotatingDisplay || selectedDisplay == nil || !(selectedDisplay?.canRotate ?? false))
                    .help(L10n.text(.dispRotationNote, lang))
                }
            }
        } header: {
            Text(L10n.text(.dispRotationTitle, lang))
        }
    }

    private var selectedDisplay: OnlineDisplaySnapshot? {
        model.onlineDisplays.first(where: { $0.displayID == model.selectedDisplayID })
            ?? model.onlineDisplays.first(where: { $0.isMain })
            ?? model.onlineDisplays.first
    }

    private func displayLabel(_ display: OnlineDisplaySnapshot) -> String {
        L10n.format(
            .dispDisplayLabel,
            lang,
            display.index,
            display.isMain ? L10n.text(.dispMainTag, lang) : "",
            display.width,
            display.height,
            display.rotationDegrees
        )
    }

    // MARK: - HDR reference white

    private var hdrSection: some View {
        Section {
            Picker(L10n.text(.dispHdrPreset, lang), selection: Binding<Int>(
                get: {
                    Self.refWhitePresets.contains(effectiveLiveNits) ? effectiveLiveNits : Self.customPresetTag
                },
                set: { preset in
                    guard preset != Self.customPresetTag else { return }
                    liveRefWhiteNits = preset
                }
            )) {
                ForEach(Self.refWhitePresets, id: \.self) { preset in
                    Text(preset == 0 ? L10n.text(.dispAutoShort, lang) : "\(preset)").tag(preset)
                }
                if !Self.refWhitePresets.contains(effectiveLiveNits) {
                    Text(L10n.text(.dispCustomNits, lang)).tag(Self.customPresetTag)
                }
            }
            .pickerStyle(.segmented)

            LabeledContent(L10n.text(.dispHdrCurrent, lang)) {
                HStack(spacing: 10) {
                    Slider(
                        value: Binding<Double>(
                            get: {
                                let cur = effectiveLiveNits
                                return Double(cur == 0 ? GarnetHdrRefWhiteControl.defaultNits : cur)
                            },
                            set: { raw in
                                let snapped = Int((raw / 5.0).rounded()) * 5
                                liveRefWhiteNits = (abs(snapped - GarnetHdrRefWhiteControl.defaultNits) <= 3)
                                    ? 0
                                    : GarnetHdrRefWhiteControl.normalizeBootArgNits(snapped)
                            }
                        ),
                        in: Double(GarnetHdrRefWhiteControl.minNits)...Double(GarnetHdrRefWhiteControl.maxNits),
                        step: 5
                    )
                    Text(effectiveLiveNits == 0
                         ? L10n.text(.dispAutoNits, lang)
                         : L10n.format(.dispNits, lang, effectiveLiveNits))
                        .font(.system(.body, design: .monospaced))
                        .frame(minWidth: 110, alignment: .trailing)
                }
            }

            HStack(spacing: 10) {
                if let liveErr = model.hdrRefWhiteLiveError {
                    StatusMessage(text: liveErr, failed: true)
                } else if let liveMsg = model.hdrRefWhiteLiveMessage {
                    StatusMessage(text: liveMsg)
                }
                Spacer()
                Button(L10n.text(.dispApplyLive, lang)) {
                    model.applyHdrRefWhiteLive(nits: effectiveLiveNits)
                }
                .buttonStyle(.borderedProminent)
                .disabled(model.isBusy)
            }
        } header: {
            Text(L10n.text(.dispHdrTitle, lang))
        } footer: {
            Text(L10n.text(.dispHdrNote, lang))
        }
    }

    // MARK: - Boot-arg pointer

    private var bootFlagsSection: some View {
        Section {
            if let st = model.runtimeStatus {
                LabeledContent(L10n.text(.dispConnectedDisplays, lang)) {
                    Text(st.multiDisplay.summary)
                        .foregroundStyle(.secondary)
                }
            }

            HStack {
                Text(L10n.text(.dispBootFlagsNote, lang))
                    .foregroundStyle(.secondary)
                Spacer()
                Button {
                    model.selectedSection = .opencore
                } label: {
                    Label(L10n.text(.dispOpenBootFlags, lang), systemImage: "checklist")
                }
            }
        } header: {
            Text(L10n.text(.dispBootFlagsTitle, lang))
        }
    }
}
