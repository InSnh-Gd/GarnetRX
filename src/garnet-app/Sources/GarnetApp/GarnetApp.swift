import SwiftUI
import AppKit
import Foundation
#if canImport(GarnetCore)
import GarnetCore
#endif

@main
@MainActor
final class GarnetAppDelegate: NSObject, NSApplicationDelegate, NSToolbarDelegate, NSToolbarItemValidation, NSMenuItemValidation {
    private var window: NSWindow?
    private var splitViewController: NSSplitViewController?
    private var refreshToolbarItem: NSToolbarItem?
    private var hudController: MenuBarHudController?
    private let model = GarnetAppModel()

    private static let refreshItemIdentifier = NSToolbarItem.Identifier("GarnetRefresh")

    static func main() {
        let app = NSApplication.shared
        let delegate = GarnetAppDelegate()
        app.delegate = delegate
        app.setActivationPolicy(.regular)
        app.run()
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        model.onLanguageChange = { [weak self] in
            self?.buildMainMenu()
            self?.updateWindowChrome()
        }
        model.onChromeStateChange = { [weak self] in
            self?.updateWindowChrome()
        }
        buildMainMenu()
        showMainWindow()
        hudController = MenuBarHudController(model: model)
        updateWindowChrome()
        NSApp.activate()
        model.refreshAll()
    }

    func applicationWillTerminate(_ notification: Notification) {
        hudController?.teardown()
    }

    func application(_ application: NSApplication, open urls: [URL]) {
        for url in urls {
            guard let route = GarnetURLRoute.parse(url) else { continue }
            switch route {
            case .openTab(let tabName):
                if let section = GarnetSection(rawValue: tabName) {
                    model.selectedSection = section
                }
                window?.makeKeyAndOrderFront(nil)
                NSApp.activate(ignoringOtherApps: true)
            case .hudShow:
                hudController?.setHudVisible(true)
            case .hudHide:
                hudController?.setHudVisible(false)
            case .hudToggle:
                hudController?.toggleHudVisible()
            case .applyProfile(let profileName):
                _ = GarnetControlXPCClient.applyNamedProfile(profileName)
            }
        }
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
        [.toggleSidebar, .sidebarTrackingSeparator, .flexibleSpace, Self.refreshItemIdentifier]
    }

