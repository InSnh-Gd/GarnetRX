import SwiftUI
import AppKit
import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

@main
@MainActor
final class GarnetAppDelegate: NSObject, NSApplicationDelegate, NSToolbarDelegate {
    private var window: NSWindow?
    private var splitViewController: NSSplitViewController?
    private let model = GarnetAppModel()

    static func main() {
        let app = NSApplication.shared
        let delegate = GarnetAppDelegate()
        app.delegate = delegate
        app.setActivationPolicy(.regular)
        app.run()
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        buildMainMenu()
        showMainWindow()
        NSApp.activate()
        model.refreshAll()
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        true
    }

    private func showMainWindow() {
        let sidebarVC = NSHostingController(rootView: SidebarView(model: model))
        sidebarVC.sizingOptions = []
        let sidebarItem = NSSplitViewItem(sidebarWithViewController: sidebarVC)
        sidebarItem.minimumThickness = 190
        sidebarItem.maximumThickness = 260
        sidebarItem.preferredThicknessFraction = 0.22
        sidebarItem.canCollapse = true
        sidebarItem.collapseBehavior = .preferResizingSiblingsWithFixedSplitView
        sidebarItem.allowsFullHeightLayout = true
        sidebarItem.titlebarSeparatorStyle = .none

        let detailVC = NSHostingController(rootView: DetailView(model: model))
        detailVC.sizingOptions = []
        let detailItem = NSSplitViewItem(viewController: detailVC)
        detailItem.minimumThickness = 520
        detailItem.titlebarSeparatorStyle = .automatic

        let svc = NSSplitViewController()
        svc.addSplitViewItem(sidebarItem)
        svc.addSplitViewItem(detailItem)
        self.splitViewController = svc

        let win = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 960, height: 680),
            styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        win.title = "Garnet"
        win.minSize = NSSize(width: 760, height: 580)
        win.toolbarStyle = .unified
        win.contentViewController = svc

        let toolbar = NSToolbar(identifier: "GarnetMainToolbar")
        toolbar.delegate = self
        toolbar.displayMode = .iconOnly
        toolbar.allowsUserCustomization = false
        win.toolbar = toolbar

