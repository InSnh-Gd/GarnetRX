// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Lightweight hideable menu bar HUD (NSStatusItem + NSPopover) and
// foreground-app automatic SMU profile switcher.

import AppKit
import SwiftUI
#if canImport(GarnetCore)
import GarnetCore
#endif

@MainActor
final class MenuBarHudController: NSObject {
    private static let visibleDefaultsKey = "GarnetShowMenuBarHud"

    private weak var model: GarnetAppModel?
    private var statusItem: NSStatusItem?
    private var popover: NSPopover?
    private var pollTimer: Timer?
    private var workspaceObserver: NSObjectProtocol?
    private var lastLiveTelemetry: GarnetLiveTelemetrySnapshot?
    private var lastAutoProfileName: String?
    private var lastAutoProfileStatus: String?

    var isHudVisible: Bool {
        get {
            if UserDefaults.standard.object(forKey: Self.visibleDefaultsKey) == nil {
                return true
            }
            return UserDefaults.standard.bool(forKey: Self.visibleDefaultsKey)
        }
        set {
            UserDefaults.standard.set(newValue, forKey: Self.visibleDefaultsKey)
            syncStatusItem()
        }
    }

    init(model: GarnetAppModel) {
        self.model = model
        super.init()
        syncStatusItem()
        installForegroundAppObserver()
    }

    func teardown() {
        pollTimer?.invalidate()
        pollTimer = nil
        if let obs = workspaceObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
            workspaceObserver = nil
        }
        if let item = statusItem {
            NSStatusBar.system.removeStatusItem(item)
            statusItem = nil
        }
        popover?.close()
        popover = nil
    }

    func setHudVisible(_ visible: Bool) {
        isHudVisible = visible
    }

    func toggleHudVisible() {
        isHudVisible = !isHudVisible
    }

    private func syncStatusItem() {
        if isHudVisible {
            if statusItem == nil {
                let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
                item.button?.image = NSImage(systemSymbolName: "cpu", accessibilityDescription: "Garnet GPU HUD")
                item.button?.imagePosition = .imageLeading
                item.button?.title = " GPU"
                item.button?.target = self
                item.button?.action = #selector(togglePopover(_:))
                statusItem = item
            }
            if pollTimer == nil {
                pollTimer = Timer.scheduledTimer(withTimeInterval: 2.0, repeats: true) { [weak self] _ in
                    Task { @MainActor in
                        self?.refreshLiveSample()
                    }
                }
            }
            refreshLiveSample()
        } else {
            pollTimer?.invalidate()
            pollTimer = nil
            popover?.close()
            if let item = statusItem {
                NSStatusBar.system.removeStatusItem(item)
                statusItem = nil
            }
        }
    }

    private func refreshLiveSample() {
        guard let snap = GarnetReadOnlyTelemetryReader.readSnapshot(gpuIndex: 0) else {
            statusItem?.button?.title = " --"
            return
        }
        lastLiveTelemetry = snap
        statusItem?.button?.title = " \(snap.tempEdgeC)C \(snap.boardPowerW)W"
    }

    @objc private func togglePopover(_ sender: AnyObject?) {
        guard let button = statusItem?.button else { return }
        if let pop = popover, pop.isShown {
            pop.performClose(sender)
            return
        }
        refreshLiveSample()
        let pop = NSPopover()
        pop.behavior = .transient
        pop.contentSize = NSSize(width: 280, height: 240)
        pop.contentViewController = NSHostingController(
            rootView: MenuBarHudPopoverView(
                telemetry: lastLiveTelemetry,
                activeProfile: lastAutoProfileName,
                profileStatus: lastAutoProfileStatus,
                lang: model?.resolvedLanguage ?? .english,
                onOpenApp: { [weak self] in
                    self?.popover?.performClose(nil)
                    NSApp.activate(ignoringOtherApps: true)
                    NSApp.windows.first?.makeKeyAndOrderFront(nil)
                },
                onHideHud: { [weak self] in
                    self?.setHudVisible(false)
                }
            )
        )
        pop.show(relativeTo: button.bounds, of: button, preferredEdge: .minY)
        popover = pop
    }

    private func installForegroundAppObserver() {
        workspaceObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.didActivateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] note in
            guard let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication else {
                return
            }
            let bundleId = app.bundleIdentifier
            let execName = app.executableURL?.lastPathComponent
            Task { @MainActor in
                self?.handleForegroundAppChange(bundleId: bundleId, executableName: execName)
            }
        }
    }

    private func handleForegroundAppChange(bundleId: String?, executableName: String?) {
        guard let model = model else { return }
        let matched = model.appProfiles.first { profile in
            guard let smuName = profile.smuProfileName, !smuName.isEmpty else { return false }
            if let bid = bundleId, let pbid = profile.bundleIdentifier,
               bid.caseInsensitiveCompare(pbid) == .orderedSame {
                return true
            }
            if let exe = executableName, let pexe = profile.executableName,
               exe.caseInsensitiveCompare(pexe) == .orderedSame {
                return true
            }
            return false
        }
        guard let targetProfile = matched?.smuProfileName, !targetProfile.isEmpty else {
            return
        }
        if targetProfile == lastAutoProfileName { return }
        let res = GarnetControlXPCClient.applyNamedProfile(targetProfile)
        if res.applied {
            lastAutoProfileName = targetProfile
        }
        lastAutoProfileStatus = res.message
    }
}

private struct MenuBarHudPopoverView: View {
    let telemetry: GarnetLiveTelemetrySnapshot?
    let activeProfile: String?
    let profileStatus: String?
    let lang: ResolvedAppLanguage
    let onOpenApp: () -> Void
    let onHideHud: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text(L10n.text(.hudTitle, lang))
                    .font(.headline)
                Spacer()
                if let prof = activeProfile {
                    Text(prof)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
            }
            Divider()
            if let t = telemetry {
                hudRow(L10n.text(.hudTempEdgeHotspot, lang), "\(t.tempEdgeC) C / \(t.tempHotspotC) C")
                hudRow(L10n.text(.hudPower, lang), "\(t.boardPowerW) W")
                hudRow(L10n.text(.hudGfxClock, lang), "\(t.gfxclkMhz) MHz (\(t.gfxActivityPct)%)")
                let usedMiB = t.vramUsedBytes / (1024 * 1024)
                let totalMiB = t.vramTotalBytes / (1024 * 1024)
                hudRow(L10n.text(.hudVram, lang), "\(usedMiB) / \(totalMiB) MiB")
                hudRow(L10n.text(.hudFan, lang), "\(t.fanRpm) RPM (\(t.fanPwmPct)%)")
            } else {
                Text(L10n.text(.hudNoLiveTelemetry, lang))
                    .foregroundStyle(.secondary)
            }
            if let st = profileStatus {
                Text(st)
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
            Divider()
            HStack {
                Button(L10n.text(.hudOpenGarnet, lang), action: onOpenApp)
                Spacer()
                Button(L10n.text(.hudHideMenuBar, lang), action: onHideHud)
            }
        }
        .padding(12)
    }

    private func hudRow(_ label: String, _ value: String) -> some View {
        HStack {
            Text(label).foregroundStyle(.secondary)
            Spacer()
            Text(value).font(.system(.body, design: .monospaced))
        }
    }
}
