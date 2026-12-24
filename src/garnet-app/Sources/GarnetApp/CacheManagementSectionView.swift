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
            Text(L10n.text(.cacheNote, lang))
                .font(.caption)
                .foregroundColor(.secondary)

            if let st = model.cacheStatus {
                Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
                    GridRow {
                        Text(L10n.text(.cacheSize, lang)).bold()
                        Text(CacheJanitor.formatByteCount(st.totalBytes))
                            .font(.system(.caption, design: .monospaced))
                        Text(L10n.text(.cacheBudget, lang)).bold()
                        Text(L10n.format(.cacheBudgetValue, lang, CacheJanitor.formatByteCount(st.effectiveBudgetBytes), st.ttlDays))
                            .font(.system(.caption, design: .monospaced))
                    }
                    GridRow {
                        Text(L10n.text(.cacheReclaimable, lang)).bold()
                        Text(CacheJanitor.formatByteCount(st.reclaimableBytes))
                            .font(.system(.caption, design: .monospaced))
                            .foregroundColor(st.reclaimableBytes > 0 ? .orange : .secondary)
                        Text(L10n.text(.cacheFreeDisk, lang)).bold()
                        if let free = st.freeDiskBytes {
                            Text(st.lowDiskPressure
                                 ? L10n.format(.cacheLowDisk, lang, CacheJanitor.formatByteCount(free))
                                 : CacheJanitor.formatByteCount(free))
                                .font(.system(.caption, design: .monospaced))
                                .foregroundColor(st.lowDiskPressure ? .orange : .secondary)
                        } else {
                            Text(L10n.text(.commonUnavailable, lang))
                                .font(.caption)
                                .foregroundColor(.secondary)
                        }
                    }
                    GridRow {
                        Text(L10n.text(.cacheAutoCleanup, lang)).bold()
                        Text(janitorStatusLabel(st.janitor))
                            .foregroundColor(janitorStatusColor(st.janitor))
                            .gridCellColumns(3)
                    }
                }
                .font(.caption)

                VStack(alignment: .leading, spacing: 2) {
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
                    Text(L10n.text(.cacheAutoNote, lang))
                        .font(.caption)
                        .foregroundColor(.secondary)
                }

                HStack(spacing: 12) {
                    Button {
                        model.pruneOldCaches()
                    } label: {
                        Label(L10n.text(.cacheRemoveOld, lang), systemImage: "scissors")
                    }
                    .disabled(model.isRunningCacheAction)

                    Button(role: .destructive) {
                        showClearCacheConfirm = true
                    } label: {
                        Label(L10n.text(.cacheClearActive, lang), systemImage: "trash")
                    }
                    .disabled(model.isRunningCacheAction)

                    Button(L10n.text(.commonRefresh, lang)) {
                        model.refreshCacheStatus()
                    }
                    .disabled(model.isRunningCacheAction)

                    if model.isRunningCacheAction {
                        ProgressView().controlSize(.small)
                    }
                    Spacer()
                }
            } else if model.isLoadingCacheStatus {
                HStack(spacing: 8) {
                    ProgressView().controlSize(.small)
                    Text(L10n.text(.cacheChecking, lang))
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
            } else {
                HStack(spacing: 12) {
                    Text(L10n.text(.cacheUnavailable, lang))
                        .font(.caption)
                        .foregroundColor(.secondary)
                    Button(L10n.text(.commonRetry, lang)) {
                        model.refreshCacheStatus()
                    }
                    .disabled(model.isRunningCacheAction)
                    Spacer()
                }
            }

            if !model.cacheActionMessage.isEmpty {
                Text(model.cacheActionMessage)
                    .font(.caption)
                    .foregroundColor(model.cacheActionFailed ? .red : .green)
                    .textSelection(.enabled)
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
