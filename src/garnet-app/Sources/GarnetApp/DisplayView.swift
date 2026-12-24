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

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        VStack(spacing: 0) {
            PageHeader(
                title: L10n.text(.dispTitle, lang),
                subtitle: L10n.text(.dispSubtitle, lang)
            ) {
                Button(L10n.text(.commonRefresh, lang)) { model.refreshAll() }
                    .disabled(model.isBusy)
            }
            Divider()

            Form {
                rotationSection
                hdrSection
                bootFlagsSection
            }
            .formStyle(.grouped)
            .onAppear { model.refreshOnlineDisplays() }
        }
    }

    // MARK: - Rotation

    private var rotationSection: some View {
        Section {
            if model.onlineDisplays.isEmpty {
                HStack {
                    Text(L10n.text(.dispNoDisplays, lang))
                        .font(.caption)
                        .foregroundColor(.secondary)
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
                    Button {
                        guard let selected = selectedDisplay else { return }
                        model.rotateDisplay(selected, to: model.displayRotationAngle)
                    } label: {
                        Label(L10n.text(.dispApplyRotation, lang), systemImage: "rotate.right")
                    }
                    .buttonStyle(.borderedProminent)
                    .disabled(model.isBusy || model.isRotatingDisplay || selectedDisplay == nil || !(selectedDisplay?.canRotate ?? false))

                    if model.isRotatingDisplay {
                        ProgressView().controlSize(.small)
                    }

                    Button(L10n.text(.dispRefreshDisplays, lang)) { model.refreshOnlineDisplays() }
                        .disabled(model.isRotatingDisplay)

                    Spacer()
                }

                if !model.displayRotationMessage.isEmpty {
                    Text(model.displayRotationMessage)
                        .font(.caption)
                        .foregroundColor(model.displayRotationFailed ? .red : .green)
                        .textSelection(.enabled)
                }

                Text(L10n.text(.dispRotationNote, lang))
                    .font(.caption)
                    .foregroundColor(.secondary)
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
            HStack {
                Text(L10n.text(.dispHdrTitle, lang))
                Spacer()
                Text(model.displayOptions.hdrRefWhiteNits == 0
                     ? L10n.text(.dispAutoNits, lang)
                     : L10n.format(.dispNits, lang, model.displayOptions.hdrRefWhiteNits))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            HStack(spacing: 6) {
                ForEach([0, 250, 300, 350, 400, 500], id: \.self) { preset in
                    Button(preset == 0 ? L10n.text(.dispAutoShort, lang) : "\(preset)") {
                        model.displayOptions.hdrRefWhiteNits = preset
                        model.markDisplayOptionsEdited()
                    }
                    .buttonStyle(.bordered)
                    .tint(model.displayOptions.hdrRefWhiteNits == preset ? .accentColor : .secondary)
                    .controlSize(.small)
                }
                Spacer()
                Button(L10n.text(.dispApplyLive, lang)) {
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

            Text(L10n.text(.dispHdrNote, lang))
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
        } header: {
            Text(L10n.text(.dispHdrTitle, lang))
        }
    }

    // MARK: - Boot-arg pointer

    private var bootFlagsSection: some View {
        Section {
            if let st = model.runtimeStatus {
                LabeledContent(L10n.text(.dispConnectedDisplays, lang)) {
                    Text(st.multiDisplay.summary)
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
            }

            Text(L10n.text(.dispBootFlagsNote, lang))
                .font(.caption)
                .foregroundColor(.secondary)

            Button {
                model.selectedSection = .opencore
            } label: {
                Label(L10n.text(.dispOpenBootFlags, lang), systemImage: "checklist")
            }
        } header: {
            Text(L10n.text(.dispBootFlagsTitle, lang))
        }
    }
}
