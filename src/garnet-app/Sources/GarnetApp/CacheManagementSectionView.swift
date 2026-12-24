// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
#if canImport(GarnetCore)
import GarnetCore
#endif

/// Garnet user shader cache inspection and cleanup.
struct CacheManagementSectionView: View {
    @ObservedObject var model: GarnetAppModel
    @State private var showClearCacheConfirm: Bool = false

    private var lang: ResolvedAppLanguage { model.resolvedLanguage }

    var body: some View {
        Section {
            if let st = model.cacheStatus {
                LabeledContent(L10n.text(.cacheSize, lang)) {
                    Text(CacheJanitor.formatByteCount(st.totalBytes))
                        .font(.system(.body, design: .monospaced))
                }
                LabeledContent(L10n.text(.cacheBudget, lang)) {
                    Text(L10n.format(.cacheBudgetValue, lang, CacheJanitor.formatByteCount(st.effectiveBudgetBytes), st.ttlDays))
                        .font(.system(.body, design: .monospaced))
                }
                LabeledContent(L10n.text(.cacheReclaimable, lang)) {
                    Text(CacheJanitor.formatByteCount(st.reclaimableBytes))
                        .font(.system(.body, design: .monospaced))
                        .foregroundStyle(st.reclaimableBytes > 0 ? Color.orange : Color.secondary)
                }
                LabeledContent(L10n.text(.cacheFreeDisk, lang)) {
                    if let free = st.freeDiskBytes {
                        Text(st.lowDiskPressure
                             ? L10n.format(.cacheLowDisk, lang, CacheJanitor.formatByteCount(free))
                             : CacheJanitor.formatByteCount(free))
                            .font(.system(.body, design: .monospaced))
                            .foregroundStyle(st.lowDiskPressure ? Color.orange : Color.secondary)
                    } else {
                        Text(L10n.text(.commonUnavailable, lang))
                            .foregroundStyle(.secondary)
                    }
                }

                Toggle(
                    L10n.text(.cacheAutoToggle, lang),
                    isOn: Binding(
                        get: { st.janitor.installed },
                        set: { enabled in
                            model.setCacheJanitorEnabled(enabled)
                        }
                    )
                )
                .disabled(model.isRunningCacheAction)
                .help(L10n.text(.cacheAutoNote, lang))

                LabeledContent(L10n.text(.cacheAutoCleanup, lang)) {
                    Text(janitorStatusLabel(st.janitor))
                        .foregroundStyle(janitorStatusColor(st.janitor))
                }

                HStack(spacing: 10) {
                    StatusMessage(text: model.cacheActionMessage, failed: model.cacheActionFailed, inProgress: model.isRunningCacheAction)
                    Spacer()
                    Button(L10n.text(.commonRefresh, lang)) {
                        model.refreshCacheStatus()
                    }
                    .disabled(model.isRunningCacheAction)

                    Button(role: .destructive) {
                        showClearCacheConfirm = true
                    } label: {
                        Label(L10n.text(.cacheClearActive, lang), systemImage: "trash")
                    }
                    .disabled(model.isRunningCacheAction)
                    .help(L10n.text(.cacheNote, lang))

                    Button {
                        model.pruneOldCaches()
                    } label: {
                        Label(L10n.text(.cacheRemoveOld, lang), systemImage: "scissors")
                    }
                    .disabled(model.isRunningCacheAction)
                }
            } else if model.isLoadingCacheStatus {
                HStack(spacing: 8) {
                    ProgressView().controlSize(.small)
                    Text(L10n.text(.cacheChecking, lang))
                        .foregroundStyle(.secondary)
                }
            } else {
                HStack(spacing: 12) {
                    Text(L10n.text(.cacheUnavailable, lang))
                        .foregroundStyle(.secondary)
                    Spacer()
                    Button(L10n.text(.commonRetry, lang)) {
                        model.refreshCacheStatus()
                    }
                    .disabled(model.isRunningCacheAction)
                }
                StatusMessage(text: model.cacheActionMessage, failed: model.cacheActionFailed, inProgress: model.isRunningCacheAction)
            }
        } header: {
            Text(L10n.text(.cacheSection, lang))
        }
        .confirmationDialog(
            L10n.text(.cacheClearTitle, lang),
            isPresented: $showClearCacheConfirm,
            titleVisibility: .visible
        ) {
            Button(L10n.text(.cacheClearConfirm, lang), role: .destructive) {
                model.clearActiveCaches()
            }
            Button(L10n.text(.commonCancel, lang), role: .cancel) {}
        } message: {
            Text(L10n.text(.cacheClearMessage, lang))
        }
    }

    private func janitorStatusLabel(_ st: CacheJanitorAgentStatus) -> String {
        if st.isSymlink { return L10n.text(.cacheJanitorBlocked, lang) }
        if st.installed && st.loaded { return L10n.text(.cacheJanitorActive, lang) }
        if st.installed { return L10n.text(.cacheJanitorInstalled, lang) }
        return L10n.text(.cacheJanitorOff, lang)
    }

    private func janitorStatusColor(_ st: CacheJanitorAgentStatus) -> Color {
        if st.isSymlink { return .red }
        if st.installed && st.loaded { return .green }
        if st.installed { return .orange }
        return .secondary
    }
}