    func toolbarAllowedItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        [.toggleSidebar, .sidebarTrackingSeparator, .flexibleSpace, Self.refreshItemIdentifier]
    }

    func toolbar(
        _ toolbar: NSToolbar,
        itemForItemIdentifier itemIdentifier: NSToolbarItem.Identifier,
        willBeInsertedIntoToolbar flag: Bool
    ) -> NSToolbarItem? {
        guard itemIdentifier == Self.refreshItemIdentifier else { return nil }
        let item = NSToolbarItem(itemIdentifier: itemIdentifier)
        item.image = NSImage(systemSymbolName: "arrow.clockwise", accessibilityDescription: nil)
        item.isBordered = true
        item.target = self
        item.action = #selector(refreshFromChrome(_:))
        refreshToolbarItem = item
        applyRefreshItemTitles()
        return item
    }

    func validateToolbarItem(_ item: NSToolbarItem) -> Bool {
        guard item.itemIdentifier == Self.refreshItemIdentifier else { return true }
        return !model.isBusy
    }

    func validateMenuItem(_ menuItem: NSMenuItem) -> Bool {
        if menuItem.action == #selector(refreshFromChrome(_:)) {
            return !model.isBusy
        }
        if menuItem.action == #selector(toggleMenuBarHudFromMenu(_:)) {
            menuItem.state = (hudController?.isHudVisible == true) ? .on : .off
            return true
        }
        return true
    }

    /// One refresh entry point for every page: toolbar button and View > Refresh (Command-R).
    @objc private func refreshFromChrome(_ sender: Any?) {
        model.refreshAll()
    }

    @objc private func toggleMenuBarHudFromMenu(_ sender: Any?) {
        hudController?.toggleHudVisible()
    }

    private func applyRefreshItemTitles() {
        let title = L10n.text(.commonRefresh, model.resolvedLanguage)
        refreshToolbarItem?.label = title
        refreshToolbarItem?.paletteLabel = title
        refreshToolbarItem?.toolTip = title
    }

    /// The window title names the selected page and the subtitle carries the driver state, so
    /// pages do not repeat a title row inside their content.
    private func updateWindowChrome() {
        guard let window else { return }
        let section = model.selectedSection ?? .install
        window.title = L10n.text(section.titleKey, model.resolvedLanguage)
        window.subtitle = model.windowSubtitle
        applyRefreshItemTitles()
        window.toolbar?.validateVisibleItems()
    }

    private func buildMainMenu() {
        let lang = model.resolvedLanguage
        let mainMenu = NSMenu()

        let appMenuItem = NSMenuItem()
        let appMenu = NSMenu()
        appMenu.addItem(withTitle: L10n.text(.menuAbout, lang), action: #selector(NSApplication.orderFrontStandardAboutPanel(_:)), keyEquivalent: "")
        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: L10n.text(.menuHide, lang), action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        let hideOthers = appMenu.addItem(withTitle: L10n.text(.menuHideOthers, lang), action: #selector(NSApplication.hideOtherApplications(_:)), keyEquivalent: "h")
        hideOthers.keyEquivalentModifierMask = [.command, .option]
        appMenu.addItem(withTitle: L10n.text(.menuShowAll, lang), action: #selector(NSApplication.unhideAllApplications(_:)), keyEquivalent: "")
        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: L10n.text(.menuQuit, lang), action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        appMenuItem.submenu = appMenu
        mainMenu.addItem(appMenuItem)

        let editMenuItem = NSMenuItem()
        let editMenu = NSMenu(title: L10n.text(.menuEdit, lang))
        editMenu.addItem(withTitle: L10n.text(.menuCut, lang), action: #selector(NSText.cut(_:)), keyEquivalent: "x")
        editMenu.addItem(withTitle: L10n.text(.menuCopy, lang), action: #selector(NSText.copy(_:)), keyEquivalent: "c")
        editMenu.addItem(withTitle: L10n.text(.menuPaste, lang), action: #selector(NSText.paste(_:)), keyEquivalent: "v")
        editMenu.addItem(withTitle: L10n.text(.menuSelectAll, lang), action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")
        editMenuItem.submenu = editMenu
        mainMenu.addItem(editMenuItem)

        let viewMenuItem = NSMenuItem()
        let viewMenu = NSMenu(title: L10n.text(.menuView, lang))
        let refreshItem = viewMenu.addItem(withTitle: L10n.text(.commonRefresh, lang), action: #selector(refreshFromChrome(_:)), keyEquivalent: "r")
        refreshItem.target = self
        viewMenu.addItem(.separator())
        let toggleItem = viewMenu.addItem(withTitle: L10n.text(.menuToggleSidebar, lang), action: #selector(NSSplitViewController.toggleSidebar(_:)), keyEquivalent: "s")
        toggleItem.keyEquivalentModifierMask = [.command, .control]
        let hudItem = viewMenu.addItem(withTitle: L10n.text(.menuToggleHud, lang), action: #selector(toggleMenuBarHudFromMenu(_:)), keyEquivalent: "")
        hudItem.target = self
        viewMenu.addItem(.separator())
        viewMenu.addItem(languageMenuItem(lang))
        viewMenuItem.submenu = viewMenu
        mainMenu.addItem(viewMenuItem)

        let windowMenuItem = NSMenuItem()
        let windowMenu = NSMenu(title: L10n.text(.menuWindow, lang))
        windowMenu.addItem(withTitle: L10n.text(.menuMinimize, lang), action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m")
        windowMenu.addItem(withTitle: L10n.text(.menuZoom, lang), action: #selector(NSWindow.performZoom(_:)), keyEquivalent: "")
        windowMenu.addItem(withTitle: L10n.text(.menuClose, lang), action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        windowMenuItem.submenu = windowMenu
        mainMenu.addItem(windowMenuItem)

        NSApp.mainMenu = mainMenu
        NSApp.windowsMenu = windowMenu
    }

    /// Language submenu mirrored from the sidebar footer, so switching takes one click from the menu bar.
    private func languageMenuItem(_ lang: ResolvedAppLanguage) -> NSMenuItem {
        let item = NSMenuItem(title: L10n.text(.languageLabel, lang), action: nil, keyEquivalent: "")
        let submenu = NSMenu(title: L10n.text(.languageLabel, lang))
        let choices: [(AppLanguagePreference, L10nKey)] = [
            (.system, .languageSystem),
            (.english, .languageEnglish),
            (.simplifiedChinese, .languageSimplifiedChinese),
        ]
        for (preference, key) in choices {
            let entry = submenu.addItem(
                withTitle: L10n.text(key, lang),
                action: #selector(selectLanguageFromMenu(_:)),
                keyEquivalent: ""
            )
            entry.target = self
            entry.representedObject = preference.rawValue
            entry.state = (model.languagePreference == preference) ? .on : .off
        }
        item.submenu = submenu
        return item
    }

    @objc private func selectLanguageFromMenu(_ sender: NSMenuItem) {
        guard let raw = sender.representedObject as? String,
              let preference = AppLanguagePreference(rawValue: raw) else { return }
        model.setLanguagePreference(preference)
    }
}

struct SidebarView: View {
    @ObservedObject var model: GarnetAppModel

    var body: some View {
        List(selection: $model.selectedSection) {
            Section(L10n.text(.sidebarMonitorGroup, model.resolvedLanguage)) {
                ForEach(GarnetSection.monitorHardware) { row($0) }
            }
            Section(L10n.text(.sidebarGraphicsGroup, model.resolvedLanguage)) {
                ForEach(GarnetSection.graphicsApps) { row($0) }
            }
            Section(L10n.text(.sidebarSetupGroup, model.resolvedLanguage)) {
                ForEach(GarnetSection.setupMaintenance) { row($0) }
            }
        }
        .listStyle(.sidebar)
        .safeAreaInset(edge: .bottom, spacing: 0) {
            languagePicker
        }
    }

    private func row(_ section: GarnetSection) -> some View {
        Label(L10n.text(section.titleKey, model.resolvedLanguage), systemImage: section.systemImage)
            .tag(section)
    }

    private var languagePicker: some View {
        Picker(L10n.text(.languageLabel, model.resolvedLanguage), selection: Binding(
            get: { model.languagePreference },
            set: { model.setLanguagePreference($0) }
        )) {
            ForEach(AppLanguagePreference.allCases) { preference in
                Text(L10n.text(preference.titleKey, model.resolvedLanguage)).tag(preference)
            }
        }
        .pickerStyle(.menu)
        .labelsHidden()
        .help(L10n.text(.languageLabel, model.resolvedLanguage))
        .padding(.horizontal, 10)
        .padding(.vertical, 8)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(.bar)
    }
}

struct DetailView: View {
    @ObservedObject var model: GarnetAppModel

    var body: some View {
        Group {
            switch model.selectedSection ?? .install {
            case .overview:
                OverviewView(model: model)
            case .cooling:
                CoolingPowerView(model: model)
            case .display:
                DisplayView(model: model)
            case .apps:
                AppsMetalView(model: model)
            case .vulkan:
                VulkanRoutingView(model: model)
            case .metalfx:
                MetalFXPluginsView(model: model)
            case .install:
                InstallView(model: model)
            case .opencore:
                OpenCoreAssistantView(model: model)
            case .diagnostics:
                DiagnosticsRecoveryView(model: model)
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
    }
}

/// Sidebar destinations. The order inside each group is the rendered order.
enum GarnetSection: String, CaseIterable, Identifiable {
    case overview
    case cooling
    case display
    case apps
    case vulkan
    case metalfx
    case install
    case opencore
    case diagnostics

    var id: String { rawValue }

    static let monitorHardware: [GarnetSection] = [.overview, .cooling, .display]
    static let graphicsApps: [GarnetSection] = [.apps, .vulkan, .metalfx]
    static let setupMaintenance: [GarnetSection] = [.install, .opencore, .diagnostics]

    var titleKey: L10nKey {
        switch self {
        case .overview: return .sectionOverview
        case .cooling: return .sectionCooling
        case .display: return .sectionDisplay
        case .apps: return .sectionApps
        case .vulkan: return .sectionVulkan
        case .metalfx: return .sectionMetalFX
        case .install: return .sectionInstall
        case .opencore: return .sectionOpenCore
        case .diagnostics: return .sectionDiagnostics
        }
    }

    var systemImage: String {
        switch self {
        case .overview: return "gauge.with.dots.needle.50percent"
        case .cooling: return "fanblades"
        case .display: return "display"
        case .apps: return "speedometer"
        case .vulkan: return "cube.transparent"
        case .metalfx: return "sparkles.rectangle.stack"
        case .install: return "arrow.down.circle"
        case .opencore: return "checklist"
        case .diagnostics: return "stethoscope"
        }
    }
}

extension AppLanguagePreference {
    var titleKey: L10nKey {
        switch self {
        case .system: return .languageSystem
        case .english: return .languageEnglish
        case .simplifiedChinese: return .languageSimplifiedChinese
        }
    }
}

@MainActor
final class GarnetAppModel: ObservableObject {
    @Published var selectedSection: GarnetSection? = .install {
        didSet { onChromeStateChange?() }
    }
    @Published private(set) var languagePreference: AppLanguagePreference = AppLanguagePreference.load() {
        didSet {
            guard languagePreference != oldValue else { return }
            languagePreference.save()
            onLanguageChange?()
        }
    }
    /// Called after the language preference changes so the AppKit main menu can rebuild its titles.
    var onLanguageChange: (() -> Void)?
    /// Called when the window title or subtitle inputs (selected page, driver status) change.
    var onChromeStateChange: (() -> Void)?

    /// Window subtitle: driver state and version, or empty until the first status read finishes.
    var windowSubtitle: String {
        guard let st = runtimeStatus else { return "" }
        let state = st.driverAttached
            ? t(.ovDriverRunning)
            : (st.driverLoaded ? t(.ovDriverParked) : t(.commonNotLoaded))
        let base = t(.winDriverStatus, state)
        if let ver = st.loadedDriverVersion ?? st.installedVersion, !ver.isEmpty {
            return "\(base) · \(ver)"
        }
        return base
    }

    var resolvedLanguage: ResolvedAppLanguage { languagePreference.resolve() }

    func setLanguagePreference(_ preference: AppLanguagePreference) {
        languagePreference = preference
    }

    @Published var payloadURL: URL?
    @Published var verifiedPayload: VerifiedPayloadInfo?
    @Published var payloadError: String?
    @Published var preflight: PreflightReport?
    @Published var runtimeStatus: RuntimeStatusReport? {
        didSet { onChromeStateChange?() }
    }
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
    @Published var isInstalling: Bool = false
    @Published var installActionMessage: String = ""
    @Published var installActionFailed: Bool = false
    @Published var installActionCancelled: Bool = false
    @Published var isUninstalling: Bool = false
    @Published var uninstallActionMessage: String = ""
    @Published var uninstallActionFailed: Bool = false
    @Published var uninstallActionCancelled: Bool = false
    @Published var isRebuildingAux: Bool = false
    @Published var rebuildAuxActionMessage: String = ""
    @Published var rebuildAuxActionFailed: Bool = false
    @Published var sipActionMessage: String = ""
    @Published var sipActionFailed: Bool = false
    @Published var allowExperimentalNavi48: Bool = false
    @Published var removeDenylistOnUninstall: Bool = false
    @Published var isBusy: Bool = false {
        didSet { onChromeStateChange?() }
    }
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

    @Published var externalPayloadInspection: ExternalPayloadInspection?
    @Published var isInspectingExternalPayload: Bool = false
    @Published var externalPayloadTrustConfirmed: Bool = false
    @Published var syncOpenCoreOnExternalInstall: Bool = true
    @Published var externalInstallMessage: String = ""
    @Published var externalInstallFailed: Bool = false
    @Published var downgradePrepMessage: String = ""
    @Published var downgradePrepFailed: Bool = false

    @Published var bootKCMigrationStatus: BootKCMigrationHostStatus?
    @Published var bootKCMigrationMessage: String = ""
    @Published var bootKCMigrationFailed: Bool = false

    @Published var persistFanSettingsAcrossReboots: Bool = true
    @Published var savedTuningStatus: GarnetTuningSavedStatus?

    @Published var onlineDisplays: [OnlineDisplaySnapshot] = []
    @Published var selectedDisplayID: UInt32?
    @Published var displayRotationAngle: DisplayRotationAngle = .deg0
    @Published var isRotatingDisplay: Bool = false
    @Published var displayRotationMessage: String = ""
    @Published var displayRotationFailed: Bool = false

    private let env = HostEnvironment()

    /// Placeholder produced off the main actor for a missing embedded payload; replaced with
    /// localized copy when the snapshot is applied.
    nonisolated static let embeddedPayloadMissingMarker = "\u{1}embedded-payload-missing"

    /// Translate a key in the currently selected language. Model status text is captured at the
    /// moment an action runs, matching how the activity log keeps a stable history.
    func t(_ key: L10nKey, _ args: CVarArg...) -> String {
        guard !args.isEmpty else { return L10n.text(key, resolvedLanguage) }
        return String(format: L10n.text(key, resolvedLanguage), arguments: args)
    }

    /// Channel names come from `GarnetCore`, which has no copy table of its own.
    func channelLabel(_ channel: ReleaseChannel) -> String {
        switch channel {
        case .stable: return t(.instStable)
        case .beta: return t(.instBeta)
        case .cuttingEdge: return t(.instCuttingEdge)
        }
    }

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
                    pErr = Self.embeddedPayloadMissingMarker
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
            if snap.pErr == Self.embeddedPayloadMissingMarker {
                self.payloadError = self.t(.msgPayloadMissing)
            } else {
                self.payloadError = snap.pErr
            }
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
            efiStatusMessage = t(.msgEfiInvalid, deviceID)
            return
        }
        isMountingEFI = true
        efiStatusFailed = false
        efiStatusMessage = (verb == "mount") ? t(.msgEfiMounting, deviceID) : t(.msgEfiUnmounting, deviceID)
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
                self.efiStatusMessage = detail.isEmpty ? t(.msgEfiActionFailed, verb, deviceID, outcome.res.exitCode) : detail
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
                    self.efiStatusMessage = t(.msgEfiMountedWithConfig, deviceID, ocPath)
                } else {
                    self.efiStatusMessage = t(.msgEfiMountedNoConfig, deviceID)
                }
            } else {
                if let active = self.activeOpenCoreConfigURL,
                   !FileManager.default.fileExists(atPath: active.path) {
                    self.activeOpenCoreConfigURL = nil
                    self.bootKCEFIKextsUpToDate = nil
                    self.refreshBootKCMigrationStatus()
                }
                self.efiStatusMessage = t(.msgEfiUnmounted, deviceID)
            }
            self.appendLog(self.efiStatusMessage)
        }
    }

    var requiresExperimentalNavi48Ack: Bool {
        preflight?.requiresExperimentalNavi48Ack ?? false
    }

    func runInstall(dryRun: Bool) {
        guard let pURL = payloadURL else {
            installActionFailed = true
            installActionCancelled = false
            installActionMessage = t(.msgPayloadMissing)
            appendLog("ERROR: " + t(.msgPayloadMissing))
            return
        }
        let needsNavi48Ack = requiresExperimentalNavi48Ack
        if needsNavi48Ack && !allowExperimentalNavi48 {
            installActionFailed = true
            installActionCancelled = false
            installActionMessage = t(.msgNavi48AckRequired)
            appendLog("ERROR: " + t(.msgNavi48AckRequired))
            return
        }
        var args = ["install", "--payload", pURL.path, "--mode", selectedInstallMode.rawValue]
        args.append(installVulkanICD ? "--with-vulkan" : "--without-vulkan")
        if needsNavi48Ack { args.append("--experimental-navi48") }
        if dryRun { args.append("--dry-run") }
        let title = dryRun ? t(.actInstallDryRun) : t(.actInstallUpgrade)
        isInstalling = true
        installActionFailed = false
        installActionCancelled = false
        installActionMessage = dryRun ? t(.msgInstallPreviewing) : t(.msgInstallingDriver)
        if dryRun {
            runCLI(
                args: args,
                requiresAdmin: false,
                title: title,
                onSuccess: { [weak self] in
                    guard let self else { return }
                    self.isInstalling = false
                    self.installActionFailed = false
                    self.installActionCancelled = false
                    self.installActionMessage = self.t(.msgInstallPreviewDone)
                    self.refreshAll()
                },
                onFailure: { [weak self] res in
                    guard let self else { return }
                    self.isInstalling = false
                    let failure = self.cliFailureSummary(res: res, title: title)
                    self.installActionCancelled = failure.cancelled
                    self.installActionFailed = !failure.cancelled
                    self.installActionMessage = failure.message
                }
            )
        } else {
            let wasBootKC = (selectedInstallMode == .bootkc)
            runCLI(
                args: args,
                requiresAdmin: true,
                title: title,
                onSuccess: { [weak self] in
                    guard let self else { return }
                    self.isInstalling = false
                    self.installActionFailed = false
                    self.installActionCancelled = false
                    self.installActionMessage = self.t(.msgInstallComplete)
                    if wasBootKC {
                        self.justCompletedBootKCInstall = true
                        self.refreshBootKCEFIKextState()
                        if self.bootKCEFIKextsUpToDate != true {
                            self.showPostBootKCUpdateEFIAlert = true
                        }
                    }
                    self.handlePostInstallMediaExtension()
                },
                onFailure: { [weak self] res in
                    guard let self else { return }
                    self.isInstalling = false
                    let failure = self.cliFailureSummary(res: res, title: title)
                    self.installActionCancelled = failure.cancelled
                    self.installActionFailed = !failure.cancelled
                    self.installActionMessage = failure.message
                }
            )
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
        mediaExtensionActionMessage = t(.mediaRegistering)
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
        let title = dryRun ? t(.actUninstallDryRun) : t(.actUninstall)
        isUninstalling = true
        uninstallActionFailed = false
        uninstallActionCancelled = false
        uninstallActionMessage = dryRun ? t(.msgUninstallPreviewing) : t(.msgUninstallingDriver)
        runCLI(
            args: args,
            requiresAdmin: !dryRun,
            title: title,
            onSuccess: { [weak self] in
                guard let self else { return }
                self.isUninstalling = false
                self.uninstallActionFailed = false
                self.uninstallActionCancelled = false
                self.uninstallActionMessage = dryRun ? self.t(.msgUninstallPreviewDone) : self.t(.msgUninstallComplete)
                self.refreshAll()
            },
            onFailure: { [weak self] res in
                guard let self else { return }
                self.isUninstalling = false
                let failure = self.cliFailureSummary(res: res, title: title)
                self.uninstallActionCancelled = failure.cancelled
                self.uninstallActionFailed = !failure.cancelled
                self.uninstallActionMessage = failure.message
            }
        )
    }

    func runRebuildAux(dryRun: Bool) {
        var args = ["rebuild-aux"]
        if dryRun { args.append("--dry-run") }
        let title = dryRun ? t(.actRebuildAuxDryRun) : t(.actRebuildAux)
        isRebuildingAux = true
        rebuildAuxActionFailed = false
        rebuildAuxActionMessage = dryRun ? t(.msgRebuildAuxPreviewing) : t(.msgRebuildingAux)
        runCLI(
            args: args,
            requiresAdmin: !dryRun,
            title: title,
            onSuccess: { [weak self] in
                guard let self else { return }
                self.isRebuildingAux = false
                self.rebuildAuxActionFailed = false
                self.rebuildAuxActionMessage = dryRun ? self.t(.msgRebuildAuxPreviewDone) : self.t(.msgRebuildAuxComplete)
                self.refreshAll()
            },
            onFailure: { [weak self] res in
                guard let self else { return }
                self.isRebuildingAux = false
                let failure = self.cliFailureSummary(res: res, title: title)
                self.rebuildAuxActionFailed = !failure.cancelled
                self.rebuildAuxActionMessage = failure.message
                self.appendLog("ERROR [\(title)]: \(failure.message)")
            }
        )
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
        runCLI(args: ["denylist", "add-app", appURL.path], requiresAdmin: true, title: t(.actDenylistAddApp))
    }

    func addDenylistProc(_ name: String) {
        let clean = name.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !clean.isEmpty else { return }
        runCLI(args: ["denylist", "add-proc", clean], requiresAdmin: true, title: t(.actDenylistAddProcess))
    }

    func removeDenylistEntry(_ entry: DenylistEntry) {
        let cmd = (entry.kind == .bundle) ? "remove-bundle" : "remove-proc"
        runCLI(args: ["denylist", cmd, entry.value], requiresAdmin: true, title: t(.actDenylistRemove))
    }

    func clearDenylist() {
        runCLI(args: ["denylist", "clear"], requiresAdmin: true, title: t(.actDenylistClear))
    }

    func setVulkanGlobalRoutingEnabled(_ enabled: Bool) {
        let sub = enabled ? "enable" : "disable"
        var args = ["vulkan", sub]
        if enabled {
            args.append(contentsOf: ["--wsi-mode", selectedVulkanWSIMode.rawValue])
        }
        guard let cliURL = Self.locateBundledCLI() else {
            vulkanActionFailed = true
            vulkanActionMessage = t(.msgBundledCLIMissing)
            appendLog("ERROR [Vulkan]: \(vulkanActionMessage)")
            return
        }
        isBusy = true
        vulkanActionFailed = false
        let currentEnv = env
        let title = enabled ? t(.actVulkanEnable) : t(.actVulkanDisable)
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
                self.vulkanActionMessage = detail.isEmpty ? self.t(.msgActionFailedExit, title, outcome.cmd.exitCode) : detail
                self.appendLog("ERROR [Vulkan]: \(self.vulkanActionMessage)")
            } else {
                self.vulkanActionFailed = false
                let baseMsg = outcome.session?.message ?? self.t(.msgActionSucceeded, title)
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
            vulkanActionMessage = t(.msgVulkanWSIFailed, "\(error)")
            appendLog("ERROR [Vulkan WSI]: \(error)")
        }
    }

    func addVulkanDenylistTarget(_ target: String) {
        let clean = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !clean.isEmpty else { return }
        do {
            let res = try VulkanRoutingManager.addDenylistTarget(clean, env: env)
            vulkanActionFailed = false
            vulkanActionMessage = t(.msgVulkanOptOutAdded, res.entry.displayLabel)
            appendLog(vulkanActionMessage)
            refreshAll()
            if vulkanScanReport != nil {
                scanVulkanApps()
            }
        } catch {
            vulkanActionFailed = true
            vulkanActionMessage = t(.msgVulkanOptOutAddFailed, "\(error)")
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
            vulkanActionMessage = t(.msgVulkanOptOutRemoved, entry.displayLabel, totalRemoved)
            appendLog(vulkanActionMessage)
            refreshAll()
            if vulkanScanReport != nil {
                scanVulkanApps()
            }
        } catch {
            vulkanActionFailed = true
            vulkanActionMessage = t(.msgVulkanOptOutRemoveFailed, "\(error)")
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
            self.appendLog(self.t(.msgVulkanScanResult, report.apps.count, report.bottles.count))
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
                self.vulkanActionMessage = self.t(.msgBottleEnableFailed, bottle.name, "\(err)")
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
                self.vulkanActionMessage = self.t(.msgBottleOpenGLFailed, bottle.name, "\(err)")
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
                self.vulkanActionMessage = self.t(.msgBottleUndoFailed, bottle.name, "\(err)")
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
            openglActionMessage = t(.msgBundledCLIMissing)
            appendLog("ERROR [OpenGL]: \(openglActionMessage)")
            return
        }
        isBusy = true
        openglActionFailed = false
        let currentEnv = env
        let title = enabled ? t(.actOpenGLEnable) : t(.actOpenGLDisable)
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
                self.openglActionMessage = detail.isEmpty ? self.t(.msgActionFailedExit, title, outcome.cmd.exitCode) : detail
                self.appendLog("ERROR [OpenGL]: \(self.openglActionMessage)")
            } else {
                self.openglActionFailed = false
                self.openglActionMessage = outcome.session?.message ?? self.t(.msgActionSucceeded, title)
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
            openglActionMessage = t(.msgOpenGLGlobalLWJGLFailed, "\(error)")
            appendLog("ERROR [OpenGL LWJGL]: \(error)")
        }
    }

    func setOpenGLRoutingMode(_ mode: OpenGLRoutingMode) {
        do {
            _ = try OpenGLRoutingManager.setRoutingMode(mode, env: env)
            openglActionFailed = false
            openglActionMessage = mode == .whitelist
                ? t(.msgOpenGLModeWhitelist)
                : t(.msgOpenGLModeDenylist)
            appendLog(openglActionMessage)
            refreshAll()
        } catch {
            openglActionFailed = true
            openglActionMessage = t(.msgOpenGLModeFailed, "\(error)")
            appendLog("ERROR [OpenGL Mode]: \(error)")
        }
    }

    func addOpenGLWhitelistTarget(_ target: String) {
        let clean = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !clean.isEmpty else { return }
        do {
            let res = try OpenGLRoutingManager.addWhitelistTarget(clean, env: env)
            openglActionFailed = false
            openglActionMessage = t(.msgOpenGLAllowAdded, res.entry.displayLabel)
            appendLog(openglActionMessage)
            refreshAll()
        } catch {
            openglActionFailed = true
            openglActionMessage = t(.msgOpenGLAllowAddFailed, "\(error)")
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
            openglActionMessage = t(.msgOpenGLAllowRemoved, entry.displayLabel, totalRemoved)
            appendLog(openglActionMessage)
            refreshAll()
        } catch {
            openglActionFailed = true
            openglActionMessage = t(.msgOpenGLAllowRemoveFailed, "\(error)")
            appendLog("ERROR [OpenGL Allowlist]: \(error)")
        }
    }

    func addOpenGLDenylistTarget(_ target: String) {
        let clean = target.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !clean.isEmpty else { return }
        do {
            let res = try OpenGLRoutingManager.addDenylistTarget(clean, env: env)
            openglActionFailed = false
            openglActionMessage = t(.msgOpenGLFallbackAdded, res.entry.displayLabel)
            appendLog(openglActionMessage)
            refreshAll()
        } catch {
            openglActionFailed = true
            openglActionMessage = t(.msgOpenGLFallbackAddFailed, "\(error)")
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
            openglActionMessage = t(.msgOpenGLFallbackRemoved, entry.displayLabel, totalRemoved)
            appendLog(openglActionMessage)
            refreshAll()
        } catch {
            openglActionFailed = true
            openglActionMessage = t(.msgOpenGLFallbackRemoveFailed, "\(error)")
            appendLog("ERROR [OpenGL Denylist]: \(error)")
        }
    }

    func copyMinecraftJVMArgs() {
        let args = OpenGLRoutingManager.minecraftArgs()
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(args, forType: .string)
        openglActionFailed = false
        openglActionMessage = t(.msgOpenGLCopiedJvmArgs)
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
            appProfileMessage = t(.msgAppProfileSaved, res.profile.displayName, res.profile.id)
            appendLog(appProfileMessage)
        } catch {
            appProfileFailed = true
            appProfileMessage = t(.msgAppProfileSaveFailed, "\(error)")
            appendLog("ERROR [App Profile]: \(error)")
        }
    }

    func updateAppPerformanceProfile(_ profile: AppPerformanceProfile) {
        do {
            appProfiles = try AppColdCacheConfig.upsert(profile)
            appProfileFailed = false
            let overrides = AppColdCacheConfig.profileEnvironmentOverrides(for: profile, baseEnv: [:])
            let summary = overrides.isEmpty
                ? t(.msgDefaultSettings)
                : overrides.keys.sorted().map { "\($0)=\(overrides[$0] ?? "")" }.joined(separator: ", ")
            appProfileMessage = t(.msgAppProfileUpdated, profile.displayName, summary)
            appendLog(appProfileMessage)
        } catch {
            appProfileFailed = true
            appProfileMessage = t(.msgAppProfileUpdateFailed, "\(error)")
            appendLog("ERROR [App Profile]: \(error)")
        }
    }

    func removeAppPerformanceProfile(_ profile: AppPerformanceProfile) {
        do {
            let res = try AppColdCacheConfig.remove(target: profile.id)
            appProfiles = res.profiles
            appProfileFailed = false
            appProfileMessage = t(.msgAppProfileDeleted, profile.displayName)
            appendLog(appProfileMessage)
        } catch {
            appProfileFailed = true
            appProfileMessage = t(.msgAppProfileDeleteFailed, "\(error)")
            appendLog("ERROR [App Profile]: \(error)")
        }
    }

    func launchAppPerformanceProfile(_ profile: AppPerformanceProfile) {
        let baseEnv = ProcessInfo.processInfo.environment
        let launchEnv = AppColdCacheConfig.launchEnvironment(for: profile, baseEnv: baseEnv)
        let overrides = AppColdCacheConfig.profileEnvironmentOverrides(for: profile, baseEnv: baseEnv)
        let overrideText = overrides.isEmpty
            ? t(.msgDefaultSettings)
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
                        self.appProfileMessage = self.t(.msgAppProfileLaunchFailed, displayName, errText)
                        self.appendLog("ERROR [Launch]: \(self.appProfileMessage)")
                    } else {
                        self.appProfileFailed = false
                        self.appProfileMessage = self.t(.msgAppProfileLaunched, displayName, overrideText)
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
                    self.appProfileMessage = self.t(.msgAppProfileLaunchFailed, displayName, errText)
                    self.appendLog("ERROR [Launch]: \(self.appProfileMessage)")
                } else {
                    self.appProfileFailed = false
                    self.appProfileMessage = self.t(.msgAppProfileLaunched, displayName, overrideText)
                    self.appendLog(self.appProfileMessage)
                }
            }
            return
        }

        appProfileFailed = true
        appProfileMessage = t(.msgAppProfileLaunchMissing, profile.displayName)
        appendLog("ERROR [Launch]: \(appProfileMessage)")
    }

    func resetBootWatchdog() {
        runCLI(args: ["watchdog", "reset"], requiresAdmin: true, title: t(.actResetWatchdog))
    }

    func runHardwareVideoSelfcheck() {
        guard !isRunningVideoSelfcheck else { return }
        isRunningVideoSelfcheck = true
        let currentEnv = env
        appendLog(t(.actVideoSelfcheckStart))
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
            ocError = t(.msgOCInspectFailed, "\(error)")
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
            sipActionMessage = t(.msgSIPUpdateFailed, "\(error)")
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
            ocError = t(.msgOCConfigureFailed, "\(error)")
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
            appendLog(t(.msgPowerBootArgsUpdated, res.configPath, res.backupPath))
        } catch {
            powerOptionsUpdateError = t(.msgPowerSaveFailed, "\(error)")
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
            appendLog(t(.msgDisplayBootArgsUpdated, res.configPath, res.backupPath))
        } catch {
            displayOptionsUpdateError = t(.msgDisplaySaveFailed, "\(error)")
            appendLog("ERROR [Display Settings]: \(error)")
        }
    }

    func applyHdrRefWhiteLive(nits: Int) {
        hdrRefWhiteLiveMessage = nil
        hdrRefWhiteLiveError = nil
        let normalized = GarnetHdrRefWhiteControl.normalizeBootArgNits(nits)
        let arg = (normalized == 0) ? "auto" : "\(normalized)"
        let label = (normalized == 0) ? t(.dispAutoNits) : t(.dispNits, normalized)
        guard Self.locateBundledCLI() != nil else {
            hdrRefWhiteLiveError = t(.msgBundledCLIMissing)
            return
        }
        runCLI(
            args: ["display-options", "set", "--hdr-refwhite", arg, "--live"],
            requiresAdmin: true,
            title: t(.actHdrLive),
            onSuccess: { [weak self] in
                self?.hdrRefWhiteLiveMessage = self?.t(.msgHdrLiveApplied, label)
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
            ocError = t(.msgOCRestoreFailed, "\(error)")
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
            appendLog(t(.msgMultiDisplayUpdated, res.enabled ? t(.commonOn) : t(.commonOff), res.configPath))
        } catch {
            multiDisplayToggleError = t(.msgMultiDisplayFailed, "\(error)")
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
                self.cacheActionMessage = self.t(.msgCacheScanFailed, "\(error)")
                self.appendLog("ERROR [Cache Status]: \(error)")
            }
        }
    }

    func setCacheJanitorEnabled(_ enabled: Bool) {
        guard !isRunningCacheAction else { return }
        isRunningCacheAction = true
        cacheActionFailed = false
        cacheActionMessage = enabled
            ? t(.msgCacheJanitorEnabling)
            : t(.msgCacheJanitorDisabling)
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
                self.cacheActionMessage = self.t(.msgCacheJanitorFailed, "\(error)")
                self.appendLog("ERROR [Cache Janitor]: \(error)")
            }
        }
    }

    func pruneOldCaches() {
        guard !isRunningCacheAction else { return }
        isRunningCacheAction = true
        cacheActionFailed = false
        cacheActionMessage = t(.msgCachePruning)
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
                self.cacheActionMessage = self.t(.msgCachePruneFailed, "\(error)")
                self.appendLog("ERROR [Cache Prune]: \(error)")
            }
        }
    }

    func clearActiveCaches() {
        guard !isRunningCacheAction else { return }
        isRunningCacheAction = true
        cacheActionFailed = false
        cacheActionMessage = t(.msgCacheClearing)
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
                self.cacheActionMessage = self.t(.msgCacheClearFailed, "\(error)")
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
        diagExportMessage = t(.msgCollectingDiagnostics)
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
                self.diagExportMessage = self.t(.msgDiagnosticsSaved, saved.path)
                self.appendLog(t(.msgDiagnosticsExported, saved.path))
                if revealInFinder {
                    NSWorkspace.shared.activateFileViewerSelecting([saved])
                }
            case .failure(let error):
                self.diagExportFailed = true
                self.diagExportMessage = self.t(.msgDiagnosticsFailed, "\(error)")
                self.appendLog(t(.msgDiagnosticsExportFailed, "\(error)"))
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
            channelActionMessage = t(.msgChannelSet, channelLabel(channel), path)
            appendLog(channelActionMessage)
        } catch {
            channelActionFailed = true
            channelActionMessage = t(.msgChannelSaveFailed, "\(error)")
            appendLog("ERROR [Channel]: \(error)")
        }
    }

    func checkForChannelUpdates(forceChannel: Bool = false) {
        guard !isCheckingForUpdates else { return }
        isCheckingForUpdates = true
        channelActionFailed = false
        channelActionMessage = t(.msgCheckingChannel, channelLabel(selectedReleaseChannel))
        let currentEnv = env
        let targetChannel = selectedReleaseChannel
        let pURL = payloadURL

        Task { [weak self] in
            let outcome: Result<(ChannelUpdateCheckResult, ChannelStatusReport), Error> = await Task.detached {
                do {
                    let res = try ChannelReleaseManager.checkForUpdates(
                        channelOverride: targetChannel,
                        forceChannel: forceChannel,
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
                self.appendLog(t(.msgUpdateCheckResult, targetChannel.rawValue, res.summary))
            case .failure(let error):
                self.channelActionFailed = true
                self.channelActionMessage = self.t(.msgUpdateCheckFailed, "\(error)")
                self.appendLog("ERROR [Update Check]: \(error)")
            }
        }
    }

    func inspectExternalInstaller(at url: URL) {
        guard !isInspectingExternalPayload else { return }
        isInspectingExternalPayload = true
        externalInstallFailed = false
        externalInstallMessage = ""
        externalPayloadTrustConfirmed = false
        let currentEnv = env
        let targetURL = url.standardizedFileURL

        Task { [weak self] in
            let outcome: Result<ExternalPayloadInspection, Error> = await Task.detached {
                do {
                    let info = try DowngradeAndUpgradeBridge.inspectExternalPayload(
                        from: targetURL,
                        verifyCodeSignatures: true,
                        env: currentEnv
                    )
                    return .success(info)
                } catch {
                    return .failure(error)
                }
            }.value

            guard let self else { return }
            self.isInspectingExternalPayload = false
            switch outcome {
            case .success(let info):
                self.externalPayloadInspection = info
                self.externalInstallFailed = false
                self.externalInstallMessage = ""
                self.appendLog("Verified external package: Garnet \(info.garnetVersion) (\(info.sourcePath))")
            case .failure(let error):
                self.externalPayloadInspection = nil
                self.externalInstallFailed = true
                self.externalInstallMessage = self.t(.msgExternalInspectFailed, "\(error)")
                self.appendLog("ERROR [External Package]: \(error)")
            }
        }
    }

    func clearExternalInstaller() {
        externalPayloadInspection = nil
        externalPayloadTrustConfirmed = false
        externalInstallFailed = false
        externalInstallMessage = ""
    }

    func runExternalInstall(dryRun: Bool) {
        guard let info = externalPayloadInspection else { return }
        var args = ["install"]
        if info.sourceKind == "dmg" {
            args.append(contentsOf: ["--dmg", info.sourcePath])
        } else {
            args.append(contentsOf: ["--payload", info.sourcePath])
        }
        let isAdHocOrUnsigned: Bool
        if case .adHocOrUnsigned = info.trustStatus {
            isAdHocOrUnsigned = true
        } else {
            isAdHocOrUnsigned = false
        }
        let effectiveMode: OpenCoreInstallMode = (info.isPre040Layout && isAdHocOrUnsigned) ? .auxkc : selectedInstallMode
        args.append(contentsOf: ["--mode", effectiveMode.rawValue])
        args.append(installVulkanICD ? "--with-vulkan" : "--without-vulkan")
        if allowExperimentalNavi48 {
            args.append("--experimental-navi48")
        }
        if info.trustStatus.requiresExplicitTrustConfirmation {
            guard externalPayloadTrustConfirmed else { return }
            args.append("--allow-untrusted-payload")
        }
        if !dryRun, syncOpenCoreOnExternalInstall, let ocURL = activeOpenCoreConfigURL {
            args.append(contentsOf: ["--sync-oc", ocURL.path])
        }
        if dryRun {
            args.append("--dry-run")
        }
        externalInstallFailed = false
        externalInstallMessage = dryRun
            ? t(.msgExternalPreviewStart, info.garnetVersion)
            : t(.msgExternalInstallStart, info.garnetVersion)
        runCLI(
            args: args,
            requiresAdmin: !dryRun,
            title: t(.actExternalInstall),
            onSuccess: { [weak self] in
                guard let self else { return }
                self.externalInstallFailed = false
                self.externalInstallMessage = dryRun ? self.t(.msgInstallPreviewDone) : self.t(.msgInstallComplete)
                self.refreshAll()
            },
            onFailure: { [weak self] res in
                guard let self else { return }
                let summary = self.cliFailureSummary(res: res, title: self.t(.actExternalInstall))
                self.externalInstallFailed = !summary.cancelled
                self.externalInstallMessage = summary.message
            }
        )
    }

    func runPrepareForDowngrade(dryRun: Bool) {
        var args = ["prepare-downgrade"]
        if dryRun {
            args.append("--dry-run")
        }
        downgradePrepFailed = false
        downgradePrepMessage = dryRun ? t(.msgPrepareDowngradePreview) : t(.msgPrepareDowngradeStart)
        runCLI(
            args: args,
            requiresAdmin: !dryRun,
            title: t(.actPrepareDowngrade),
            onSuccess: { [weak self] in
                guard let self else { return }
                self.downgradePrepFailed = false
                self.downgradePrepMessage = dryRun ? self.t(.msgInstallPreviewDone) : self.t(.msgPrepareDowngradeDone)
                self.refreshAll()
            },
            onFailure: { [weak self] res in
                guard let self else { return }
                let summary = self.cliFailureSummary(res: res, title: self.t(.actPrepareDowngrade))
                self.downgradePrepFailed = !summary.cancelled
                self.downgradePrepMessage = summary.message
            }
        )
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
            bootKCMigrationMessage = t(.msgMigrationPayloadMissing)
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
        bootKCMigrationMessage = dryRun ? t(.msgMigPreviewStage) : t(.msgMigRunStage)
        runCLI(
            args: args,
            requiresAdmin: !dryRun,
            title: dryRun ? t(.migStepOneDryRun) : t(.migStepOneRun),
            onSuccess: { [weak self] in
                guard let self else { return }
                self.bootKCMigrationFailed = false
                self.bootKCMigrationMessage = dryRun
                    ? self.t(.msgMigStagePreviewPassed)
                    : self.t(.msgMigStageDone)
                self.refreshAll()
            },
            onFailure: { [weak self] res in
                guard let self else { return }
                let detail = res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                self.bootKCMigrationFailed = true
                self.bootKCMigrationMessage = detail.isEmpty ? self.t(.msgMigStageFailed, res.exitCode) : detail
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
        bootKCMigrationMessage = dryRun ? t(.msgMigPreviewPurge) : t(.msgMigRunPurge)
        runCLI(
            args: args,
            requiresAdmin: !dryRun,
            title: dryRun ? t(.migStepTwoDryRun) : t(.migStepTwoRun),
            onSuccess: { [weak self] in
                guard let self else { return }
                self.bootKCMigrationFailed = false
                self.bootKCMigrationMessage = dryRun
                    ? self.t(.msgMigPurgePreviewPassed)
                    : self.t(.msgMigPurgeDone)
                self.refreshAll()
            },
            onFailure: { [weak self] res in
                guard let self else { return }
                let detail = res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                self.bootKCMigrationFailed = true
                self.bootKCMigrationMessage = detail.isEmpty ? self.t(.msgMigPurgeFailed, res.exitCode) : detail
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
        bootKCMigrationMessage = dryRun ? t(.msgMigPreviewTighten) : t(.msgMigRunTighten)
        runCLI(
            args: args,
            requiresAdmin: !dryRun,
            title: dryRun ? t(.migStepThreeDryRun) : t(.migStepThreeRun),
            onSuccess: { [weak self] in
                guard let self else { return }
                self.bootKCMigrationFailed = false
                self.bootKCMigrationMessage = dryRun
                    ? self.t(.msgMigTightenPreviewPassed)
                    : self.t(.msgMigTightenDone)
                self.refreshAll()
            },
            onFailure: { [weak self] res in
                guard let self else { return }
                let detail = res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                self.bootKCMigrationFailed = true
                self.bootKCMigrationMessage = detail.isEmpty ? self.t(.msgMigTightenFailed, res.exitCode) : detail
            }
        )
    }

    func resetBootKCMigrationState() {
        bootKCMigrationFailed = false
        bootKCMigrationMessage = t(.msgMigrationResetting)
        runCLI(
            args: ["migrate-bootkc", "reset-state"],
            requiresAdmin: true,
            title: t(.actMigrationReset),
            onSuccess: { [weak self] in
                guard let self else { return }
                self.bootKCMigrationFailed = false
                self.bootKCMigrationMessage = self.t(.msgMigrationResetDone)
                self.refreshAll()
            },
            onFailure: { [weak self] res in
                guard let self else { return }
                let detail = res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                self.bootKCMigrationFailed = true
                self.bootKCMigrationMessage = detail.isEmpty ? self.t(.msgMigResetFailed, res.exitCode) : detail
            }
        )
    }

    func setFanSpeed(pct: Int, save: Bool? = nil) {
        let shouldSave = save ?? persistFanSettingsAcrossReboots
        let args = GarnetFanControl.buildCLIArgsForSet(pct: pct, save: shouldSave)
        runCLI(args: args, requiresAdmin: true, title: t(.actFanSpeed, pct)) { [weak self] in
            self?.refreshAll()
        }
    }

    func resetFanAuto(save: Bool? = nil) {
        let shouldSave = save ?? persistFanSettingsAcrossReboots
        let args = GarnetFanControl.buildCLIArgsForAuto(save: shouldSave)
        runCLI(args: args, requiresAdmin: true, title: t(.actFanRestoreAuto)) { [weak self] in
            self?.refreshAll()
        }
    }

    func setFanCurve(_ curve: GarnetFanCurve, save: Bool? = nil) {
        let shouldSave = save ?? persistFanSettingsAcrossReboots
        let args = GarnetFanControl.buildCLIArgsForCurve(curve, save: shouldSave)
        runCLI(args: args, requiresAdmin: true, title: t(.actFanCurve)) { [weak self] in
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
        runCLI(args: args, requiresAdmin: true, title: t(.actZeroRpm, enable ? t(.commonOn) : t(.commonOff))) { [weak self] in
            self?.refreshAll()
        }
    }

    func setPptLimit(offsetPct: Int, save: Bool? = nil) {
        let shouldSave = save ?? persistFanSettingsAcrossReboots
        let args = GarnetFanControl.buildCLIArgsForPpt(offsetPct: offsetPct, save: shouldSave)
        let prefix = offsetPct > 0 ? "+" : ""
        runCLI(args: args, requiresAdmin: true, title: t(.actPptLimit, prefix, offsetPct)) { [weak self] in
            self?.refreshAll()
        }
    }

    func resetPptLimit(save: Bool? = nil) {
        let shouldSave = save ?? persistFanSettingsAcrossReboots
        let args = GarnetFanControl.buildCLIArgsForPptReset(save: shouldSave)
        runCLI(args: args, requiresAdmin: true, title: t(.actPptReset)) { [weak self] in
            self?.refreshAll()
        }
    }

    func resetOdStock() {
        let args = GarnetFanControl.buildCLIArgsForResetStock()
        runCLI(args: args, requiresAdmin: true, title: t(.actResetStock)) { [weak self] in
            self?.refreshAll()
        }
    }

    func applySavedTuningProfile() {
        let args = GarnetFanControl.buildCLIArgsForApplySaved()
        runCLI(args: args, requiresAdmin: true, title: t(.actApplySavedTuning)) { [weak self] in
            self?.refreshAll()
        }
    }

    func clearSavedTuningProfile() {
        let args = GarnetFanControl.buildCLIArgsForClearSaved()
        runCLI(args: args, requiresAdmin: true, title: t(.actClearSavedTuning)) { [weak self] in
            self?.refreshAll()
        }
    }

    // MARK: - Live display rotation

    func refreshOnlineDisplays() {
        guard let cliURL = Self.locateBundledCLI() else {
            onlineDisplays = []
            return
        }
        Task { [weak self] in
            let displays = await Task.detached {
                Self.fetchOnlineDisplays(cliPath: cliURL.path)
            }.value
            guard let self else { return }
            self.onlineDisplays = displays
            if let current = self.selectedDisplayID,
               displays.contains(where: { $0.displayID == current }) {
                return
            }
            self.selectedDisplayID = displays.first(where: { $0.isMain })?.displayID
                ?? displays.first?.displayID
        }
    }

    func rotateDisplay(_ display: OnlineDisplaySnapshot, to angle: DisplayRotationAngle) {
        guard !isRotatingDisplay else { return }
        guard let cliURL = Self.locateBundledCLI() else {
            displayRotationFailed = true
            displayRotationMessage = t(.msgBundledCLIMissing)
            return
        }
        isRotatingDisplay = true
        displayRotationFailed = false
        let title = t(.actRotateDisplay)
        displayRotationMessage = t(.msgRotatingDisplay, display.index, angle.rawValue)
        let selector = OnlineDisplaySnapshot.formatDisplayIDHex(display.displayID)
        let displayIndex = display.index
        let digest = Self.launchCLIDigest ?? ""
        appendLog("Starting \(title): garnetctl display-rotate set \(angle.rawValue) --display \(selector)")

        Task { [weak self] in
            let outcome: (cmd: CommandResult, displays: [OnlineDisplaySnapshot]) = await Task.detached {
                let runner = ProcessCommandRunner()
                let cmdLine = ElevatedCLI.shellCommand(
                    cliPath: cliURL.path,
                    expectedSHA256: digest,
                    arguments: ["display-rotate", "set", "\(angle.rawValue)", "--display", selector]
                )
                let appleScript = "do shell script \(GarnetAppModel.appleScriptQuote(cmdLine)) with administrator privileges"
                let res = runner.run("/usr/bin/osascript", ["-e", appleScript])
                return (res, Self.fetchOnlineDisplays(cliPath: cliURL.path))
            }.value

            guard let self else { return }
            self.isRotatingDisplay = false
            self.onlineDisplays = outcome.displays
            let observed = outcome.displays.first(where: { $0.displayID == display.displayID })?.rotationDegrees
                ?? display.rotationDegrees
            if outcome.cmd.exitCode != 0 {
                self.displayRotationFailed = true
                let detail = outcome.cmd.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
                self.displayRotationMessage = detail.isEmpty
                    ? self.t(.dispRotationFailed, "\(outcome.cmd.exitCode)")
                    : detail
            } else if observed == angle.rawValue {
                self.displayRotationFailed = false
                self.displayRotationMessage = self.t(.dispRotationApplied, displayIndex, angle.rawValue, observed)
            } else {
                self.displayRotationFailed = true
                self.displayRotationMessage = self.t(.dispRotationUnconverged, displayIndex, observed, angle.rawValue)
            }
            self.appendLog(self.displayRotationMessage)
        }
    }

    /// Read the online display list through `garnetctl display-rotate status --json`. The CLI owns
    /// the CoreGraphics/IOKit probing, so the app only decodes `OnlineDisplaySnapshot` values.
    nonisolated static func fetchOnlineDisplays(cliPath: String) -> [OnlineDisplaySnapshot] {
        struct StatusPayload: Decodable {
            let displays: [OnlineDisplaySnapshot]
        }
        let res = ProcessCommandRunner().run(cliPath, ["display-rotate", "status", "--json"])
        guard res.exitCode == 0,
              let data = res.stdout.data(using: .utf8),
              let payload = try? JSONDecoder().decode(StatusPayload.self, from: data) else {
            return []
        }
        return payload.displays
    }

    private func cliFailureSummary(res: CommandResult, title: String) -> (message: String, cancelled: Bool) {
        let stderr = res.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
        let stdout = res.stdout.trimmingCharacters(in: .whitespacesAndNewlines)
        let combined = stderr.isEmpty ? stdout : stderr
        if combined.contains("(-128)") || combined.localizedCaseInsensitiveContains("User canceled") {
            return (t(.msgAdminAuthCancelled), true)
        }
        let lines = combined
            .components(separatedBy: .newlines)
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
            .filter { !$0.isEmpty }
        let chosen = lines.last(where: {
            let lower = $0.lowercased()
            return lower.hasPrefix("error:") || lower.contains("error:") || lower.contains("failed")
        }) ?? lines.last
        if let line = chosen, !line.isEmpty {
            if line.count > 240 {
                return (String(line.prefix(239)) + "…", false)
            }
            return (line, false)
        }
        return (t(.msgActionFailedExit, title, res.exitCode), false)
    }

    private func runCLI(
        args: [String],
        requiresAdmin: Bool,
        title: String,
        onSuccess: (@MainActor () -> Void)? = nil,
        onFailure: (@MainActor (CommandResult) -> Void)? = nil
    ) {
        guard let cliURL = Self.locateBundledCLI() else {
            appendLog("ERROR [\(title)]: " + t(.msgBundledCLIMissing))
            onFailure?(CommandResult(exitCode: 127, stdout: "", stderr: t(.msgBundledCLIMissing)))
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