        win.center()
        win.makeKeyAndOrderFront(nil)
        self.window = win
    }

    func toolbarDefaultItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        [.toggleSidebar, .sidebarTrackingSeparator]
    }

    func toolbarAllowedItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        [.toggleSidebar, .sidebarTrackingSeparator]
    }

    private func buildMainMenu() {
        let mainMenu = NSMenu()

        let appMenuItem = NSMenuItem()
        let appMenu = NSMenu()
        appMenu.addItem(withTitle: "About Garnet", action: #selector(NSApplication.orderFrontStandardAboutPanel(_:)), keyEquivalent: "")
        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: "Hide Garnet", action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        let hideOthers = appMenu.addItem(withTitle: "Hide Others", action: #selector(NSApplication.hideOtherApplications(_:)), keyEquivalent: "h")
        hideOthers.keyEquivalentModifierMask = [.command, .option]
        appMenu.addItem(withTitle: "Show All", action: #selector(NSApplication.unhideAllApplications(_:)), keyEquivalent: "")
        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: "Quit Garnet", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        appMenuItem.submenu = appMenu
        mainMenu.addItem(appMenuItem)

        let editMenuItem = NSMenuItem()
        let editMenu = NSMenu(title: "Edit")
        editMenu.addItem(withTitle: "Cut", action: #selector(NSText.cut(_:)), keyEquivalent: "x")
        editMenu.addItem(withTitle: "Copy", action: #selector(NSText.copy(_:)), keyEquivalent: "c")
        editMenu.addItem(withTitle: "Paste", action: #selector(NSText.paste(_:)), keyEquivalent: "v")
        editMenu.addItem(withTitle: "Select All", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")
        editMenuItem.submenu = editMenu
        mainMenu.addItem(editMenuItem)

        let viewMenuItem = NSMenuItem()
        let viewMenu = NSMenu(title: "View")
        let toggleItem = viewMenu.addItem(withTitle: "Toggle Sidebar", action: #selector(NSSplitViewController.toggleSidebar(_:)), keyEquivalent: "s")
        toggleItem.keyEquivalentModifierMask = [.command, .control]
        viewMenuItem.submenu = viewMenu
        mainMenu.addItem(viewMenuItem)

        let windowMenuItem = NSMenuItem()
        let windowMenu = NSMenu(title: "Window")
        windowMenu.addItem(withTitle: "Minimize", action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m")
        windowMenu.addItem(withTitle: "Zoom", action: #selector(NSWindow.performZoom(_:)), keyEquivalent: "")
        windowMenu.addItem(withTitle: "Close", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        windowMenuItem.submenu = windowMenu
        mainMenu.addItem(windowMenuItem)

        NSApp.mainMenu = mainMenu
        NSApp.windowsMenu = windowMenu
    }
}

struct SidebarView: View {
    @ObservedObject var model: GarnetAppModel

    var body: some View {
        List(GarnetSection.allCases, selection: $model.selectedSection) { sec in
            Label(sec.title, systemImage: sec.systemImage)
                .tag(sec)
        }
        .listStyle(.sidebar)
    }
}

struct DetailView: View {
    @ObservedObject var model: GarnetAppModel

    var body: some View {
        Group {
            switch model.selectedSection ?? .install {
            case .install:
                InstallView(model: model)
            case .opencore:
                OpenCoreAssistantView(model: model)
            case .status:
                StatusTroubleshootView(model: model)
            case .apps:
                AppsTuningView(model: model)
            case .vulkan:
                VulkanRoutingView(model: model)
            case .metalfx:
                MetalFXPluginsView(model: model)
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
    }
}

enum GarnetSection: String, CaseIterable, Identifiable {
    case install
    case opencore
    case status
    case apps
    case vulkan
    case metalfx

    var id: String { rawValue }

    var title: String {
        switch self {
        case .install: return "Install"
        case .opencore: return "OpenCore"
        case .status: return "Status"
        case .apps: return "App Tuning"
        case .vulkan: return "Vulkan & OpenGL"
        case .metalfx: return "MetalFX"
        }
    }

    var systemImage: String {
        switch self {
        case .install: return "arrow.down.circle"
        case .opencore: return "checklist"
        case .status: return "stethoscope"
        case .apps: return "speedometer"
        case .vulkan: return "cube.transparent"
        case .metalfx: return "sparkles.rectangle.stack"
        }
    }
}

@MainActor
final class GarnetAppModel: ObservableObject {
    @Published var selectedSection: GarnetSection? = .install
    @Published var payloadURL: URL?
    @Published var verifiedPayload: VerifiedPayloadInfo?
    @Published var payloadError: String?
    @Published var preflight: PreflightReport?
    @Published var runtimeStatus: RuntimeStatusReport?
    @Published var videoSelfcheckReport: HardwareVideoSelfcheckReport?
    @Published var isRunningVideoSelfcheck: Bool = false
    @Published var mediaExtensionActionMessage: String = ""
    @Published var mediaExtensionActionFailed: Bool = false
    @Published var isRegisteringMediaExtension: Bool = false
    @Published var showPostInstallMediaExtCard: Bool = false
    @Published var denylistEntries: [DenylistEntry] = []
    @Published var appProfiles: [AppPerformanceProfile] = []
    @Published var appProfileMessage: String = ""
    @Published var appProfileFailed: Bool = false

    @Published var vulkanStatus: VulkanRoutingStatus?
    @Published var vulkanScanReport: VulkanScanReport?
    @Published var isScanningVulkanApps: Bool = false
    @Published var selectedVulkanWSIMode: VulkanWSIPresentMode = .auto
    @Published var vulkanActionMessage: String = ""
    @Published var vulkanActionFailed: Bool = false

    @Published var openglStatus: OpenGLRoutingStatus?
    @Published var openglActionMessage: String = ""
    @Published var openglActionFailed: Bool = false
    @Published var openglSelfTestResult: OpenGLSelfTestResult?
    @Published var isRunningOpenGLSelfTest: Bool = false

    @Published var cacheStatus: CacheStatusReport?
    @Published var isLoadingCacheStatus: Bool = false
    @Published var isRunningCacheAction: Bool = false
    @Published var cacheActionMessage: String = ""
    @Published var cacheActionFailed: Bool = false

    @Published var fxConfig: FXConfig = FXConfig()
    @Published var installedFXPlugins: [FXInstalledPlugin] = []
    @Published var fxProbeResults: [String: FXPluginProbeResult] = [:]
    @Published var fxActionMessage: String = ""
    @Published var fxActionFailed: Bool = false
    @Published var pendingQuarantineInspection: FXPluginStaticInspection?
    @Published var pendingQuarantineSourceURL: URL?

    @Published var installVulkanICD: Bool = true
    @Published var selectedInstallMode: OpenCoreInstallMode = .auxkc
    private var installModeEditedByUser: Bool = false
    private var installModeInitializedFromHost: Bool = false
    @Published var installedBundleState: InstalledGPUBundleState?
    @Published var bootKCEFIKextsUpToDate: Bool? = nil
    @Published var keepFsSipUnlockedInBootKC: Bool = false
    private var keepFsSipEditedByUser: Bool = false
    @Published var justCompletedBootKCInstall: Bool = false
    @Published var showPostBootKCUpdateEFIAlert: Bool = false
    @Published var sipActionMessage: String = ""
    @Published var sipActionFailed: Bool = false
    @Published var allowExperimentalNavi48: Bool = false
    @Published var removeDenylistOnUninstall: Bool = false
    @Published var isBusy: Bool = false
    @Published var actionLog: String = ""
    @Published var isExportingDiag: Bool = false
    @Published var diagExportMessage: String = ""
    @Published var diagExportFailed: Bool = false
    @Published var lastExportedDiagURL: URL?

    @Published var selectedOCMode: OpenCoreMode = .full
    private var ocModeEditedByUser: Bool = false
    @Published var selectedAMFIMode: OpenCoreAMFIMode = .legacy
    @Published var amfiRecommendationNote: String = ""
    private var amfiModeEditedByUser: Bool = false
    @Published var efiPartitions: [EFIPartitionInfo] = []
    @Published var selectedEFIDeviceID: String = "" {
        didSet {
            guard selectedEFIDeviceID != oldValue else { return }
            syncActiveConfigToSelectedEFI()
        }
    }
    @Published var isMountingEFI: Bool = false
    @Published var efiStatusMessage: String = ""
    @Published var efiStatusFailed: Bool = false
    @Published var activeOpenCoreConfigURL: URL?
    @Published var ocReport: OpenCoreReport?
    @Published var ocConfigureResult: OpenCoreConfigureResult?
    @Published var ocRestoreResult: OpenCoreRestoreResult?
    @Published var ocError: String?
    @Published var powerOptions: OpenCoreValidator.PowerFeatureOptions = .init()
    private var powerOptionsInitializedFromConfig: Bool = false
    @Published var powerOptionsEditedByUser: Bool = false
    @Published var powerOptionsUpdateResult: PowerOptionsUpdateResult?
    @Published var powerOptionsUpdateError: String?
    @Published var displayOptions: OpenCoreValidator.DisplayFeatureOptions = .init()
    private var displayOptionsInitializedFromConfig: Bool = false
    @Published var displayOptionsEditedByUser: Bool = false
    @Published var displayOptionsUpdateResult: DisplayOptionsUpdateResult?
    @Published var displayOptionsUpdateError: String?
    @Published var hdrRefWhiteLiveMessage: String?
    @Published var hdrRefWhiteLiveError: String?
    @Published var multiDisplayEnabled: Bool = true
    @Published var multiDisplayToggleResult: MultiDisplayToggleResult?
    @Published var multiDisplayToggleError: String?

    @Published var selectedReleaseChannel: ReleaseChannel = .stable
    @Published var channelStatus: ChannelStatusReport?
    @Published var channelUpdateResult: ChannelUpdateCheckResult?
    @Published var isCheckingForUpdates: Bool = false
    @Published var channelActionMessage: String = ""
    @Published var channelActionFailed: Bool = false

    @Published var bootKCMigrationStatus: BootKCMigrationHostStatus?
    @Published var bootKCMigrationMessage: String = ""
    @Published var bootKCMigrationFailed: Bool = false

    @Published var persistFanSettingsAcrossReboots: Bool = true
    @Published var savedTuningStatus: GarnetTuningSavedStatus?

    private let env = HostEnvironment()

    /// Taken at launch so that a later swap of the bundled binary is not run as root.
    static let launchCLIDigest: String? = locateBundledCLI().flatMap { try? PayloadVerifier.sha256Hex(fileURL: $0) }

    init() {
        _ = Self.launchCLIDigest
        self.payloadURL = Self.locateEmbeddedPayload()
    }

    static func locateEmbeddedPayload() -> URL? {
        let fm = FileManager.default
        var candidates: [URL] = []
        if let res = Bundle.main.resourceURL {
            candidates.append(res.appendingPathComponent("Payload"))
        }
        let exeDir = Bundle.main.bundleURL
        candidates.append(exeDir.appendingPathComponent("Contents/Resources/Payload"))
        if let dir = Bundle.main.bundleURL.deletingLastPathComponent() as URL? {
            candidates.append(dir.appendingPathComponent("Payload"))
            candidates.append(dir.appendingPathComponent("payload"))
        }
        for c in candidates {
            if fm.fileExists(atPath: c.appendingPathComponent("MANIFEST.txt").path) {
                return c
            }
        }
        return nil
    }

    static func locateBundledCLI() -> URL? {
        let fm = FileManager.default
        if let res = Bundle.main.resourceURL {
            let cli = res.appendingPathComponent("garnetctl")
            if fm.isExecutableFile(atPath: cli.path) {
                return cli
            }
        }
        let sibling = Bundle.main.bundleURL.deletingLastPathComponent().appendingPathComponent("garnetctl")
        if fm.isExecutableFile(atPath: sibling.path) {
            return sibling
        }
        return nil
    }

    func setInstallModeByUser(_ mode: OpenCoreInstallMode) {
        installModeEditedByUser = true
        guard selectedInstallMode != mode else { return }
        selectedInstallMode = mode
        refreshPreflight()
    }

    func refreshPreflight() {
        let currentEnv = env
        let pURL = payloadURL
        let installMode = selectedInstallMode
        Task { [weak self] in
            let pf: PreflightReport? = await Task.detached {
                guard let u = pURL else { return nil }
                return PreflightChecker.run(env: currentEnv, payloadURL: u, installMode: installMode)
            }.value
            guard let self, self.selectedInstallMode == installMode else { return }
            self.preflight = pf
        }
    }

    func refreshAll() {
        let currentEnv = env
        let pURL = payloadURL
        let shouldDetectInstallMode = !installModeEditedByUser && !installModeInitializedFromHost
        let initialInstallMode = selectedInstallMode
        let activeCfgSnapshot = activeOpenCoreConfigURL
        Task { [weak self] in
            let snap: (detectedInstallMode: OpenCoreInstallMode?, effectiveInstallMode: OpenCoreInstallMode, vInfo: VerifiedPayloadInfo?, pErr: String?, pf: PreflightReport?, bState: InstalledGPUBundleState, meReg: MediaExtensionRegistrationResult, st: RuntimeStatusReport, dl: [DenylistEntry], ap: [AppPerformanceProfile], vk: VulkanRoutingStatus, gl: OpenGLRoutingStatus, fxc: FXConfig, fxp: [FXInstalledPlugin], chStatus: ChannelStatusReport, migStatus: BootKCMigrationHostStatus, tuningStatus: GarnetTuningSavedStatus) = await Task.detached {
                let detectedMode: OpenCoreInstallMode? = shouldDetectInstallMode
                    ? SystemDiskInstaller.detectInstalledMode(env: currentEnv)
                    : nil
                let effectiveInstallMode = detectedMode ?? initialInstallMode
                var vInfo: VerifiedPayloadInfo?
                var pErr: String?
                var pf: PreflightReport?
                if let u = pURL {
                    do {
                        vInfo = try PayloadVerifier.verify(payloadURL: u, runner: currentEnv.runner, verifyCodeSignatures: true)
                        pf = PreflightChecker.run(env: currentEnv, payloadURL: u, installMode: effectiveInstallMode)
                    } catch {
                        pErr = "\(error)"
                    }
                } else {
                    pErr = "Embedded driver payload not found in application bundle."
                }
                let bState = DiagnosticsManager.inspectInstalledGPUBundleState(env: currentEnv, payloadURL: pURL, installMode: effectiveInstallMode)
                let meReg = DiagnosticsManager.registerMediaExtension(
                    env: currentEnv,
                    forceRegister: false,
                    attemptEnable: true,
                    overrideExplicitDisable: false
                )
                let st = DiagnosticsManager.collectStatus(env: currentEnv)
                let dl = (try? DenylistManager.load(env: currentEnv)) ?? []
                let ap = (try? AppColdCacheConfig.load()) ?? []
                let vk = VulkanRoutingManager.collectStatus(env: currentEnv)
                let gl = OpenGLRoutingManager.collectStatus(env: currentEnv)
                let fxc = (try? FXPluginManager.loadFXConfig()) ?? FXConfig()
                let fxp = FXPluginManager.listInstalledPlugins(runner: currentEnv.runner)
                let chStatus = ChannelReleaseManager.collectChannelStatus(env: currentEnv, payloadURL: pURL)
                let migStatus = BootKCMigrationRunner.collectHostStatus(env: currentEnv, configURL: activeCfgSnapshot)
                let tuningStatus = GarnetTuningProfileStore.collectSavedStatus(env: currentEnv)
                return (detectedMode, effectiveInstallMode, vInfo, pErr, pf, bState, meReg, st, dl, ap, vk, gl, fxc, fxp, chStatus, migStatus, tuningStatus)
            }.value

            guard let self else { return }
            if let detectedMode = snap.detectedInstallMode {
                self.installModeInitializedFromHost = true
                if !self.installModeEditedByUser {
                    self.selectedInstallMode = detectedMode
                }
            }
            self.verifiedPayload = snap.vInfo
            self.payloadError = snap.pErr
            if self.selectedInstallMode == snap.effectiveInstallMode {
                self.preflight = snap.pf
            } else {
                self.refreshPreflight()
            }
            self.installedBundleState = snap.bState
            if !self.keepFsSipEditedByUser {
                self.keepFsSipUnlockedInBootKC = OpenCoreValidator.shouldWarnBootKCSelfLockout(
                    installMode: .bootkc,
                    bundleState: snap.bState,
                    sip: snap.pf?.sip
                )
            }
            self.runtimeStatus = snap.st
            if snap.meReg.attempted {
                self.appendLog("MediaExtension: \(snap.meReg.message)")
            }
            if snap.st.mediaExtension.enabled && self.mediaExtensionActionFailed {
                self.mediaExtensionActionFailed = false
                self.mediaExtensionActionMessage = ""
            }
            self.videoSelfcheckReport = nil
            self.denylistEntries = snap.dl
            self.appProfiles = snap.ap
            self.vulkanStatus = snap.vk
            self.openglStatus = snap.gl
            self.selectedVulkanWSIMode = snap.vk.wsiPresentMode
            self.fxConfig = snap.fxc
            self.installedFXPlugins = snap.fxp
            self.channelStatus = snap.chStatus
            self.selectedReleaseChannel = snap.chStatus.selectedChannel
            self.bootKCMigrationStatus = snap.migStatus
            self.savedTuningStatus = snap.tuningStatus
            if !self.ocModeEditedByUser, let pf = snap.pf {
                self.selectedOCMode = (pf.barRecommendation == .fullBar) ? .full : .modeSmall
            }
            if let v = snap.vInfo {
                self.updateRecommendedAMFIMode(configURL: self.activeOpenCoreConfigURL, trustAnchorEnabled: v.trustAnchorEnabled)
            }
            if !self.powerOptionsEditedByUser && !self.powerOptionsInitializedFromConfig,
               let bootArgs = snap.st.bootArgs {
                self.powerOptions = OpenCoreValidator.PowerFeatureOptions.from(bootArgs: bootArgs)
            }
            if !self.displayOptionsEditedByUser && !self.displayOptionsInitializedFromConfig,
               let bootArgs = snap.st.bootArgs {
                self.displayOptions = OpenCoreValidator.DisplayFeatureOptions.from(bootArgs: bootArgs)
            }
            self.refreshEFIPartitions()
            self.refreshBootKCEFIKextState()
            self.refreshCacheStatus()
        }
    }

    func refreshBootKCEFIKextState() {
        guard let cfgURL = activeOpenCoreConfigURL, let pURL = payloadURL else {
            bootKCEFIKextsUpToDate = nil
            return
        }
        bootKCEFIKextsUpToDate = DiagnosticsManager.efiBootKCKextsMatchPayload(configURL: cfgURL, payloadURL: pURL)
    }

    func markOCModeEditedByUser() {
        ocModeEditedByUser = true
    }

    var selectedEFIPartition: EFIPartitionInfo? {
        efiPartitions.first(where: { $0.deviceIdentifier == selectedEFIDeviceID }) ?? efiPartitions.first
    }

    func syncActiveConfigToSelectedEFI() {
        guard let selected = efiPartitions.first(where: { $0.deviceIdentifier == selectedEFIDeviceID }) else {
            return
        }
        if let cfgPath = selected.openCoreConfigPath,
           FileManager.default.fileExists(atPath: cfgPath) {
            let cfgURL = URL(fileURLWithPath: cfgPath)
            activeOpenCoreConfigURL = cfgURL
            refreshBootKCEFIKextState()
            refreshBootKCMigrationStatus()
            updateRecommendedAMFIMode(configURL: cfgURL, trustAnchorEnabled: verifiedPayload?.trustAnchorEnabled ?? false)
            if !powerOptionsEditedByUser {
                if let opts = try? OpenCoreValidator.readPowerOptions(configURL: cfgURL) {
                    powerOptions = opts
                    powerOptionsInitializedFromConfig = true
                }
            }
            if !displayOptionsEditedByUser {
                if let dOpts = try? OpenCoreValidator.readDisplayOptions(configURL: cfgURL) {
                    displayOptions = dOpts
                    displayOptionsInitializedFromConfig = true
                }
            }
            multiDisplayEnabled = (try? OpenCoreValidator.readMultiDisplay(configURL: cfgURL)) ?? true
        } else {
            // Selected ESP is unmounted or lacks EFI/OC/config.plist: clear active URL so Apply never patches another ESP.
            activeOpenCoreConfigURL = nil
        }
    }

    func refreshEFIPartitions(selectDeviceID: String? = nil) {
        let currentEnv = env
        Task { [weak self] in
            let parts = await Task.detached {
                currentEnv.discoverEFIPartitions()
            }.value
            guard let self else { return }
            self.efiPartitions = parts
            if let wanted = selectDeviceID, parts.contains(where: { $0.deviceIdentifier == wanted }) {
                self.selectedEFIDeviceID = wanted
            } else if !parts.contains(where: { $0.deviceIdentifier == self.selectedEFIDeviceID }) {
                let preferred = parts.first(where: { $0.openCoreConfigPath != nil }) ?? parts.first
                self.selectedEFIDeviceID = preferred?.deviceIdentifier ?? ""
            }
            if let active = self.activeOpenCoreConfigURL,
               !FileManager.default.fileExists(atPath: active.path) {
                self.activeOpenCoreConfigURL = nil
            }
            self.syncActiveConfigToSelectedEFI()
        }
    }

    func mountSelectedEFI() {
        guard let part = selectedEFIPartition else { return }
        runDiskutilEFIAction("mount", deviceID: part.deviceIdentifier)
    }

    func unmountSelectedEFI() {
        guard let part = selectedEFIPartition else { return }
        runDiskutilEFIAction("unmount", deviceID: part.deviceIdentifier)
    }

    private func runDiskutilEFIAction(_ verb: String, deviceID: String) {
        guard !isMountingEFI else { return }
        guard EFIPartitionInfo.isValidBSDPartition(deviceID) else {
            efiStatusFailed = true
            efiStatusMessage = "Invalid EFI partition identifier: \(deviceID)"
            return
        }
        isMountingEFI = true
        efiStatusFailed = false
        efiStatusMessage = (verb == "mount") ? "Mounting \(deviceID)..." : "Unmounting \(deviceID)..."
        let currentEnv = env

        Task { [weak self] in
            let outcome: (res: CommandResult, parts: [EFIPartitionInfo]) = await Task.detached {
                let runner = ProcessCommandRunner()
                let cmdLine = ["/usr/sbin/diskutil", verb, deviceID].map(Self.shellQuote).joined(separator: " ")
                let appleScript = "do shell script \(Self.appleScriptQuote(cmdLine)) with administrator privileges"
                let res = runner.run("/usr/bin/osascript", ["-e", appleScript])
                let parts = currentEnv.discoverEFIPartitions()
                return (res, parts)
            }.value

            guard let self else { return }
            self.isMountingEFI = false
            self.efiPartitions = outcome.parts
            self.selectedEFIDeviceID = deviceID
            if outcome.res.exitCode != 0 {
                self.efiStatusFailed = true
                let detail = outcome.res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                self.efiStatusMessage = detail.isEmpty ? "diskutil \(verb) \(deviceID) failed (exit \(outcome.res.exitCode))" : detail
                self.appendLog("EFI \(verb) \(deviceID) failed: \(self.efiStatusMessage)")
                return
            }
            self.efiStatusFailed = false
            if verb == "mount", let mounted = outcome.parts.first(where: { $0.deviceIdentifier == deviceID }) {
                if let ocPath = mounted.openCoreConfigPath {
                    let cfgURL = URL(fileURLWithPath: ocPath)
                    self.activeOpenCoreConfigURL = cfgURL
                    self.refreshBootKCEFIKextState()
                    self.refreshBootKCMigrationStatus()
                    self.updateRecommendedAMFIMode(configURL: cfgURL, trustAnchorEnabled: self.verifiedPayload?.trustAnchorEnabled ?? false)
                    if !self.powerOptionsEditedByUser {
                        if let opts = try? OpenCoreValidator.readPowerOptions(configURL: cfgURL) {
                            self.powerOptions = opts
                            self.powerOptionsInitializedFromConfig = true
                        }
                    }
                    if !self.displayOptionsEditedByUser {
                        if let dOpts = try? OpenCoreValidator.readDisplayOptions(configURL: cfgURL) {
                            self.displayOptions = dOpts
                            self.displayOptionsInitializedFromConfig = true
                        }
                    }
                    self.multiDisplayEnabled = (try? OpenCoreValidator.readMultiDisplay(configURL: cfgURL)) ?? true
                    self.efiStatusMessage = "Mounted \(deviceID). Found \(ocPath)."
                } else {
                    self.efiStatusMessage = "Mounted \(deviceID), no OpenCore config.plist found."
                }
            } else {
                if let active = self.activeOpenCoreConfigURL,
                   !FileManager.default.fileExists(atPath: active.path) {
                    self.activeOpenCoreConfigURL = nil
                    self.bootKCEFIKextsUpToDate = nil
                    self.refreshBootKCMigrationStatus()
                }
                self.efiStatusMessage = "Unmounted \(deviceID)"
            }
            self.appendLog(self.efiStatusMessage)
        }
    }

    var requiresExperimentalNavi48Ack: Bool {
        preflight?.requiresExperimentalNavi48Ack ?? false
    }

    func runInstall(dryRun: Bool) {
        guard let pURL = payloadURL else {
            appendLog("ERROR: Embedded payload missing.")
            return
        }
        let needsNavi48Ack = requiresExperimentalNavi48Ack
        if needsNavi48Ack && !allowExperimentalNavi48 {
            appendLog("ERROR: Experimental Navi 48 (non-0xC0/0xC2/0xC3 1002:7550 / non-kicker 1002:7551) confirmation required before running install.")
            return
        }
        var args = ["install", "--payload", pURL.path, "--mode", selectedInstallMode.rawValue]
        args.append(installVulkanICD ? "--with-vulkan" : "--without-vulkan")
        if needsNavi48Ack { args.append("--experimental-navi48") }
        if dryRun { args.append("--dry-run") }
        if dryRun {
            runCLI(args: args, requiresAdmin: false, title: "Install Dry-Run")
        } else {
            let wasBootKC = (selectedInstallMode == .bootkc)
            runCLI(args: args, requiresAdmin: true, title: "Install / Upgrade Driver") { [weak self] in
                if wasBootKC {
                    self?.justCompletedBootKCInstall = true
                    self?.refreshBootKCEFIKextState()
                    if self?.bootKCEFIKextsUpToDate != true {
                        self?.showPostBootKCUpdateEFIAlert = true
                    }
                }
                self?.handlePostInstallMediaExtension()
            }
        }
    }

    func openMediaExtensionSettings() {
        if let url = URL(string: GarnetPaths.mediaExtensionSettingsURL) {
            NSWorkspace.shared.open(url)
        }
    }

    func registerMediaExtension() {
        guard !isRegisteringMediaExtension else { return }
        isRegisteringMediaExtension = true
        mediaExtensionActionFailed = false
        mediaExtensionActionMessage = "Registering Garnet Video Decoder with macOS..."
        let currentEnv = env
        Task { [weak self] in
            let reg = await Task.detached {
                DiagnosticsManager.registerMediaExtension(
                    env: currentEnv,
                    forceRegister: true,
                    attemptEnable: true,
                    overrideExplicitDisable: true
                )
            }.value
            guard let self else { return }
            self.isRegisteringMediaExtension = false
            self.mediaExtensionActionFailed = !reg.status.enabled
            self.mediaExtensionActionMessage = reg.message
            self.appendLog("MediaExtension: \(reg.message)")
            self.refreshAll()
        }
    }

    private func handlePostInstallMediaExtension() {
        let currentEnv = env
        isRegisteringMediaExtension = true
        Task { [weak self] in
            let reg = await Task.detached {
                DiagnosticsManager.registerMediaExtension(
                    env: currentEnv,
                    forceRegister: true,
                    attemptEnable: true,
                    overrideExplicitDisable: false
                )
            }.value
            guard let self else { return }
            self.isRegisteringMediaExtension = false
            if reg.status.embedded {
                self.showPostInstallMediaExtCard = true
                self.mediaExtensionActionFailed = !reg.status.enabled
                self.mediaExtensionActionMessage = reg.message
                self.appendLog("MediaExtension: \(reg.message)")
            }
            self.refreshAll()
        }
    }

    func runUninstall(dryRun: Bool) {
        var args = ["uninstall"]
        if removeDenylistOnUninstall { args.append("--remove-denylist") }
        if dryRun { args.append("--dry-run") }
        runCLI(args: args, requiresAdmin: !dryRun, title: dryRun ? "Uninstall Dry-Run" : "Uninstall Driver")
    }

    func runRebuildAux(dryRun: Bool) {
        var args = ["rebuild-aux"]
        if dryRun { args.append("--dry-run") }
        runCLI(args: args, requiresAdmin: !dryRun, title: dryRun ? "Rebuild AuxKC Dry-Run" : "Rebuild AuxKC")
    }

    func markAMFIModeEditedByUser() {
        amfiModeEditedByUser = true
    }

    func updateRecommendedAMFIMode(configURL: URL?, trustAnchorEnabled: Bool) {
        let rec = OpenCoreValidator.recommendedAMFIMode(
            configURL: configURL,
            payloadURL: payloadURL,
            trustAnchorEnabled: trustAnchorEnabled
        )
        amfiRecommendationNote = rec.reason
        if !amfiModeEditedByUser {
            selectedAMFIMode = rec.mode
        }
    }

    func addDenylistApp(at appURL: URL) {
        runCLI(args: ["denylist", "add-app", appURL.path], requiresAdmin: true, title: "Denylist Add App")
    }

    func addDenylistProc(_ name: String) {
        let clean = name.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !clean.isEmpty else { return }
        runCLI(args: ["denylist", "add-proc", clean], requiresAdmin: true, title: "Denylist Add Process")
    }

    func removeDenylistEntry(_ entry: DenylistEntry) {
        let cmd = (entry.kind == .bundle) ? "remove-bundle" : "remove-proc"
        runCLI(args: ["denylist", cmd, entry.value], requiresAdmin: true, title: "Denylist Remove")
    }

    func clearDenylist() {
        runCLI(args: ["denylist", "clear"], requiresAdmin: true, title: "Clear Denylist")
    }

    func setVulkanGlobalRoutingEnabled(_ enabled: Bool) {
        let sub = enabled ? "enable" : "disable"
        var args = ["vulkan", sub]
        if enabled {
            args.append(contentsOf: ["--wsi-mode", selectedVulkanWSIMode.rawValue])
        }
        guard let cliURL = Self.locateBundledCLI() else {
            vulkanActionFailed = true
            vulkanActionMessage = "Bundled garnetctl executable not found."
            appendLog("ERROR [Vulkan]: \(vulkanActionMessage)")
            return
        }
        isBusy = true
        vulkanActionFailed = false
        let currentEnv = env
        let title = enabled ? "Enable Global Native Vulkan Routing" : "Disable Global Native Vulkan Routing"
        appendLog("Starting \(title): garnetctl \(args.joined(separator: " "))")

        let digest = Self.launchCLIDigest ?? ""
        Task { [weak self] in
            let outcome: (cmd: CommandResult, session: VulkanToggleResult?) = await Task.detached {
                let runner = ProcessCommandRunner()
                let cmdLine = ElevatedCLI.shellCommand(cliPath: cliURL.path, expectedSHA256: digest, arguments: args)
                let appleScript = "do shell script \(Self.appleScriptQuote(cmdLine)) with administrator privileges"
                let res = runner.run("/usr/bin/osascript", ["-e", appleScript])
                // Also apply or unset directly inside the current GUI user session.
                let sess = (res.exitCode == 0) ? VulkanRoutingManager.applySessionEnv(env: currentEnv) : nil
                return (res, sess)
            }.value

            guard let self else { return }
            self.isBusy = false
            if outcome.cmd.exitCode != 0 {
                self.vulkanActionFailed = true
                let detail = outcome.cmd.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                self.vulkanActionMessage = detail.isEmpty ? "\(title) failed (exit \(outcome.cmd.exitCode))" : detail
                self.appendLog("ERROR [Vulkan]: \(self.vulkanActionMessage)")
            } else {
                self.vulkanActionFailed = false
                let baseMsg = outcome.session?.message ?? "\(title) succeeded."
                if let adv = outcome.session?.steamRestartAdvisory {
                    self.vulkanActionMessage = "\(baseMsg) \(adv)"
                } else {
                    self.vulkanActionMessage = baseMsg
                }
                self.appendLog(self.vulkanActionMessage)
            }
            self.refreshAll()
        }
    }

    func applyVulkanWSIMode(_ mode: VulkanWSIPresentMode) {
        selectedVulkanWSIMode = mode
        do {
            let res = try VulkanRoutingManager.setWSIPresentMode(mode, env: env)
            vulkanActionFailed = false
            vulkanActionMessage = res.steamRestartAdvisory.map { "\(res.message) \($0)" } ?? res.message
            appendLog(vulkanActionMessage)
            refreshAll()
        } catch {
            vulkanActionFailed = true
            vulkanActionMessage = "Failed to update WSI mode: \(error)"
            appendLog("ERROR [Vulkan WSI]: \(error)")
        }
    }

    func addVulkanDenylistTarget(_ target: String) {
        let clean = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !clean.isEmpty else { return }
        do {
            let res = try VulkanRoutingManager.addDenylistTarget(clean, env: env)
            vulkanActionFailed = false
            vulkanActionMessage = "Added \(res.entry.displayLabel) to Vulkan MoltenVK opt-out list."
            appendLog(vulkanActionMessage)
            refreshAll()
            if vulkanScanReport != nil {
                scanVulkanApps()
            }
        } catch {
            vulkanActionFailed = true
            vulkanActionMessage = "Failed to add Vulkan denylist target: \(error)"
            appendLog("ERROR [Vulkan Denylist]: \(error)")
        }
    }

    func removeVulkanDenylistEntry(_ entry: VulkanDenylistEntry) {
        do {
            let target = !entry.bundleId.isEmpty ? entry.bundleId : (!entry.executablePath.isEmpty ? entry.executablePath : entry.basename)
            var totalRemoved = 0
            if let userRes = try? VulkanRoutingManager.removeDenylistTarget(target, scope: .user, env: env) {
                totalRemoved += userRes.removed
            }
            if totalRemoved == 0 {
                let sysRes = try VulkanRoutingManager.removeDenylistTarget(target, scope: .system, env: env)
                totalRemoved += sysRes.removed
            }
            vulkanActionFailed = false
            vulkanActionMessage = "Removed \(entry.displayLabel) from Vulkan opt-out list (\(totalRemoved) entry removed)."
            appendLog(vulkanActionMessage)
            refreshAll()
            if vulkanScanReport != nil {
                scanVulkanApps()
            }
        } catch {
            vulkanActionFailed = true
            vulkanActionMessage = "Failed to remove Vulkan denylist entry (system entries may require sudo garnetctl vulkan deny remove): \(error)"
            appendLog("ERROR [Vulkan Denylist]: \(error)")
        }
    }

    func scanVulkanApps() {
        guard !isScanningVulkanApps else { return }
        isScanningVulkanApps = true
        let currentEnv = env
        Task { [weak self] in
            let report = await Task.detached {
                VulkanRoutingManager.scanInstalledApps(env: currentEnv)
            }.value
            guard let self else { return }
            self.isScanningVulkanApps = false
            self.vulkanScanReport = report
            self.vulkanStatus = VulkanRoutingManager.collectStatus(env: currentEnv)
            self.appendLog("Vulkan read-only scan found \(report.apps.count) app(s) and \(report.bottles.count) bottle(s).")
        }
    }

    func enableVulkanBottle(_ bottle: VulkanBottleInfo, enableOpenGL46: Bool = false) {
        let currentEnv = env
        isBusy = true
        Task { [weak self] in
            let outcome: Result<BottleActionResult, Error> = await Task.detached {
                do {
                    return .success(try VulkanRoutingManager.enableBottle(
                        nameOrPath: bottle.bottlePath,
                        enableOpenGL46: enableOpenGL46,
                        env: currentEnv
                    ))
                } catch {
                    return .failure(error)
                }
            }.value
            guard let self else { return }
            self.isBusy = false
            switch outcome {
            case .success(let res):
                self.vulkanActionFailed = false
                self.vulkanActionMessage = res.message
                self.appendLog(res.message)
            case .failure(let err):
                self.vulkanActionFailed = true
                self.vulkanActionMessage = "Failed to enable direct RADV for \(bottle.name): \(err)"
                self.appendLog("ERROR [Vulkan Bottle]: \(err)")
            }
            self.refreshAll()
        }
    }

    func setVulkanBottleOpenGL46(_ bottle: VulkanBottleInfo, enabled: Bool) {
        let currentEnv = env
        isBusy = true
        Task { [weak self] in
            let outcome: Result<BottleActionResult, Error> = await Task.detached {
                do {
                    return .success(try VulkanRoutingManager.setBottleOpenGL46(
                        nameOrPath: bottle.bottlePath,
                        enabled: enabled,
                        env: currentEnv
                    ))
                } catch {
                    return .failure(error)
                }
            }.value
            guard let self else { return }
            self.isBusy = false
            switch outcome {
            case .success(let res):
                self.vulkanActionFailed = false
                self.vulkanActionMessage = res.message
                self.appendLog(res.message)
            case .failure(let err):
                self.vulkanActionFailed = true
                self.vulkanActionMessage = "Failed to update OpenGL 4.6 for \(bottle.name): \(err)"
                self.appendLog("ERROR [Bottle OpenGL 4.6]: \(err)")
            }
            self.refreshAll()
        }
    }

    func undoVulkanBottle(_ bottle: VulkanBottleInfo) {
        let currentEnv = env
        isBusy = true
        Task { [weak self] in
            let outcome: Result<BottleActionResult, Error> = await Task.detached {
                do {
                    return .success(try VulkanRoutingManager.undoBottle(nameOrPath: bottle.bottlePath, env: currentEnv))
                } catch {
                    return .failure(error)
                }
            }.value
            guard let self else { return }
            self.isBusy = false
            switch outcome {
            case .success(let res):
                self.vulkanActionFailed = false
                self.vulkanActionMessage = res.message
                self.appendLog(res.message)
            case .failure(let err):
                self.vulkanActionFailed = true
                self.vulkanActionMessage = "Failed to undo bottle \(bottle.name): \(err)"
                self.appendLog("ERROR [Vulkan Bottle]: \(err)")
            }
            self.refreshAll()
        }
    }

    func setOpenGLEnabled(_ enabled: Bool) {
        let sub = enabled ? "enable" : "disable"
        let args = ["opengl", sub]
        guard let cliURL = Self.locateBundledCLI() else {
            openglActionFailed = true
            openglActionMessage = "Bundled garnetctl executable not found."
            appendLog("ERROR [OpenGL]: \(openglActionMessage)")
            return
        }
        isBusy = true
        openglActionFailed = false
        let currentEnv = env
        let title = enabled ? "Enable OpenGL 4.6 Zink Runtime" : "Disable OpenGL 4.6 Zink Runtime"
        appendLog("Starting \(title): garnetctl \(args.joined(separator: " "))")

        let digest = Self.launchCLIDigest ?? ""
        Task { [weak self] in
            let outcome: (cmd: CommandResult, session: OpenGLToggleResult?) = await Task.detached {
                let runner = ProcessCommandRunner()
                let cmdLine = ElevatedCLI.shellCommand(cliPath: cliURL.path, expectedSHA256: digest, arguments: args)
                let appleScript = "do shell script \(Self.appleScriptQuote(cmdLine)) with administrator privileges"
                let res = runner.run("/usr/bin/osascript", ["-e", appleScript])
                let sess = (res.exitCode == 0) ? OpenGLRoutingManager.applySessionEnv(env: currentEnv) : nil
                return (res, sess)
            }.value

            guard let self else { return }
            self.isBusy = false
            if outcome.cmd.exitCode != 0 {
                self.openglActionFailed = true
                let detail = outcome.cmd.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                self.openglActionMessage = detail.isEmpty ? "\(title) failed (exit \(outcome.cmd.exitCode))" : detail
                self.appendLog("ERROR [OpenGL]: \(self.openglActionMessage)")
            } else {
                self.openglActionFailed = false
                self.openglActionMessage = outcome.session?.message ?? "\(title) succeeded."
                self.appendLog(self.openglActionMessage)
            }
            self.refreshAll()
        }
    }

    func setOpenGLGlobalLWJGLEnabled(_ enabled: Bool) {
        do {
            let res = try OpenGLRoutingManager.setGlobalLWJGL(enabled: enabled, env: env)
            openglActionFailed = false
            openglActionMessage = res.message
            appendLog(res.message)
            refreshAll()
        } catch {
            openglActionFailed = true
            openglActionMessage = "Failed to update global LWJGL 3 setting: \(error)"
            appendLog("ERROR [OpenGL LWJGL]: \(error)")
        }
    }

    func setOpenGLRoutingMode(_ mode: OpenGLRoutingMode) {
        do {
            _ = try OpenGLRoutingManager.setRoutingMode(mode, env: env)
            openglActionFailed = false
            openglActionMessage = mode == .whitelist
                ? "OpenGL 4.6 Zink set to Whitelist mode (only listed apps use Zink)."
                : "OpenGL 4.6 Zink set to Denylist mode (all OpenGL apps use Zink unless opted out)."
            appendLog(openglActionMessage)
            refreshAll()
        } catch {
            openglActionFailed = true
            openglActionMessage = "Failed to update OpenGL routing mode: \(error)"
            appendLog("ERROR [OpenGL Mode]: \(error)")
        }
    }

    func addOpenGLWhitelistTarget(_ target: String) {
        let clean = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !clean.isEmpty else { return }
        do {
            let res = try OpenGLRoutingManager.addWhitelistTarget(clean, env: env)
            openglActionFailed = false
            openglActionMessage = "Added \(res.entry.displayLabel) to OpenGL 4.6 Zink allowlist."
            appendLog(openglActionMessage)
            refreshAll()
        } catch {
            openglActionFailed = true
            openglActionMessage = "Failed to add OpenGL allowlist target: \(error)"
            appendLog("ERROR [OpenGL Allowlist]: \(error)")
        }
    }

    func removeOpenGLWhitelistEntry(_ entry: OpenGLDenylistEntry) {
        do {
            let target = !entry.bundleId.isEmpty ? entry.bundleId : (!entry.executablePath.isEmpty ? entry.executablePath : entry.basename)
            var totalRemoved = 0
            if let userRes = try? OpenGLRoutingManager.removeWhitelistTarget(target, scope: .user, env: env) {
                totalRemoved += userRes.removed
            }
            if totalRemoved == 0 {
                let sysRes = try OpenGLRoutingManager.removeWhitelistTarget(target, scope: .system, env: env)
                totalRemoved += sysRes.removed
            }
            openglActionFailed = false
            openglActionMessage = "Removed \(entry.displayLabel) from OpenGL 4.6 Zink allowlist (\(totalRemoved) entry removed)."
            appendLog(openglActionMessage)
            refreshAll()
        } catch {
            openglActionFailed = true
            openglActionMessage = "Failed to remove OpenGL allowlist entry (system entries may require sudo garnetctl opengl allow remove): \(error)"
            appendLog("ERROR [OpenGL Allowlist]: \(error)")
        }
    }

    func addOpenGLDenylistTarget(_ target: String) {
        let clean = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !clean.isEmpty else { return }
        do {
            let res = try OpenGLRoutingManager.addDenylistTarget(clean, env: env)
            openglActionFailed = false
            openglActionMessage = "Added \(res.entry.displayLabel) to OpenGL 4.1 fallback denylist."
            appendLog(openglActionMessage)
            refreshAll()
        } catch {
            openglActionFailed = true
            openglActionMessage = "Failed to add OpenGL denylist target: \(error)"
            appendLog("ERROR [OpenGL Denylist]: \(error)")
        }
    }

    func removeOpenGLDenylistEntry(_ entry: OpenGLDenylistEntry) {
        do {
            let target = !entry.bundleId.isEmpty ? entry.bundleId : (!entry.executablePath.isEmpty ? entry.executablePath : entry.basename)
            var totalRemoved = 0
            if let userRes = try? OpenGLRoutingManager.removeDenylistTarget(target, scope: .user, env: env) {
                totalRemoved += userRes.removed
            }
            if totalRemoved == 0 {
                let sysRes = try OpenGLRoutingManager.removeDenylistTarget(target, scope: .system, env: env)
                totalRemoved += sysRes.removed
            }
            openglActionFailed = false
            openglActionMessage = "Removed \(entry.displayLabel) from OpenGL 4.1 fallback denylist (\(totalRemoved) entry removed)."
            appendLog(openglActionMessage)
            refreshAll()
        } catch {
            openglActionFailed = true
            openglActionMessage = "Failed to remove OpenGL denylist entry (system entries may require sudo garnetctl opengl deny remove): \(error)"
            appendLog("ERROR [OpenGL Denylist]: \(error)")
        }
    }

    func copyMinecraftJVMArgs() {
        let args = OpenGLRoutingManager.minecraftArgs()
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(args, forType: .string)
        openglActionFailed = false
        openglActionMessage = "Copied Minecraft / LWJGL 3 JVM arguments to clipboard."
        appendLog(openglActionMessage)
    }

    func runOpenGLSelfTest(onscreen: Bool = false) {
        guard !isRunningOpenGLSelfTest else { return }
        isRunningOpenGLSelfTest = true
        openglActionFailed = false
        let currentEnv = env
        appendLog("Starting OpenGL 4.6 self-test (\(onscreen ? "onscreen" : "offscreen"))...")
        Task { [weak self] in
            let res = await Task.detached {
                OpenGLRoutingManager.runSelfTest(onscreen: onscreen, env: currentEnv)
            }.value
            guard let self else { return }
            self.isRunningOpenGLSelfTest = false
            self.openglSelfTestResult = res
            self.openglActionFailed = !res.passed
            self.openglActionMessage = res.summary
            self.appendLog(res.summary)
        }
    }

    func addAppPerformanceProfile(at appURL: URL) {
        addAppPerformanceProfile(target: appURL.path)
    }

    func addAppPerformanceProfile(target: String) {
        let clean = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !clean.isEmpty else { return }
        do {
            let res = try AppColdCacheConfig.upsertTarget(clean)
            appProfiles = res.profiles
            appProfileFailed = false
            appProfileMessage = "Saved profile for \(res.profile.displayName) (\(res.profile.id))."
            appendLog(appProfileMessage)
        } catch {
            appProfileFailed = true
            appProfileMessage = "Failed to save app profile: \(error)"
            appendLog("ERROR [App Profile]: \(error)")
        }
    }

    func updateAppPerformanceProfile(_ profile: AppPerformanceProfile) {
        do {
            appProfiles = try AppColdCacheConfig.upsert(profile)
            appProfileFailed = false
            let overrides = AppColdCacheConfig.profileEnvironmentOverrides(for: profile, baseEnv: [:])
            let summary = overrides.isEmpty
                ? "default settings"
                : overrides.keys.sorted().map { "\($0)=\(overrides[$0] ?? "")" }.joined(separator: ", ")
            appProfileMessage = "Updated \(profile.displayName): \(summary)"
            appendLog(appProfileMessage)
        } catch {
            appProfileFailed = true
            appProfileMessage = "Failed to update app profile: \(error)"
            appendLog("ERROR [App Profile]: \(error)")
        }
    }

    func removeAppPerformanceProfile(_ profile: AppPerformanceProfile) {
        do {
            let res = try AppColdCacheConfig.remove(target: profile.id)
            appProfiles = res.profiles
            appProfileFailed = false
            appProfileMessage = "Deleted profile for \(profile.displayName)."
            appendLog(appProfileMessage)
        } catch {
            appProfileFailed = true
            appProfileMessage = "Failed to delete app profile: \(error)"
            appendLog("ERROR [App Profile]: \(error)")
        }
    }

    func launchAppPerformanceProfile(_ profile: AppPerformanceProfile) {
        let baseEnv = ProcessInfo.processInfo.environment
        let launchEnv = AppColdCacheConfig.launchEnvironment(for: profile, baseEnv: baseEnv)
        let overrides = AppColdCacheConfig.profileEnvironmentOverrides(for: profile, baseEnv: baseEnv)
        let overrideText = overrides.isEmpty
            ? "default settings"
            : overrides.keys.sorted().map { "\($0)=\(overrides[$0] ?? "")" }.joined(separator: " ")

        var bundleURL: URL?
        if let appPath = profile.appPath {
            var isDir: ObjCBool = false
            if FileManager.default.fileExists(atPath: appPath, isDirectory: &isDir),
               isDir.boolValue,
               FileManager.default.fileExists(atPath: URL(fileURLWithPath: appPath).appendingPathComponent("Contents/Info.plist").path) {
                bundleURL = URL(fileURLWithPath: appPath)
            }
        }
        if bundleURL == nil, let bid = profile.bundleIdentifier ?? (profile.id.contains(".") ? profile.id : nil) {
            bundleURL = NSWorkspace.shared.urlForApplication(withBundleIdentifier: bid)
        }

        if let appURL = bundleURL {
            let config = NSWorkspace.OpenConfiguration()
            config.createsNewApplicationInstance = true
            config.environment = launchEnv
            let displayName = profile.displayName
            NSWorkspace.shared.openApplication(at: appURL, configuration: config) { [weak self] _, error in
                let errText = error?.localizedDescription
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    if let errText {
                        self.appProfileFailed = true
                        self.appProfileMessage = "Failed to launch \(displayName): \(errText)"
                        self.appendLog("ERROR [Launch]: \(self.appProfileMessage)")
                    } else {
                        self.appProfileFailed = false
                        self.appProfileMessage = "Launched \(displayName) (\(overrideText))."
                        self.appendLog(self.appProfileMessage)
                    }
                }
            }
            return
        }

        if let execPath = profile.appPath, FileManager.default.isExecutableFile(atPath: execPath) {
            let displayName = profile.displayName
            Task { [weak self] in
                let errText: String? = await Task.detached {
                    let proc = Process()
                    proc.executableURL = URL(fileURLWithPath: execPath)
                    proc.environment = launchEnv
                    do {
                        try proc.run()
                        return nil
                    } catch {
                        return error.localizedDescription
                    }
                }.value
                guard let self else { return }
                if let errText {
                    self.appProfileFailed = true
                    self.appProfileMessage = "Failed to launch \(displayName): \(errText)"
                    self.appendLog("ERROR [Launch]: \(self.appProfileMessage)")
                } else {
                    self.appProfileFailed = false
                    self.appProfileMessage = "Launched \(displayName) (\(overrideText))."
                    self.appendLog(self.appProfileMessage)
                }
            }
            return
        }

        appProfileFailed = true
        appProfileMessage = "Cannot locate \(profile.displayName) (.app bundle or executable). Re-add the .app bundle to launch."
        appendLog("ERROR [Launch]: \(appProfileMessage)")
    }

    func resetBootWatchdog() {
        runCLI(args: ["watchdog", "reset"], requiresAdmin: true, title: "Reset Boot Watchdog")
    }

    func runHardwareVideoSelfcheck() {
        guard !isRunningVideoSelfcheck else { return }
        isRunningVideoSelfcheck = true
        let currentEnv = env
        appendLog("Starting Hardware Video Selfcheck...")
        Task { [weak self] in
            let report = await Task.detached {
                HardwareVideoSelfcheck.run(env: currentEnv, runLiveSmoke: true, requireFullStack: true)
            }.value
            guard let self else { return }
            self.isRunningVideoSelfcheck = false
            self.videoSelfcheckReport = report
            self.appendLog("Hardware Video Selfcheck: \(report.summary)")
            for item in report.checks {
                self.appendLog("  [\(item.status.rawValue.uppercased())] \(item.name): \(item.detail)")
            }
        }
    }

    func markPowerOptionsEdited() {
        powerOptionsEditedByUser = true
    }

    func markDisplayOptionsEdited() {
        displayOptionsEditedByUser = true
    }

    func validateOpenCoreConfig(at url: URL) {
        ocError = nil
        ocConfigureResult = nil
        ocRestoreResult = nil
        do {
            let configURL = try OpenCoreValidator.resolveConfigURL(from: url)
            activeOpenCoreConfigURL = configURL
            updateRecommendedAMFIMode(configURL: configURL, trustAnchorEnabled: verifiedPayload?.trustAnchorEnabled ?? false)
            powerOptions = (try? OpenCoreValidator.readPowerOptions(configURL: configURL)) ?? .init()
            powerOptionsInitializedFromConfig = true
            powerOptionsEditedByUser = false
            displayOptions = (try? OpenCoreValidator.readDisplayOptions(configURL: configURL)) ?? .init()
            displayOptionsInitializedFromConfig = true
            displayOptionsEditedByUser = false
            multiDisplayEnabled = (try? OpenCoreValidator.readMultiDisplay(configURL: configURL)) ?? true
            multiDisplayToggleError = nil
            ocReport = try OpenCoreValidator.validate(configURL: configURL, mode: selectedOCMode, amfiMode: selectedAMFIMode, installMode: selectedInstallMode)
        } catch {
            ocReport = nil
            ocError = "Failed to inspect plist read-only: \(error)"
        }
    }

    func markKeepFsSipEditedByUser() {
        keepFsSipEditedByUser = true
    }

    func setOpenCoreBootKCSipFsMode(unlockFs: Bool, at url: URL) {
        sipActionFailed = false
        do {
            let res = try OpenCoreValidator.setBootKCSipFsMode(targetURL: url, unlockFs: unlockFs)
            activeOpenCoreConfigURL = URL(fileURLWithPath: res.configPath)
            sipActionFailed = false
            sipActionMessage = res.message
            if !unlockFs {
                justCompletedBootKCInstall = false
            }
            appendLog(res.message)
        } catch {
            sipActionFailed = true
            sipActionMessage = "Failed to update OpenCore SIP setting: \(error)"
            appendLog("ERROR [SIP]: \(error)")
        }
    }

    func configureOpenCore(at url: URL) {
        ocError = nil
        ocConfigureResult = nil
        ocRestoreResult = nil
        do {
            let configURL = try OpenCoreValidator.resolveConfigURL(from: url)
            activeOpenCoreConfigURL = configURL
            // If the user has not inspected a config.plist or edited toggles yet,
            // preserve existing power boot-args in the target config.plist instead of wiping them.
            if !powerOptionsEditedByUser && !powerOptionsInitializedFromConfig {
                powerOptions = (try? OpenCoreValidator.readPowerOptions(configURL: configURL)) ?? powerOptions
            }
            let effectivePower = powerOptions.resolved()
            let keepFsUnlocked = (selectedInstallMode == .bootkc) && keepFsSipUnlockedInBootKC
            let result = try OpenCoreValidator.configure(
                targetURL: url,
                mode: selectedOCMode,
                amfiMode: selectedAMFIMode,
                payloadURL: payloadURL,
                powerOptions: effectivePower,
                installMode: selectedInstallMode,
                keepFsSipUnlockedForInstall: keepFsUnlocked,
                env: env
            )
            powerOptions = (try? OpenCoreValidator.readPowerOptions(configURL: configURL)) ?? effectivePower
            powerOptionsInitializedFromConfig = true
            powerOptionsEditedByUser = false
            displayOptions = (try? OpenCoreValidator.readDisplayOptions(configURL: configURL)) ?? displayOptions
            displayOptionsInitializedFromConfig = true
            displayOptionsEditedByUser = false
            multiDisplayEnabled = (try? OpenCoreValidator.readMultiDisplay(configURL: configURL)) ?? true
            ocConfigureResult = result
            ocReport = result.report
            refreshBootKCEFIKextState()
        } catch {
            ocError = "Failed to configure OpenCore: \(error)"
        }
    }

    func applyPowerOptionsOnly(at url: URL) {
        powerOptionsUpdateError = nil
        do {
            let effectivePower = powerOptions.resolved()
            let res = try OpenCoreValidator.setPowerOptions(targetURL: url, powerOptions: effectivePower)
            activeOpenCoreConfigURL = URL(fileURLWithPath: res.configPath)
            powerOptions = res.powerOptions
            powerOptionsInitializedFromConfig = true
            powerOptionsEditedByUser = false
            powerOptionsUpdateResult = res
            appendLog("Updated power-saving boot-args in \(res.configPath) (backup: \(res.backupPath); reboot required)")
        } catch {
            powerOptionsUpdateError = "Failed to save power settings: \(error)"
            appendLog("ERROR [Power Settings]: \(error)")
        }
    }

    func applyDisplayOptionsOnly(at url: URL) {
        displayOptionsUpdateError = nil
        do {
            let effectiveDisplay = displayOptions.resolved()
            let res = try OpenCoreValidator.setDisplayOptions(targetURL: url, displayOptions: effectiveDisplay)
            activeOpenCoreConfigURL = URL(fileURLWithPath: res.configPath)
            displayOptions = res.displayOptions
            displayOptionsInitializedFromConfig = true
            displayOptionsEditedByUser = false
            displayOptionsUpdateResult = res
            appendLog("Updated display/HDR boot-args in \(res.configPath) (backup: \(res.backupPath); reboot required)")
        } catch {
            displayOptionsUpdateError = "Failed to save display settings: \(error)"
            appendLog("ERROR [Display Settings]: \(error)")
        }
    }

    func applyHdrRefWhiteLive(nits: Int) {
        hdrRefWhiteLiveMessage = nil
        hdrRefWhiteLiveError = nil
        let normalized = GarnetHdrRefWhiteControl.normalizeBootArgNits(nits)
        let arg = (normalized == 0) ? "auto" : "\(normalized)"
        let label = (normalized == 0) ? "Auto (203 nits bypass)" : "\(normalized) nits"
        guard Self.locateBundledCLI() != nil else {
            hdrRefWhiteLiveError = "Bundled garnetctl executable not found."
            return
        }
        runCLI(
            args: ["display-options", "set", "--hdr-refwhite", arg, "--live"],
            requiresAdmin: true,
            title: "Apply HDR SDR Reference White Live",
            onSuccess: { [weak self] in
                self?.hdrRefWhiteLiveMessage = "Applied \(label) live to active HDR10 displays."
                self?.hdrRefWhiteLiveError = nil
            }
        )
    }

    func restoreOpenCore(at url: URL, stripOnly: Bool = false) {
        ocError = nil
        ocConfigureResult = nil
        ocRestoreResult = nil
        ocReport = nil
        do {
            let res = try OpenCoreValidator.restore(targetURL: url, backupURL: nil, stripOnly: stripOnly)
            ocRestoreResult = res
            if let opts = try? OpenCoreValidator.readPowerOptions(configURL: URL(fileURLWithPath: res.configPath)) {
                powerOptions = opts
                powerOptionsInitializedFromConfig = true
                powerOptionsEditedByUser = false
            }
            if let dOpts = try? OpenCoreValidator.readDisplayOptions(configURL: URL(fileURLWithPath: res.configPath)) {
                displayOptions = dOpts
                displayOptionsInitializedFromConfig = true
                displayOptionsEditedByUser = false
            }
            displayOptionsUpdateResult = nil
            displayOptionsUpdateError = nil
            multiDisplayEnabled = (try? OpenCoreValidator.readMultiDisplay(configURL: URL(fileURLWithPath: res.configPath))) ?? true
            multiDisplayToggleResult = nil
            multiDisplayToggleError = nil
        } catch {
            ocError = "Failed to restore OpenCore: \(error)"
        }
    }

    func setMultiDisplay(_ enabled: Bool, at url: URL) {
        multiDisplayToggleError = nil
        do {
            let res = try OpenCoreValidator.setMultiDisplay(targetURL: url, enabled: enabled)
            activeOpenCoreConfigURL = URL(fileURLWithPath: res.configPath)
            multiDisplayEnabled = res.enabled
            multiDisplayToggleResult = res
            ocReport = res.report
            appendLog("Multi-Display (DP / HDMI) \(res.enabled ? "enabled" : "disabled") in \(res.configPath) (reboot required)")
        } catch {
            multiDisplayToggleError = "Failed to update multi-display setting: \(error)"
            appendLog("ERROR [Multi-Display]: \(error)")
        }
    }

    func appendLog(_ text: String) {
        let ts = DateFormatter.localizedString(from: Date(), dateStyle: .none, timeStyle: .medium)
        let prefix = "[\(ts)] "
        if actionLog.isEmpty {
            actionLog = prefix + text
        } else {
            actionLog += "\n" + prefix + text
        }
    }

    func refreshCacheStatus() {
        guard !isLoadingCacheStatus else { return }
        isLoadingCacheStatus = true
        let currentEnv = env
        Task { [weak self] in
            let outcome: Result<CacheStatusReport, Error> = await Task.detached {
                do {
                    return .success(try CacheJanitor.collectStatus(env: currentEnv))
                } catch {
                    return .failure(error)
                }
            }.value
            guard let self else { return }
            self.isLoadingCacheStatus = false
            switch outcome {
            case .success(let report):
                self.cacheStatus = report
                if self.cacheActionFailed && self.cacheActionMessage.hasPrefix("Cache status scan failed:") {
                    self.cacheActionFailed = false
                    self.cacheActionMessage = ""
                }
            case .failure(let error):
                self.cacheActionFailed = true
                self.cacheActionMessage = "Cache status scan failed: \(error)"
                self.appendLog("ERROR [Cache Status]: \(error)")
            }
        }
    }

    func setCacheJanitorEnabled(_ enabled: Bool) {
        guard !isRunningCacheAction else { return }
        isRunningCacheAction = true
        cacheActionFailed = false
        cacheActionMessage = enabled
            ? "Enabling automatic cache cleanup..."
            : "Disabling automatic cache cleanup..."
        let currentEnv = env
        let fallbackCLI = Self.locateBundledCLI()?.path

        Task { [weak self] in
            let outcome: Result<(CacheJanitorAgentActionResult, CacheStatusReport?), Error> = await Task.detached {
                do {
                    let result: CacheJanitorAgentActionResult
                    if enabled {
                        let preferredCLI: String?
                        if FileManager.default.isExecutableFile(atPath: GarnetPaths.selfContainedCLIPath) {
                            preferredCLI = GarnetPaths.selfContainedCLIPath
                        } else {
                            preferredCLI = fallbackCLI
                        }
                        result = try CacheJanitor.installLaunchAgent(cliPath: preferredCLI, env: currentEnv)
                    } else {
                        result = try CacheJanitor.uninstallLaunchAgent(env: currentEnv)
                    }
                    let updated = try? CacheJanitor.collectStatus(env: currentEnv)
                    return .success((result, updated))
                } catch {
                    return .failure(error)
                }
            }.value

            guard let self else { return }
            self.isRunningCacheAction = false
            switch outcome {
            case .success(let (res, updated)):
                if let updated { self.cacheStatus = updated }
                self.cacheActionFailed = false
                self.cacheActionMessage = res.message
                self.appendLog(res.message)
            case .failure(let error):
                self.cacheActionFailed = true
                self.cacheActionMessage = "Cache janitor update failed: \(error)"
                self.appendLog("ERROR [Cache Janitor]: \(error)")
            }
        }
    }

    func pruneOldCaches() {
        guard !isRunningCacheAction else { return }
        isRunningCacheAction = true
        cacheActionFailed = false
        cacheActionMessage = "Removing old shader caches..."
        let currentEnv = env

        Task { [weak self] in
            let outcome: Result<(CachePruneReport, CacheStatusReport?), Error> = await Task.detached {
                do {
                    let res = try CacheJanitor.prune(options: CacheJanitorOptions(), env: currentEnv)
                    let updated = try? CacheJanitor.collectStatus(env: currentEnv)
                    return .success((res, updated))
                } catch {
                    return .failure(error)
                }
            }.value

            guard let self else { return }
            self.isRunningCacheAction = false
            switch outcome {
            case .success(let (res, updated)):
                if let updated { self.cacheStatus = updated }
                self.cacheActionFailed = false
                self.cacheActionMessage = res.message
                self.appendLog(res.message)
            case .failure(let error):
                self.cacheActionFailed = true
                self.cacheActionMessage = "Cache prune failed: \(error)"
                self.appendLog("ERROR [Cache Prune]: \(error)")
            }
        }
    }

    func clearActiveCaches() {
        guard !isRunningCacheAction else { return }
        isRunningCacheAction = true
        cacheActionFailed = false
        cacheActionMessage = "Clearing active shader caches..."
        let currentEnv = env

        Task { [weak self] in
            let outcome: Result<(CacheClearReport, CacheStatusReport?), Error> = await Task.detached {
                do {
                    let res = try CacheJanitor.clear(options: CacheJanitorOptions(), env: currentEnv)
                    let updated = try? CacheJanitor.collectStatus(env: currentEnv)
                    return .success((res, updated))
                } catch {
                    return .failure(error)
                }
            }.value

            guard let self else { return }
            self.isRunningCacheAction = false
            switch outcome {
            case .success(let (res, updated)):
                if let updated { self.cacheStatus = updated }
                self.cacheActionFailed = false
                self.cacheActionMessage = res.message
                self.appendLog(res.message)
            case .failure(let error):
                self.cacheActionFailed = true
                self.cacheActionMessage = "Cache clear failed: \(error)"
                self.appendLog("ERROR [Cache Clear]: \(error)")
            }
        }
    }

    func exportDiagnosticsOneClick() {
        exportDiagnostics(to: DiagnosticsManager.defaultDiagnosticsArchiveURL(), revealInFinder: true)
    }

    func exportDiagnostics(to outURL: URL, revealInFinder: Bool = true) {
        guard !isExportingDiag else { return }
        isExportingDiag = true
        diagExportFailed = false
        diagExportMessage = "Collecting diagnostics..."
        let currentEnv = env
        let pURL = payloadURL
        let logSnapshot = actionLog

        Task { [weak self] in
            let outcome: Result<URL, Error> = await Task.detached {
                do {
                    let saved = try DiagnosticsManager.exportSanitizedDiagnostics(
                        toArchive: outURL,
                        env: currentEnv,
                        payloadURL: pURL,
                        appActionLog: logSnapshot
                    )
                    return .success(saved)
                } catch {
                    return .failure(error)
                }
            }.value

            guard let self else { return }
            self.isExportingDiag = false
            switch outcome {
            case .success(let saved):
                self.lastExportedDiagURL = saved
                self.diagExportFailed = false
                self.diagExportMessage = "Saved to \(saved.path)"
                self.appendLog("Exported diagnostics bundle to \(saved.path)")
                if revealInFinder {
                    NSWorkspace.shared.activateFileViewerSelecting([saved])
                }
            case .failure(let error):
                self.diagExportFailed = true
                self.diagExportMessage = "Export failed: \(error)"
                self.appendLog("Diagnostics export failed: \(error)")
            }
        }
    }

    func setReleaseChannel(_ channel: ReleaseChannel) {
        selectedReleaseChannel = channel
        channelActionFailed = false
        let existing = (try? ChannelReleaseManager.loadChannelConfig(env: env).config) ?? GarnetChannelConfig(channel: channel)
        let updated = GarnetChannelConfig(
            schemaVersion: GarnetChannelConfig.currentSchemaVersion,
            channel: channel,
            lastCheckedISO8601: existing.lastCheckedISO8601,
            lastKnownLatestVersion: existing.lastKnownLatestVersion,
            lastKnownLatestChannel: existing.lastKnownLatestChannel,
            lastKnownReleaseURL: existing.lastKnownReleaseURL
        )
        do {
            let path = try ChannelReleaseManager.saveChannelConfig(updated, env: env)
            channelStatus = ChannelReleaseManager.collectChannelStatus(env: env, payloadURL: payloadURL)
            channelUpdateResult = nil
            channelActionFailed = false
            channelActionMessage = "Release channel set to \(channel.displayName) (\(path))."
            appendLog(channelActionMessage)
        } catch {
            channelActionFailed = true
            channelActionMessage = "Failed to save release channel: \(error)"
            appendLog("ERROR [Channel]: \(error)")
        }
    }

    func checkForChannelUpdates() {
        guard !isCheckingForUpdates else { return }
        isCheckingForUpdates = true
        channelActionFailed = false
        channelActionMessage = "Checking \(selectedReleaseChannel.displayName) channel for updates..."
        let currentEnv = env
        let targetChannel = selectedReleaseChannel
        let pURL = payloadURL

        Task { [weak self] in
            let outcome: Result<(ChannelUpdateCheckResult, ChannelStatusReport), Error> = await Task.detached {
                do {
                    let res = try ChannelReleaseManager.checkForUpdates(
                        channelOverride: targetChannel,
                        persistCheckMetadata: true,
                        env: currentEnv
                    )
                    let updatedStatus = ChannelReleaseManager.collectChannelStatus(env: currentEnv, payloadURL: pURL)
                    return .success((res, updatedStatus))
                } catch {
                    return .failure(error)
                }
            }.value

            guard let self else { return }
            self.isCheckingForUpdates = false
            switch outcome {
            case .success(let (res, st)):
                self.channelUpdateResult = res
                self.channelStatus = st
                self.channelActionFailed = (res.decision?.allowed == false)
                self.channelActionMessage = res.summary
                self.appendLog("Update Check (\(targetChannel.rawValue)): \(res.summary)")
            case .failure(let error):
                self.channelActionFailed = true
                self.channelActionMessage = "Update check failed: \(error)"
                self.appendLog("ERROR [Update Check]: \(error)")
            }
        }
    }

    func openVerifiedReleaseURL(_ rawURL: String) {
        guard let url = URL(string: rawURL),
              url.scheme?.lowercased() == "https" else {
            return
        }
        NSWorkspace.shared.open(url)
    }

    func refreshBootKCMigrationStatus() {
        let currentEnv = env
        let cfgURL = activeOpenCoreConfigURL
        Task { [weak self] in
            let status = await Task.detached {
                BootKCMigrationRunner.collectHostStatus(env: currentEnv, configURL: cfgURL)
            }.value
            guard let self else { return }
            self.bootKCMigrationStatus = status
        }
    }

    func runBootKCMigrationStage(configURL: URL, dryRun: Bool) {
        guard let pURL = payloadURL else {
            bootKCMigrationFailed = true
            bootKCMigrationMessage = "Embedded driver payload missing; cannot verify BootKC artifacts."
            appendLog("ERROR [BootKC Migration]: \(bootKCMigrationMessage)")
            return
        }
        var args = [
            "migrate-bootkc", "stage",
            "--config", configURL.path,
            "--payload", pURL.path
        ]
        if selectedAMFIMode != .anchor {
            args.append("--no-amfi-anchor")
        }
        if dryRun {
            args.append("--dry-run")
        }
        bootKCMigrationFailed = false
        bootKCMigrationMessage = dryRun ? "Previewing Step 1 (Stage BootKC)..." : "Running Step 1 (Stage BootKC)..."
        runCLI(
            args: args,
            requiresAdmin: !dryRun,
            title: dryRun ? "BootKC Migration Step 1 Dry-Run" : "BootKC Migration Step 1 (Stage)",
            onSuccess: { [weak self] in
                self?.bootKCMigrationFailed = false
                self?.bootKCMigrationMessage = dryRun
                    ? "Step 1 preview passed. Review Activity Log, then run Step 1 to stage BootKC kexts."
                    : "Step 1 complete. Reboot now, then run Step 2 to verify BootKC armed and purge legacy AuxKC."
                self?.refreshAll()
            },
            onFailure: { [weak self] res in
                let detail = res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                self?.bootKCMigrationFailed = true
                self?.bootKCMigrationMessage = detail.isEmpty ? "Step 1 failed (exit \(res.exitCode))." : detail
            }
        )
    }

    func runBootKCMigrationPurgeLegacy(dryRun: Bool) {
        var args = ["migrate-bootkc", "purge-legacy"]
        if let pURL = payloadURL {
            args.append(contentsOf: ["--payload", pURL.path])
        }
        if dryRun {
            args.append("--dry-run")
        }
        bootKCMigrationFailed = false
        bootKCMigrationMessage = dryRun ? "Previewing Step 2 (Purge Legacy AuxKC)..." : "Running Step 2 (Purge Legacy AuxKC)..."
        runCLI(
            args: args,
            requiresAdmin: !dryRun,
            title: dryRun ? "BootKC Migration Step 2 Dry-Run" : "BootKC Migration Step 2 (Purge Legacy)",
            onSuccess: { [weak self] in
                self?.bootKCMigrationFailed = false
                self?.bootKCMigrationMessage = dryRun
                    ? "Step 2 preview passed. BootKC is armed and ready to purge legacy AuxKC."
                    : "Step 2 complete. Reboot now to confirm Garnet,Tier=full before Step 3."
                self?.refreshAll()
            },
            onFailure: { [weak self] res in
                let detail = res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                self?.bootKCMigrationFailed = true
                self?.bootKCMigrationMessage = detail.isEmpty ? "Step 2 failed (exit \(res.exitCode))." : detail
            }
        )
    }

    func runBootKCMigrationTightenSip(configURL: URL, dryRun: Bool) {
        var args = [
            "migrate-bootkc", "tighten-sip",
            "--config", configURL.path
        ]
        if dryRun {
            args.append("--dry-run")
        }
        bootKCMigrationFailed = false
        bootKCMigrationMessage = dryRun ? "Previewing Step 3 (Tighten Full SIP)..." : "Running Step 3 (Tighten Full SIP)..."
        runCLI(
            args: args,
            requiresAdmin: !dryRun,
            title: dryRun ? "BootKC Migration Step 3 Dry-Run" : "BootKC Migration Step 3 (Tighten Full SIP)",
            onSuccess: { [weak self] in
                self?.bootKCMigrationFailed = false
                self?.bootKCMigrationMessage = dryRun
                    ? "Step 3 preview passed. Ready to tighten csr-active-config to 0x00000000."
                    : "Step 3 complete. Full SIP (0x00000000) configured — reboot to finish Pure BootKC migration."
                self?.refreshAll()
            },
            onFailure: { [weak self] res in
                let detail = res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                self?.bootKCMigrationFailed = true
                self?.bootKCMigrationMessage = detail.isEmpty ? "Step 3 failed (exit \(res.exitCode))." : detail
            }
        )
    }

    func resetBootKCMigrationState() {
        bootKCMigrationFailed = false
        bootKCMigrationMessage = "Resetting BootKC migration state..."
        runCLI(
            args: ["migrate-bootkc", "reset-state"],
            requiresAdmin: true,
            title: "Reset BootKC Migration State",
            onSuccess: { [weak self] in
                self?.bootKCMigrationFailed = false
                self?.bootKCMigrationMessage = "Migration state reset to not-started."
                self?.refreshAll()
            },
            onFailure: { [weak self] res in
                let detail = res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                self?.bootKCMigrationFailed = true
                self?.bootKCMigrationMessage = detail.isEmpty ? "Reset failed (exit \(res.exitCode))." : detail
            }
        )
    }

    func setFanSpeed(pct: Int, save: Bool? = nil) {
        let shouldSave = save ?? persistFanSettingsAcrossReboots
        let args = GarnetFanControl.buildCLIArgsForSet(pct: pct, save: shouldSave)
        runCLI(args: args, requiresAdmin: true, title: "Fan Speed (\(pct)%)") { [weak self] in
            self?.refreshAll()
        }
    }

    func resetFanAuto(save: Bool? = nil) {
        let shouldSave = save ?? persistFanSettingsAcrossReboots
        let args = GarnetFanControl.buildCLIArgsForAuto(save: shouldSave)
        runCLI(args: args, requiresAdmin: true, title: "Restore Auto Fan") { [weak self] in
            self?.refreshAll()
        }
    }

    func setFanCurve(_ curve: GarnetFanCurve, save: Bool? = nil) {
        let shouldSave = save ?? persistFanSettingsAcrossReboots
        let args = GarnetFanControl.buildCLIArgsForCurve(curve, save: shouldSave)
        runCLI(args: args, requiresAdmin: true, title: "Apply 5-Point Fan Curve") { [weak self] in
            self?.refreshAll()
        }
    }

    func setFanZeroRpm(enable: Bool, stopTempC: Int?, hysteresisC: Int?, save: Bool? = nil) {
        let shouldSave = save ?? persistFanSettingsAcrossReboots
        let args = GarnetFanControl.buildCLIArgsForZeroRpm(
            enable: enable,
            stopTempC: stopTempC,
            hysteresisC: hysteresisC,
            save: shouldSave
        )
        runCLI(args: args, requiresAdmin: true, title: "Zero-RPM (\(enable ? "On" : "Off"))") { [weak self] in
            self?.refreshAll()
        }
    }

    func setPptLimit(offsetPct: Int, save: Bool? = nil) {
        let shouldSave = save ?? persistFanSettingsAcrossReboots
        let args = GarnetFanControl.buildCLIArgsForPpt(offsetPct: offsetPct, save: shouldSave)
        let prefix = offsetPct > 0 ? "+" : ""
        runCLI(args: args, requiresAdmin: true, title: "PPT Power Limit (\(prefix)\(offsetPct)%)") { [weak self] in
            self?.refreshAll()
        }
    }

    func resetPptLimit(save: Bool? = nil) {
        let shouldSave = save ?? persistFanSettingsAcrossReboots
        let args = GarnetFanControl.buildCLIArgsForPptReset(save: shouldSave)
        runCLI(args: args, requiresAdmin: true, title: "Reset PPT Power Limit") { [weak self] in
            self?.refreshAll()
        }
    }

    func resetOdStock() {
        let args = GarnetFanControl.buildCLIArgsForResetStock()
        runCLI(args: args, requiresAdmin: true, title: "Reset Fan & PPT to Stock") { [weak self] in
            self?.refreshAll()
        }
    }

    func applySavedTuningProfile() {
        let args = GarnetFanControl.buildCLIArgsForApplySaved()
        runCLI(args: args, requiresAdmin: true, title: "Apply Saved Fan & Power Profile") { [weak self] in
            self?.refreshAll()
        }
    }

    func clearSavedTuningProfile() {
        let args = GarnetFanControl.buildCLIArgsForClearSaved()
        runCLI(args: args, requiresAdmin: true, title: "Clear Saved Fan & Power Profile") { [weak self] in
            self?.refreshAll()
        }
    }

    private func runCLI(
        args: [String],
        requiresAdmin: Bool,
        title: String,
        onSuccess: (@MainActor () -> Void)? = nil,
        onFailure: (@MainActor (CommandResult) -> Void)? = nil
    ) {
        guard let cliURL = Self.locateBundledCLI() else {
            appendLog("ERROR [\(title)]: Bundled garnetctl executable not found.")
            onFailure?(CommandResult(exitCode: 127, stdout: "", stderr: "Bundled garnetctl executable not found."))
            return
        }
        isBusy = true
        appendLog("Starting \(title): garnetctl \(args.joined(separator: " "))")

        let digest = Self.launchCLIDigest ?? ""
        Task { [weak self] in
            let res: CommandResult = await Task.detached {
                let runner = ProcessCommandRunner()
                if requiresAdmin {
                    let cmdLine = ElevatedCLI.shellCommand(cliPath: cliURL.path, expectedSHA256: digest, arguments: args)
                    let appleScript = "do shell script \(Self.appleScriptQuote(cmdLine)) with administrator privileges"
                    return runner.run("/usr/bin/osascript", ["-e", appleScript])
                } else {
                    return runner.run(cliURL.path, args)
                }
            }.value

            guard let self else { return }
            self.isBusy = false
            if !res.stdout.isEmpty {
                self.appendLog(res.stdout.trimmingCharacters(in: .newlines))
            }
            if !res.stderr.isEmpty {
                self.appendLog("stderr: \(res.stderr.trimmingCharacters(in: .newlines))")
            }
            self.appendLog("\(title) exited with code \(res.exitCode).")
            if res.exitCode == 0, let onSuccess {
                onSuccess()
            } else {
                if res.exitCode != 0 {
                    onFailure?(res)
                }
                self.refreshAll()
            }
        }
    }

    nonisolated static func shellQuote(_ s: String) -> String {
        "'" + s.replacingOccurrences(of: "'", with: "'\\''") + "'"
    }

    nonisolated static func appleScriptQuote(_ s: String) -> String {
        let escaped = s
            .replacingOccurrences(of: "\\", with: "\\\\")
            .replacingOccurrences(of: "\"", with: "\\\"")
        return "\"\(escaped)\""
    }
}
