// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

import SwiftUI
#if canImport(GarnetCore)
import GarnetCore
#endif

/// Every user-facing string in `Garnet.app`.
///
/// Both copy tables (`english` in this file, `zhHans` in `AppLocalizationZhHans.swift`) switch
/// over this enum without a `default` branch, so a key without copy fails to compile. The raw
/// value is the case name, which keeps diagnostics and audit scripts readable.
enum L10nKey: String, CaseIterable {
    // MARK: - Shell and navigation
    case sidebarMonitorGroup
    case sidebarGraphicsGroup
    case sidebarSetupGroup
    case sectionOverview
    case sectionCooling
    case sectionDisplay
    case sectionApps
    case sectionVulkan
    case sectionMetalFX
    case sectionInstall
    case sectionOpenCore
    case sectionDiagnostics
    case languageLabel
    case languageSystem
    case languageEnglish
    case languageSimplifiedChinese
    case menuAbout
    case menuHide
    case menuHideOthers
    case menuShowAll
    case menuQuit
    case menuEdit
    case menuCut
    case menuCopy
    case menuPaste
    case menuSelectAll
    case menuView
    case menuToggleSidebar
    case menuWindow
    case menuMinimize
    case menuZoom
    case menuClose

    // MARK: - Shared wording

    case commonRefresh
    case commonCancel
    case commonRetry
    case commonNone
    case commonNotInstalled
    case commonInstalled
    case commonLoaded
    case commonNotLoaded
    case commonUnavailable
    case commonUnknown
    case commonActive
    case commonBuiltIn
    case commonExperimental
    case commonDeprecated
    case commonOpenInFinder
    case commonRevealInFinder
    case commonChooseApp
    case commonSelectEFIPrompt
    case commonPass
    case commonFail
    case commonOn
    case commonOff
    case commonNotApplicable
    case commonSaved
    case commonFullSIPBootKC
    case commonAuxKC

    // MARK: - Overview

    case ovTitle
    case ovSubtitle
    case ovDriver
    case ovDisplays
    case ovThermalFan
    case ovSecurity
    case ovHardwareVideo
    case ovOpenExtensions
    case ovUpdateNeeded
    case ovDriverRunning
    case ovDriverParked
    case ovCollecting
    case ovTechnicalDetails
    case ovMismatchTitle
    case ovMismatchBootKC
    case ovMismatchAux
    case ovOpenOpenCore
    case ovOpenInstall
    case ovPowerManagement
    case ovIdleSleepBadge
    case ovDisplayFirmwareBadge
    case ovPowerDetails
    case ovGfxOff
    case ovDmub
    case ovSubVP
    case ovS3
    case ovRunPM
    case ovPat
    case ovPatNote
    case ovFams2Version
    case ovSafeBootRecovered
    case ovSmuWarning
    case ovSmuRangeFailed
    case ovWatchdogParkedSuffix
    case ovVideoCheckDetails
    case ovRunVideoCheck
    case ovHintGfxOffActive
    case ovHintGfxOffRefused
    case ovHintGfxOffFaulted
    case ovHintGfxOffDisabled
    case ovHintDmubActive
    case ovHintDmubFallback
    case ovHintDmubDisabled
    case ovHintSubVPActive
    case ovHintSubVPNotNeeded
    case ovHintSubVPFallback
    case ovHintSubVPDeprecated
    case ovHintS3Quarantined
    case ovHintS3Refused
    case ovHintS3Controlled
    case ovHintRunPMQuarantined
    case ovHintRunPMWaitingAudio
    case ovHintRunPMIdleHeadless

    // MARK: - Cooling and power

    case coolTitle
    case coolSubtitle
    case coolFanSection
    case coolMode
    case coolCurrentSpeed
    case coolSafeRange
    case coolControlSource
    case coolTargetSpeed
    case coolApplyFanSpeed
    case coolRestoreAuto
    case coolManualFloorNote
    case coolManualUnavailable
    case coolPersistToggle
    case coolPersistNote
    case coolCurvePower
    case coolCurveLabel
    case coolCurvePlaceholder
    case coolApplyCurve
    case coolZeroRpmLabel
    case coolEnableZeroRpm
    case coolStopTemp
    case coolHysteresis
    case coolApplyZeroRpm
    case coolZeroRpmUnavailable
    case coolPptLabel
    case coolApplyPowerLimit
    case coolResetPowerLimit
    case coolPptUnavailable
    case coolS3Reapply
    case coolResetStock
    case coolSavedProfileTitle
    case coolSavedProfileInvalid
    case coolSavedBootProfileOne
    case coolSavedBootProfileMany
    case coolNoSavedProfile
    case coolApplySavedNow
    case coolClearSavedProfile
    case coolBootDaemonBlocked
    case coolBootDaemonActive
    case coolBootDaemonInstalled
    case coolBootDaemonMissing
    case coolClearSavedTitle
    case coolClearSavedConfirm
    case coolClearSavedMessage
    case coolProfileEmpty
    case coolRangeValue
    case coolPercentValue
    case coolPptValue

    // MARK: - Display

    case dispTitle
    case dispSubtitle
    case dispRotationTitle
    case dispRotationNote
    case dispTargetDisplay
    case dispRotation
    case dispApplyRotation
    case dispRefreshDisplays
    case dispNoDisplays
    case dispDisplayLabel
    case dispMainTag
    case dispHdrTitle
    case dispHdrNote
    case dispApplyLive
    case dispAutoNits
    case dispNits
    case dispBootFlagsTitle
    case dispBootFlagsNote
    case dispOpenBootFlags
    case dispConnectedDisplays
    case dispRotationApplied
    case dispRotationFailed
    case dispRotationUnconverged

    // MARK: - OpenCore and EFI

    case ocTitle
    case ocSubtitle
    case ocEfiSection
    case ocNoEfiPartitions
    case ocTargetEFI
    case ocUnmountEFI
    case ocMountEFI
    case ocConfigReady
    case ocBootConfig
    case ocBarMode
    case ocAmfiMode
    case ocInstallMode
    case ocBootKCModeNote
    case ocAuxModeNote
    case ocSelfLockoutTitle
    case ocSelfLockoutBody
    case ocKeepFsUnlocked
    case ocSecuritySummary
    case ocSipUnlockedTemp
    case ocFullSipEnabled
    case ocPartialSip
    case ocAmfiEnabled
    case ocAmfiDisabled
    case ocBootKCNeedsAnchorTitle
    case ocBootKCNeedsAnchorBody
    case ocSwitchToAnchor
    case ocApplyToMounted
    case ocConfigureOpenCore
    case ocChooseOther
    case ocRestoreOpenCore
    case ocUpdatedConfig
    case ocModifiedFiles
    case ocConfigPath
    case ocBackupPath
    case ocBaselineBackup
    case ocPciBarKext
    case ocBootKCGarnet
    case ocBootKCHdau
    case ocBootKCAccel
    case ocSmcKext
    case ocRecoveryTool
    case ocAnchorInjector
    case ocRestoredConfig
    case ocRestoredFromBackup
    case ocStrippedInPlace
    case ocPreRestoreBackup
    case ocDisabledKexts
    case ocRemovedArtifacts
    case ocWhatChanges
    case ocWhatChangesBootKC
    case ocWhatChangesAux
    case ocWatchdogNote
    case ocRecoveryToolNote
    case ocValidationMatches
    case ocValidationIssues
    case ocPassedChecks
    case ocBootDisplayFlags
    case ocBootDisplayFlagsNote
    case ocHdrEnabled
    case ocHdrEnabledNote
    case ocHdrRefWhiteDefault
    case ocMultiDisplay
    case ocMultiDisplayNote
    case ocMultiDisplayResult
    case ocCleanedBootArgs
    case ocVrr
    case ocVrrOff
    case ocVrrStandby
    case ocVrrForce
    case ocAdvancedDisplay
    case ocColorDepth
    case ocDepth8
    case ocDepth10
    case ocDepth12
    case ocHighRefreshSynth
    case ocHighRefreshSynthNote
    case ocHidpi
    case ocHidpiNote
    case ocUhbr
    case ocUhbrNote
    case ocHdmiFrl
    case ocHdmiFrlNote
    case ocHdrSliderBridge
    case ocHdrSliderOff
    case ocHdrSliderAuto
    case ocHdrSliderForce
    case ocHdrSliderNote
    case ocSaveDisplaySettings
    case ocSaveDisplaySettingsPick
    case ocUnsavedDisplay
    case ocSavedToConfig
    case ocDisplayFooter
    case ocBootPowerFlags
    case ocBootPowerFlagsNote
    case ocGfxOff
    case ocGfxOffNote
    case ocDmub
    case ocDmubNote
    case ocS3
    case ocS3Note
    case ocExperimentalPower
    case ocSubVP
    case ocSubVPNote
    case ocRunPM
    case ocRunPMNote
    case ocSavePowerSettings
    case ocSavePowerSettingsPick
    case ocUnsavedPower
    case ocPowerFooter
    case ocManualSetup
    case ocDropConfig
    case ocInspectReadOnly
    case ocExportKext
    case ocKextExportMessage
    case ocKextExported
    case ocKextExportFailed
    case ocCopySnippet
    case ocCopiedSnippet
    case ocRecoveryBootArgs
    case ocPromptConfigure
    case ocPromptRestore
    case ocPromptExportHere
    case ocPromptInspect
    case ocPromptUnlockProtection
    case ocPromptRelockSip

    // MARK: - Install and updates

    case instTitle
    case instSubtitle
    case instReleaseBadge
    case instSystemCheck
    case instChecking
    case instRecheck
    case instCheckDetails
    case instComponents
    case instRecommendedMode
    case instRecommendedModeWarning
    case instReadyToInstall
    case instSipNeeded
    case instRequirementsNotMet
    case instSummary
    case instStatusReady
    case instStatusSipSetup
    case instStatusBlocked
    case instSipGuideTitle
    case instSipGuideBody
    case instOpenOpenCorePage
    case instSipCardTitle
    case instSipCardBody
    case instUnlockFilesystem
    case instUnlockFilesystemPick
    case instRelockTitle
    case instRelockBody
    case instRelockButton
    case instNextStepEFI
    case instNextStepEFIStale
    case instNextStepEFIMount
    case instUpdateEFINow
    case instChannelSection
    case instReleaseChannel
    case instStable
    case instCuttingEdge
    case instStableNote
    case instCuttingEdgeNote
    case instInstalledLabel
    case instBundledLabel
    case instLatestKnown
    case instLastChecked
    case instCheckForUpdates
    case instOpenReleasePage
    case instBundledTransition
    case instInstallUpgrade
    case instBeforeMacOSUpdate
    case instBeforeUpdateBootKC
    case instBeforeUpdateAux
    case instVulkanToggle
    case instVulkanNote
    case instNavi48Toggle
    case instAmfiWarning
    case instInstallMismatchBootKC
    case instInstallMismatchAux
    case instPreviewChanges
    case instInstallOrUpgrade
    case instUninstallSection
    case instUninstallNoteBootKC
    case instUninstallNoteAux
    case instRemoveDenylist
    case instPreviewUninstall
    case instUninstallAction
    case instUninstallTitleBootKC
    case instUninstallTitleAux
    case instUninstallMessageBootKC
    case instUninstallMessageAux
    case instAmfiAlertTitle
    case instAmfiAlertBody
    case instAmfiInstallAnyway
    case instPostBootKCTitle
    case instPostBootKCBody
    case instLater
    case instActivityLog
    case instNoActions
    case instMediaSection
    case mediaTitleEnabled
    case mediaTitleDisabled
    case mediaTitleApprove
    case mediaTitleRegister
    case mediaTitleNotIncluded
    case mediaBodyEnabled
    case mediaBodyApprove
    case mediaBodyRegister
    case mediaBodyNotIncluded
    case mediaMoveApp
    case mediaOpenSettings
    case mediaRegister
    case mediaRegistering

    // MARK: - BootKC migration

    case migSection
    case migIntro
    case migStateNotStarted
    case migStateStaged
    case migStatePurged
    case migStateCompleted
    case migDarwinNotice
    case migStateFileError
    case migNextAction
    case migBootKCLateBind
    case migAccel
    case migTier
    case migLegacyAuxKC
    case migLiveSIP
    case migESPRecovery
    case migPresentPathsOne
    case migPresentPathsMany
    case migClean
    case migFsUnlocked
    case migFsLocked
    case migESPReady
    case migESPPresent
    case migESPPreparedOnStepOne
    case migESPMountToInspect
    case migStepOneTitle
    case migStepTwoTitle
    case migStepThreeTitle
    case migPreview
    case migRunStepOne
    case migRunStepTwo
    case migRunStepThree
    case migReset
    case migResetTitle
    case migResetConfirm
    case migResetMessage
    case migRollbackDetails
    case migStateFile
    case migTargetConfig
    case migTargetNotMounted
    case migUnavailable
    case migPromptPreviewStepOne
    case migPromptPreviewStepThree
    case migPromptStage
    case migPromptTighten
    case migStepOneDryRun
    case migStepTwoDryRun
    case migStepThreeDryRun

    // MARK: - Diagnostics and recovery

    case diagTitle
    case diagSubtitle
    case diagWatchdogSection
    case diagWatchdogState
    case diagWatchdogFailCount
    case diagWatchdogHealthy
    case diagWatchdogArmed
    case diagWatchdogParked
    case diagWatchdogBypassed
    case diagResetWatchdog
    case diagResetWatchdogNote
    case diagParkedTitle
    case diagParkedBody
    case diagParkedReset
    case diagExportSection
    case diagExportNote
    case diagExportDesktop
    case diagSaveAs
    case diagAuxKCSection
    case diagAuxKCNote
    case diagCheckLayout
    case diagRebuildAux
    case diagActivityLog

    // MARK: - Apps and Metal

    case appsTitle
    case appsSubtitle
    case appsAddApp
    case appsAddAppNote
    case appsDropMessage
    case appsBundleField
    case appsAddAppButton
    case appsProfiles
    case appsNoProfiles
    case appsLaunch
    case appsDeleteProfile
    case appsAsyncPso
    case appsAsyncPsoNote
    case appsAfmf
    case appsAdaptiveGuard
    case appsAfmfNote
    case appsGameMode
    case appsFrameRateCap
    case appsUnlimited
    case appsFpsOption
    case appsGameModeNote
    case appsTroubleshooting
    case appsDisableAsyncPrewarm
    case appsDisableGpl
    case appsDisableDiskCache
    case appsDeleteTitle
    case appsDeleteMessage
    case appsDenylist
    case appsDenylistNote
    case appsDenylistDrop
    case appsExcludeApp
    case appsProcessField
    case appsAddProcess
    case appsClearAll
    case appsNoExcluded
    case appsRemoveEntry
    case appsClearDenylistTitleOne
    case appsClearDenylistTitleMany
    case appsClearDenylistConfirm

    // MARK: - Shader cache

    case cacheSection
    case cacheNote
    case cacheSize
    case cacheBudget
    case cacheBudgetValue
    case cacheReclaimable
    case cacheFreeDisk
    case cacheLowDisk
    case cacheAutoCleanup
    case cacheAutoToggle
    case cacheAutoNote
    case cacheRemoveOld
    case cacheClearActive
    case cacheChecking
    case cacheUnavailable
    case cacheClearTitle
    case cacheClearConfirm
    case cacheClearMessage
    case cacheJanitorBlocked
    case cacheJanitorActive
    case cacheJanitorInstalled
    case cacheJanitorOff

    // MARK: - Vulkan

    case vkTitle
    case vkSubtitle
    case vkTabVulkan
    case vkTabOpenGL
    case vkTabWine
    case vkSteamRestart
    case vkRoutingSection
    case vkRouteToggle
    case vkRouteNote
    case vkRuntimeDetails
    case vkPresentationSection
    case vkPresentMode
    case vkApplyPresentMode
    case vkExperimentalNote
    case vkOptOutSection
    case vkOptOutNote
    case vkOptOutDrop
    case vkOptOutField
    case vkAddOptOut
    case vkNoOptOut
    case vkRemoveOptOut
    case vkInstalledAppsSection
    case vkScanApps
    case vkNoAppsFound
    case vkScanNote
    case vkUseMoltenVK
    case vkUsingMoltenVK

    // MARK: - OpenGL

    case glEnable
    case glRoutingMode
    case glWhitelistMode
    case glDenylistMode
    case glWhitelistNote
    case glDenylistNote
    case glLwjgl
    case glLwjglNote
    case glCopyJvmArgs
    case glRunCheck
    case glVersion
    case glRenderer
    case glComputeResult
    case glRuntimeDetails
    case glModeCaption
    case glJvmArguments
    case glAllowlistSection
    case glAllowlistNote
    case glAllowlistDrop
    case glDenylistDrop
    case glAllowlistField
    case glAddAllowlist
    case glNoAllowlist
    case glRemove
    case glFallbackSection
    case glFallbackNote
    case glAddFallback
    case glRemoveFallback
    case glNoFallback

    // MARK: - Wine bottles

    case wineSection
    case wineNoBottles
    case wineEnableDirect
    case wineUndoOverride
    case wineWindowsGL

    // MARK: - MetalFX

    case fxTitle
    case fxSubtitle
    case fxGlobalSection
    case fxUpscaler
    case fxFrameGeneration
    case fxExternalPlugin
    case fxAppliesNote
    case fxOverridesSection
    case fxKeyField
    case fxSaveOverride
    case fxOverridePlugin
    case fxUseGlobalFirst
    case fxNoOverrides
    case fxUpscalerSummary
    case fxRemoveOverride
    case fxPluginsSection
    case fxPluginDrop
    case fxImportPlugin
    case fxNoPlugins
    case fxQuarantined
    case fxPluginVerified
    case fxPluginCheckFailed
    case fxSigningDetails
    case fxPluginId
    case fxPluginSha
    case fxPluginSigning
    case fxPluginFeatures
    case fxCheckPlugin
    case fxRemovePlugin
    case fxTrustTitle
    case fxTrustBody
    case fxTrustSource
    case fxTrustIdentity
    case fxTrustCompatibility
    case fxTrustBinary
    case fxTrustNote
    case fxTrustInstall
    case fxPickMessage
    case fxPickPrompt

    // MARK: - Model action titles and messages

    case actInstallDryRun
    case actInstallUpgrade
    case actUninstallDryRun
    case actUninstall
    case actRebuildAuxDryRun
    case actRebuildAux
    case actDenylistAddApp
    case actDenylistAddProcess
    case actDenylistRemove
    case actDenylistClear
    case actVulkanEnable
    case actVulkanDisable
    case actHdrLive
    case actResetWatchdog
    case actMigrationReset
    case actFanSpeed
    case actFanRestoreAuto
    case actFanCurve
    case actZeroRpm
    case actPptLimit
    case actPptReset
    case actResetStock
    case actApplySavedTuning
    case actClearSavedTuning
    case actRotateDisplay
    case msgBundledCLIMissing
    case msgPayloadMissing
    case msgNavi48AckRequired
    case msgEfiInvalid
    case msgEfiMounting
    case msgEfiUnmounting
    case msgEfiMountedWithConfig
    case msgEfiMountedNoConfig
    case msgEfiUnmounted
    case msgCacheScanFailed

    // MARK: - Model status messages

    case msgEfiActionFailed
    case msgVulkanWSIFailed
    case msgVulkanOptOutAdded
    case msgVulkanOptOutAddFailed
    case msgVulkanOptOutRemoved
    case msgVulkanOptOutRemoveFailed
    case msgVulkanScanResult
    case msgBottleEnableFailed
    case msgBottleOpenGLFailed
    case msgBottleUndoFailed
    case msgOpenGLGlobalLWJGLFailed
    case msgOpenGLModeWhitelist
    case msgOpenGLModeDenylist
    case msgOpenGLModeFailed
    case msgOpenGLAllowAdded
    case msgOpenGLAllowAddFailed
    case msgOpenGLAllowRemoved
    case msgOpenGLAllowRemoveFailed
    case msgOpenGLFallbackAdded
    case msgOpenGLFallbackAddFailed
    case msgOpenGLFallbackRemoved
    case msgOpenGLFallbackRemoveFailed
    case msgOpenGLCopiedJvmArgs
    case msgDefaultSettings
    case msgAppProfileSaved
    case msgAppProfileSaveFailed
    case msgAppProfileUpdated
    case msgAppProfileUpdateFailed
    case msgAppProfileDeleted
    case msgAppProfileDeleteFailed
    case msgAppProfileLaunchFailed
    case msgAppProfileLaunched
    case msgAppProfileLaunchMissing
    case msgOCInspectFailed
    case msgSIPUpdateFailed
    case msgOCConfigureFailed
    case msgPowerSaveFailed
    case msgDisplaySaveFailed
    case msgHdrLiveApplied
    case msgOCRestoreFailed
    case msgMultiDisplayFailed
    case msgCacheJanitorFailed
    case msgCachePruning
    case msgCachePruneFailed
    case msgCacheClearing
    case msgCacheClearFailed
    case msgCollectingDiagnostics
    case msgDiagnosticsSaved
    case msgDiagnosticsFailed
    case msgChannelSet
    case msgChannelSaveFailed
    case msgCheckingChannel
    case msgUpdateCheckFailed
    case msgMigrationPayloadMissing
    case msgMigrationResetting
    case msgMigrationResetDone
    case msgMigPreviewStage
    case msgMigRunStage
    case msgMigStagePreviewPassed
    case msgMigStageDone
    case msgMigStageFailed
    case msgMigPreviewPurge
    case msgMigRunPurge
    case msgMigPurgePreviewPassed
    case msgMigPurgeDone
    case msgMigPurgeFailed
    case msgMigPreviewTighten
    case msgMigRunTighten
    case msgMigTightenPreviewPassed
    case msgMigTightenDone
    case msgMigTightenFailed
    case fxMsgSavedDefaults
    case fxMsgEnterKey
    case fxMsgOverrideSaved
    case fxMsgOverrideRemoved
    case fxMsgInstalled
    case fxMsgImportFailed
    case fxMsgTrustedInstalled
    case fxMsgTrustedFailed
    case fxMsgCLIMissing
    case fxMsgVerified
    case fxMsgCheckFailed
    case fxMsgRemoved
    case fxMsgRemoveFailed
    case fxMsgSaveFailed

    // MARK: - Remaining model status messages

    case actOpenGLEnable
    case actOpenGLDisable
    case actVideoSelfcheckStart
    case migStepOneRun
    case migStepTwoRun
    case migStepThreeRun
    case msgMigResetFailed
    case msgCacheJanitorEnabling
    case msgCacheJanitorDisabling
    case msgPowerBootArgsUpdated
    case msgDisplayBootArgsUpdated
    case msgMultiDisplayUpdated
    case msgDiagnosticsExported
    case msgDiagnosticsExportFailed
    case msgUpdateCheckResult
    case msgRotatingDisplay

    // MARK: - Technical status labels

    case mediaBadgeEnabled
    case mediaBadgeDisabled
    case mediaBadgeNeedsApproval
    case mediaBadgeNotRegistered
    case mediaBadgeNotEmbedded
    case techSmuVerified
    case techSmuUnverified
    case techSmuUnverifiedRange
    case techPresent
    case techMismatchDetail
    case techLoadedParked
    case techCheckPass
    case techCheckWarn
    case techCheckFail
    case techCheckSkip
    case coolWaitingForGPU
    case instBootKCInstallNote
    case instAuxInstallNote
    case ocRestorePickMessage
    case ocMultiDisplayEnablePrompt
    case ocMultiDisplayDisablePrompt
    case vkStatusActiveVersion
    case vkStatusInstalledOffVersion
    case vkStatusActive
    case vkStatusInstalledOff
    case vkStatusMissing
    case vkWSIAutoNote
    case vkWSIIosurfaceNote
    case vkWSIMetalNote
    case vkWSIVramShadowNote

    // MARK: - Technical grid field labels

    case techLblGarnet
    case techLblAccel
    case techLblHdau
    case techLblSmc
    case techLblPciBar
    case techLblIopciUuid
    case techLblBar0
    case techLblDisplay
    case techLblIommu
    case techLblMultiDisplay
    case techLblInstalledPayload
    case techLblVulkanIcd
    case techLblRunningKext
    case techLblVersionMismatch
    case techLblVideoToolbox
    case techLblVtLauncher
    case techLblVaDriver
    case techLblThermal
    case techLblSmuTelemetry
    case techLblSmuDriverIf
    case techLblAmfiTrust
    case techLblAmfiAnchorStatus
    case techLblAuthenticatedRoot
    case techLblSipPolicy
    case techLblWatchdog
    case techLblFailedBootCount
    case dispAutoShort
    case techRunningBuild
    case vkPillIcdManifest
    case vkPillMvkBridge
    case vkPillSessionEnv
    case vkApiLaunchAgent
    case fxPluginSummarySuffix
    case msgActionFailedExit
    case msgActionSucceeded
}

/// Copy lookup for the two supported languages. Pure functions: no state, no actor isolation.
enum L10n {
    static func text(_ key: L10nKey, _ language: ResolvedAppLanguage) -> String {
        switch language {
        case .english:
            return key.english
        case .simplifiedChinese:
            return key.zhHans
        }
    }

    static func format(_ key: L10nKey, _ language: ResolvedAppLanguage, _ args: CVarArg...) -> String {
        String(format: text(key, language), arguments: args)
    }

    static func ocMode(_ mode: OpenCoreMode, _ language: ResolvedAppLanguage) -> String {
        guard language == .simplifiedChinese else { return mode.displayName }
        switch mode {
        case .full: return "Full-BAR（8/16/32 GiB）"
        case .modeSmall: return "256 MiB Small-BAR"
        }
    }

    static func amfiMode(_ mode: OpenCoreAMFIMode, _ language: ResolvedAppLanguage) -> String {
        guard language == .simplifiedChinese else { return mode.displayName }
        switch mode {
        case .anchor: return "AMFIAnchor（开启 AMFI）"
        case .legacy: return "旧版（amfi=0x80）"
        }
    }

    static func amfiState(_ state: AMFISecurityState, _ language: ResolvedAppLanguage) -> String {
        guard language == .simplifiedChinese else { return state.displayName }
        switch state {
        case .enabledViaAMFIAnchor: return "已开启（AMFIAnchor）"
        case .disabledViaBootArg: return "已关闭（amfi=0x80）"
        case .enabledWithoutAnchor: return "已开启（无信任锚）"
        }
    }

    static func authenticatedRoot(_ state: AuthenticatedRootState, _ language: ResolvedAppLanguage) -> String {
        guard language == .simplifiedChinese else { return state.displayName }
        switch state {
        case .sealed: return "系统卷已密封（SSV）"
        case .unauthenticated: return "未验证（0x0800）"
        case .unknown: return "未知"
        }
    }

    static func sipState(_ state: SIPKextFsState, csrHex: String?, _ language: ResolvedAppLanguage) -> String {
        guard language == .simplifiedChinese else { return state.displayName(csrHex: csrHex) }
        switch state {
        case .fullSIP: return "0x0000 完整 SIP"
        case .minimalAuxKC: return "0x0003 最小 AuxKC"
        case .legacyAuxKC: return "0x0803 旧版 AuxKC"
        case .custom: return "\(csrHex ?? "自定义") 自定义 SIP"
        case .unknown: return "未知"
        }
    }

    static func powerBadge(_ badge: String, _ language: ResolvedAppLanguage) -> String {
        guard language == .simplifiedChinese else { return badge }
        switch badge {
        case "Active": return "已启用"
        case "Sleeping": return "休眠中"
        case "Waking": return "唤醒中"
        case "Suspended": return "已挂起"
        case "Off": return "关闭"
        case "Not needed": return "无需启用"
        case "Blocked": return "已阻止"
        case "Refused": return "已拒绝"
        case "Faulted": return "异常"
        case "Fallback": return "已回退"
        case "Quarantined": return "已隔离"
        default: return badge
        }
    }

    static func wsiMode(_ mode: VulkanWSIPresentMode, _ language: ResolvedAppLanguage) -> String {
        guard language == .simplifiedChinese else { return mode.displayName }
        switch mode {
        case .auto: return "自动（推荐）"
        case .iosurface: return "Direct IOSurface（零拷贝）"
        case .metal: return "Metal Blit（兼容）"
        case .vramShadow: return "VRAM Shadow（旧别名）"
        }
    }

    static func fxUpscaler(_ backend: FXUpscalerBackend, _ language: ResolvedAppLanguage) -> String {
        guard language == .simplifiedChinese else { return backend.displayName }
        switch backend {
        case .auto: return "自动"
        case .fsr3: return "FSR 3.1"
        case .apple: return "Apple"
        case .off: return "关闭"
        }
    }

    static func fxFrameGen(_ backend: FXFrameGenBackend, _ language: ResolvedAppLanguage) -> String {
        guard language == .simplifiedChinese else { return backend.displayName }
        switch backend {
        case .auto: return "自动"
        case .fsr3: return "内置 FSR 3.1"
        case .mlfg: return "内置 WMMA 帧生成"
        case .plugin: return "外部插件"
        case .off: return "关闭"
        }
    }

    static func fanMode(_ fan: GarnetFanSnapshot, _ language: ResolvedAppLanguage) -> String {
        guard language == .simplifiedChinese else { return fan.modeDisplayLabel }
        if !fan.allowed {
            if let r = fan.reason, !r.isEmpty, r != "ok", r != "none" {
                return "只读（\(r)）"
            }
            return "只读"
        }
        if fan.overrideActive || fan.mode == "override" {
            return "手动下限"
        }
        switch GarnetFanMode.from(name: fan.mode) {
        case .auto: return "自动"
        case .override: return "手动下限"
        default: return fan.modeDisplayLabel
        }
    }
}

extension L10nKey {
    /// English copy. Positional specifiers (`%1$@`, `%2$d`) are filled by `L10n.format`.
    var english: String {
        switch self {

        case .sidebarMonitorGroup: return "Status & Hardware"
        case .sidebarGraphicsGroup: return "Graphics & Apps"
        case .sidebarSetupGroup: return "Setup & Maintenance"
        case .sectionOverview: return "Overview"
        case .sectionCooling: return "Cooling & Power"
        case .sectionDisplay: return "Display"
        case .sectionApps: return "Apps & Metal"
        case .sectionVulkan: return "Vulkan & OpenGL"
        case .sectionMetalFX: return "MetalFX"
        case .sectionInstall: return "Install & Updates"
        case .sectionOpenCore: return "OpenCore & EFI"
        case .sectionDiagnostics: return "Diagnostics & Recovery"
        case .languageLabel: return "Language"
        case .languageSystem: return "System"
        case .languageEnglish: return "English"
        case .languageSimplifiedChinese: return "简体中文"
        case .menuAbout: return "About Garnet"
        case .menuHide: return "Hide Garnet"
        case .menuHideOthers: return "Hide Others"
        case .menuShowAll: return "Show All"
        case .menuQuit: return "Quit Garnet"
        case .menuEdit: return "Edit"
        case .menuCut: return "Cut"
        case .menuCopy: return "Copy"
        case .menuPaste: return "Paste"
        case .menuSelectAll: return "Select All"
        case .menuView: return "View"
        case .menuToggleSidebar: return "Toggle Sidebar"
        case .menuWindow: return "Window"
        case .menuMinimize: return "Minimize"
        case .menuZoom: return "Zoom"
        case .menuClose: return "Close"

        case .commonRefresh: return "Refresh"
        case .commonCancel: return "Cancel"
        case .commonRetry: return "Retry"
        case .commonNone: return "None"
        case .commonNotInstalled: return "Not installed"
        case .commonInstalled: return "Installed"
        case .commonLoaded: return "Loaded"
        case .commonNotLoaded: return "Not loaded"
        case .commonUnavailable: return "Unavailable"
        case .commonUnknown: return "Unknown"
        case .commonActive: return "Active"
        case .commonBuiltIn: return "Built-in"
        case .commonExperimental: return "Experimental"
        case .commonDeprecated: return "Deprecated"
        case .commonOpenInFinder: return "Open in Finder"
        case .commonRevealInFinder: return "Reveal in Finder"
        case .commonChooseApp: return "Choose App…"
        case .commonSelectEFIPrompt: return "Select your mounted EFI folder, OC folder, or config.plist"
        case .commonPass: return "Pass"
        case .commonFail: return "Fail"
        case .commonOn: return "On"
        case .commonOff: return "Off"
        case .commonNotApplicable: return "n/a"
        case .commonSaved: return "Saved"
        case .commonFullSIPBootKC: return "Full SIP (BootKC)"
        case .commonAuxKC: return "AuxKC"

        case .ovTitle: return "Overview"
        case .ovSubtitle: return "Driver health, video decoding, and power state for this Mac."
        case .ovDriver: return "Driver"
        case .ovDisplays: return "Displays"
        case .ovThermalFan: return "Thermal & Fan"
        case .ovSecurity: return "Security"
        case .ovHardwareVideo: return "Hardware Video"
        case .ovOpenExtensions: return "Open Extensions…"
        case .ovUpdateNeeded: return "Update Needed"
        case .ovDriverRunning: return "Running"
        case .ovDriverParked: return "Parked"
        case .ovCollecting: return "Collecting driver status..."
        case .ovTechnicalDetails: return "Technical Details"
        case .ovMismatchTitle: return "Loaded Driver Does Not Match This Release"
        case .ovMismatchBootKC: return "Version mismatch detected (%1$@). Apply your Full SIP (BootKC) configuration on the OpenCore page and reboot."
        case .ovMismatchAux: return "Version mismatch detected (%1$@). Run Install or Upgrade on the Install page and reboot."
        case .ovOpenOpenCore: return "Open OpenCore"
        case .ovOpenInstall: return "Open Install"
        case .ovPowerManagement: return "Power Management"
        case .ovIdleSleepBadge: return "Idle Sleep: %1$@"
        case .ovDisplayFirmwareBadge: return "Display Firmware: %1$@"
        case .ovPowerDetails: return "Power Management Details"
        case .ovGfxOff: return "Idle GPU Sleep (GFXOFF):"
        case .ovDmub: return "Display Power Firmware (DMUB):"
        case .ovSubVP: return "Memory Power Saving (SubVP):"
        case .ovS3: return "S3 Deep Sleep:"
        case .ovRunPM: return "Runtime PM (BACO):"
        case .ovPat: return "Write-Combining (PAT):"
        case .ovPatNote: return "All-core write-combining is enabled by default for GPU memory performance."
        case .ovFams2Version: return "Display firmware version: %1$@"
        case .ovSafeBootRecovered: return "Safe-boot recovery completed: %1$@"
        case .ovSmuWarning: return "SMU firmware interface %1$@ is outside the verified telemetry layout (0x2e to 0x33 on Navi 44, 0x2e to 0x36 on Navi 48).%2$@ Reported clocks and sensors may be inaccurate."
        case .ovSmuRangeFailed: return " Sensor range check failed."
        case .ovWatchdogParkedSuffix: return " · Watchdog Parked"
        case .ovVideoCheckDetails: return "Check Details (%1$d)"
        case .ovRunVideoCheck: return "Run Video Check"
        case .ovHintGfxOffActive: return "GPU enters low-power sleep when idle."
        case .ovHintGfxOffRefused: return "Driver kept idle sleep off for safety on this system."
        case .ovHintGfxOffFaulted: return "Disabled after a wake issue. Turn off Idle GPU Sleep on the OpenCore page."
        case .ovHintGfxOffDisabled: return "Disabled in OpenCore settings. Re-enable it on the OpenCore page to reduce idle GPU power draw."
        case .ovHintDmubActive: return "Hardware-assisted display power management is active."
        case .ovHintDmubFallback: return "Using the VBIOS display firmware fallback."
        case .ovHintDmubDisabled: return "Disabled or using the VBIOS fallback. Re-enable it on the OpenCore page for normal power management."
        case .ovHintSubVPActive: return "Deprecated because of occasional 4K high-refresh flicker. Leave it off on the OpenCore page for daily use."
        case .ovHintSubVPNotNeeded: return "Not needed for your current displays."
        case .ovHintSubVPFallback: return "Using the standard display mode."
        case .ovHintSubVPDeprecated: return "Deprecated and off by default."
        case .ovHintS3Quarantined: return "S3 wake failed and entered quarantine. Reboot to recover, then turn off ACPI S3 Deep Sleep on the OpenCore page."
        case .ovHintS3Refused: return "Sleep was safely blocked by the driver. Turn off ACPI S3 Deep Sleep on the OpenCore page if you do not need it."
        case .ovHintS3Controlled: return "Controlled by Experimental Power Options on the OpenCore page."
        case .ovHintRunPMQuarantined: return "Runtime power management failed to wake and entered quarantine. Reboot and turn it off on the OpenCore page."
        case .ovHintRunPMWaitingAudio: return "Waiting for GPU display audio to enter low power. Requires no active displays."
        case .ovHintRunPMIdleHeadless: return "For idle headless or secondary GPUs with no active displays or audio."

        case .coolTitle: return "Cooling & Power"
        case .coolSubtitle: return "Live fan control, Zero-RPM, fan curves, and the GPU power limit."
        case .coolFanSection: return "GPU Fan Control"
        case .coolMode: return "Mode:"
        case .coolCurrentSpeed: return "Current Speed:"
        case .coolSafeRange: return "Safe Range:"
        case .coolControlSource: return "Control Source:"
        case .coolTargetSpeed: return "Target Speed:"
        case .coolApplyFanSpeed: return "Apply Fan Speed"
        case .coolRestoreAuto: return "Restore Auto"
        case .coolManualFloorNote: return "Sets a minimum fan floor; the GPU still ramps up under load."
        case .coolManualUnavailable: return "Manual fan control unavailable (%1$@)."
        case .coolPersistToggle: return "Restore fan and power settings on boot"
        case .coolPersistNote: return "Saves fan curve, Zero-RPM, fan floor, and power limit for boot and sleep/wake."
        case .coolCurvePower: return "Fan Curve & Power Limit"
        case .coolCurveLabel: return "5-Point Fan Curve (%1$d to %2$d °C, %3$d%% to %4$d%%)"
        case .coolCurvePlaceholder: return "40:25,55:35,70:55,80:75,90:100"
        case .coolApplyCurve: return "Apply Curve"
        case .coolZeroRpmLabel: return "Zero-RPM Fan Stop (%1$d to %2$d °C, stock %3$d °C)"
        case .coolEnableZeroRpm: return "Enable Zero-RPM"
        case .coolStopTemp: return "Stop: %1$d °C"
        case .coolHysteresis: return "Hysteresis: %1$d °C"
        case .coolApplyZeroRpm: return "Apply Zero-RPM"
        case .coolZeroRpmUnavailable: return "Zero-RPM control is not exposed by this GPU's firmware limits."
        case .coolPptLabel: return "Power Limit Offset (%1$d%% to +%2$d%%)"
        case .coolApplyPowerLimit: return "Apply Power Limit"
        case .coolResetPowerLimit: return "Reset Power Limit"
        case .coolPptUnavailable: return "Power limit tuning is unavailable or locked on this GPU."
        case .coolS3Reapply: return "Saved curve and power settings are re-applied after sleep (%1$d re-applies)."
        case .coolResetStock: return "Reset Fan & Power to Stock"
        case .coolSavedProfileTitle: return "Saved Fan & Power Profile"
        case .coolSavedProfileInvalid: return "Saved tuning profile is invalid and will not be applied at boot: %1$@"
        case .coolSavedBootProfileOne: return "Saved Boot Profile (1 GPU)"
        case .coolSavedBootProfileMany: return "Saved Boot Profile (%1$d GPUs)"
        case .coolNoSavedProfile: return "No saved boot tuning profile."
        case .coolApplySavedNow: return "Apply Saved Now"
        case .coolClearSavedProfile: return "Clear Saved Profile…"
        case .coolBootDaemonBlocked: return "Boot daemon blocked (symlink)"
        case .coolBootDaemonActive: return "Boot daemon active"
        case .coolBootDaemonInstalled: return "Boot daemon installed (runs at boot)"
        case .coolBootDaemonMissing: return "Boot daemon not installed"
        case .coolClearSavedTitle: return "Delete the saved fan and power profile?"
        case .coolClearSavedConfirm: return "Delete Saved Fan and Power Profile"
        case .coolClearSavedMessage: return "Deletes /Library/Application Support/Garnet/tuning-profile.json and removes the com.garnet.fan-profile boot daemon. Live driver settings remain active until reset or reboot."
        case .coolProfileEmpty: return "empty"
        case .coolRangeValue: return "%1$d%% to %2$d%%"
        case .coolPercentValue: return "%1$d%%"
        case .coolPptValue: return "%1$@%2$d%%"

        case .dispTitle: return "Display"
        case .dispSubtitle: return "Live rotation, HDR10 reference white, and connected display state."
        case .dispRotationTitle: return "Display Rotation"
        case .dispRotationNote: return "Rotates an online display through the IOKit framebuffer transform. The change applies immediately and is not saved in OpenCore."
        case .dispTargetDisplay: return "Display"
        case .dispRotation: return "Rotation"
        case .dispApplyRotation: return "Apply Rotation"
        case .dispRefreshDisplays: return "Refresh Displays"
        case .dispNoDisplays: return "No online displays found."
        case .dispDisplayLabel: return "Display %1$d%2$@ · %3$d × %4$d · %5$d°"
        case .dispMainTag: return " (main)"
        case .dispHdrTitle: return "HDR10 Reference White"
        case .dispHdrNote: return "SDR desktop brightness in HDR10. Auto (203 nits) is hardware default."
        case .dispApplyLive: return "Apply Live"
        case .dispAutoNits: return "Auto (203 nits)"
        case .dispNits: return "%1$d nits"
        case .dispBootFlagsTitle: return "Boot-Time Display Flags"
        case .dispBootFlagsNote: return "HDR10, VRR, color depth, and multi-display toggles live on the OpenCore page."
        case .dispOpenBootFlags: return "Open Boot-Time Display Flags"
        case .dispConnectedDisplays: return "Connected Displays"
        case .dispRotationApplied: return "Display %1$d set to %2$d° (observed %3$d°)."
        case .dispRotationFailed: return "Display rotation failed: %1$@"
        case .dispRotationUnconverged: return "Display %1$d reported %2$d° instead of %3$d° after 2 seconds."

        case .ocTitle: return "OpenCore & EFI"
        case .ocSubtitle: return "Mount your EFI partition, patch boot configuration, and review validation findings."
        case .ocEfiSection: return "EFI Partition"
        case .ocNoEfiPartitions: return "No EFI partitions detected."
        case .ocTargetEFI: return "Target EFI"
        case .ocUnmountEFI: return "Unmount EFI"
        case .ocMountEFI: return "Mount EFI"
        case .ocConfigReady: return "Config ready: %1$@"
        case .ocBootConfig: return "Boot Configuration"
        case .ocBarMode: return "BAR Mode"
        case .ocAmfiMode: return "AMFI Mode"
        case .ocInstallMode: return "Install Mode"
        case .ocBootKCModeNote: return "Stages Garnet kexts into your EFI so macOS runs with full SIP enabled. Requires AMFIAnchor and Lilu 1.7.2 or newer."
        case .ocAuxModeNote: return "Keeps Garnet kexts in macOS system extensions with a sealed system volume and partial SIP."
        case .ocSelfLockoutTitle: return "Install Driver Files Before Locking Full SIP"
        case .ocSelfLockoutBody: return "Your macOS graphics bundle is missing or outdated. Install it on the Install page first, or keep filesystem protection unlocked below until installation finishes."
        case .ocKeepFsUnlocked: return "Keep filesystem protection unlocked until the driver install finishes"
        case .ocSecuritySummary: return "Security: %1$@ · %2$@ · SecureBootModel kept"
        case .ocSipUnlockedTemp: return "Filesystem protection unlocked temporarily"
        case .ocFullSipEnabled: return "Full SIP enabled"
        case .ocPartialSip: return "Partial SIP (SSV sealed)"
        case .ocAmfiEnabled: return "AMFI enabled"
        case .ocAmfiDisabled: return "AMFI disabled"
        case .ocBootKCNeedsAnchorTitle: return "Full SIP (BootKC) Requires AMFIAnchor"
        case .ocBootKCNeedsAnchorBody: return "Full SIP cannot be paired with Legacy AMFI mode. Switch AMFI Mode to AMFIAnchor (with Lilu 1.7.2 or newer), or choose AuxKC mode."
        case .ocSwitchToAnchor: return "Switch to AMFIAnchor"
        case .ocApplyToMounted: return "Apply to Mounted Config"
        case .ocConfigureOpenCore: return "Configure OpenCore…"
        case .ocChooseOther: return "Choose Other…"
        case .ocRestoreOpenCore: return "Restore OpenCore…"
        case .ocUpdatedConfig: return "Updated %1$@ (%2$@, %3$@). Reboot to apply."
        case .ocModifiedFiles: return "Modified Files & Backups"
        case .ocConfigPath: return "Config: %1$@"
        case .ocBackupPath: return "Backup: %1$@"
        case .ocBaselineBackup: return "Baseline backup: %1$@"
        case .ocPciBarKext: return "PCI BAR compat kext: %1$@"
        case .ocBootKCGarnet: return "BootKC Garnet.kext: %1$@"
        case .ocBootKCHdau: return "BootKC GarnetHDAU.kext: %1$@"
        case .ocBootKCAccel: return "BootKC GarnetAccel.kext: %1$@"
        case .ocSmcKext: return "SMC sensor kext: %1$@"
        case .ocRecoveryTool: return "Recovery tool: %1$@"
        case .ocAnchorInjector: return "Trust anchor injector: %1$@"
        case .ocRestoredConfig: return "Restored %1$@"
        case .ocRestoredFromBackup: return "Restored from baseline backup: %1$@"
        case .ocStrippedInPlace: return "Removed Garnet entries in place (no baseline backup found)."
        case .ocPreRestoreBackup: return "Pre-restore backup: %1$@"
        case .ocDisabledKexts: return "Disabled because their files are missing from EFI/OC/Kexts: %1$@"
        case .ocRemovedArtifacts: return "Removed %1$d Garnet EFI files."
        case .ocWhatChanges: return "What Configure and Restore Change (and Emergency Recovery)"
        case .ocWhatChangesBootKC: return "Configure saves a one-time baseline backup (config.plist.garnet-pre-garnet), stages verified BootKC Garnet, GarnetHDAU, and GarnetAccel kexts, GarnetPCIBarCompat.kext (Full-BAR), optional SMCGarnetGPU.kext (when Lilu and VirtualSMC are enabled), GarnetRecover.efi, and GarnetAnchorInjector.kext (AMFIAnchor mode). Restore removes Garnet kexts without touching Lilu or AMFIAnchor, then restores your baseline backup or strips Garnet entries."
        case .ocWhatChangesAux: return "Configure saves a one-time baseline backup (config.plist.garnet-pre-garnet), installs GarnetPCIBarCompat.kext (Full-BAR), optional SMCGarnetGPU.kext (when Lilu and VirtualSMC are enabled), GarnetRecover.efi, and GarnetAnchorInjector.kext (AMFIAnchor mode). Restore reverts to your baseline backup or strips Garnet entries."
        case .ocWatchdogNote: return "Boot watchdog: after two incomplete boots in a row, Garnet pauses GPU acceleration on the third boot so macOS reaches a safe desktop. Reset it on the Diagnostics page or run sudo garnetctl watchdog reset, then reboot."
        case .ocRecoveryToolNote: return "OpenCore recovery tool: pick GarnetRecover.efi [2] Safe Boot & Uninstall Garnet in the OpenCore boot picker to restore your validated pre-Garnet config backup on the booted EFI."
        case .ocValidationMatches: return "Config matches %1$@ (%2$@)"
        case .ocValidationIssues: return "%1$d errors, %2$d warnings found"
        case .ocPassedChecks: return "Passed Checks (%1$d)"
        case .ocBootDisplayFlags: return "Boot-Time Display Flags"
        case .ocBootDisplayFlagsNote: return "These options rewrite display boot arguments in your OpenCore config.plist and need a reboot. Live rotation and HDR reference white are on the Display page."
        case .ocHdrEnabled: return "HDR10 & 10-bit Color"
        case .ocHdrEnabledNote: return "Enables 10-bit HDR10 output and the macOS High Dynamic Range toggle in System Settings."
        case .ocHdrRefWhiteDefault: return "HDR SDR Reference White (boot default)"
        case .ocMultiDisplay: return "Automatic Multi-Display (DP & HDMI)"
        case .ocMultiDisplayNote: return "Supports up to 4 displays with independent refresh rates, HiDPI, and HDR. Saves to config.plist immediately; reboot to apply."
        case .ocMultiDisplayResult: return "Reboot required. Multi-Display is now %1$@ in %2$@."
        case .ocCleanedBootArgs: return "Cleaned old boot-args: %1$@"
        case .ocVrr: return "Adaptive Sync (VRR)"
        case .ocVrrOff: return "Off"
        case .ocVrrStandby: return "Standby"
        case .ocVrrForce: return "Force Active"
        case .ocAdvancedDisplay: return "Advanced Display Options"
        case .ocColorDepth: return "Color Depth Cap"
        case .ocDepth8: return "8-bit (SDR)"
        case .ocDepth10: return "10-bit (Default)"
        case .ocDepth12: return "12-bit"
        case .ocHighRefreshSynth: return "High-Refresh Mode Synthesis"
        case .ocHighRefreshSynthNote: return "Adds safe high-refresh steps (120, 144, 165, and 240 Hz) within your cable bandwidth."
        case .ocHidpi: return "HiDPI Scaled Resolutions"
        case .ocHidpiNote: return "Enables Retina-style scaled resolutions on primary and secondary monitors."
        case .ocUhbr: return "DisplayPort 2.1 UHBR"
        case .ocUhbrNote: return "Allows ultra-high-bandwidth DisplayPort 2.1 link rates for 4K 240 Hz without compression."
        case .ocHdmiFrl: return "HDMI 2.1 FRL"
        case .ocHdmiFrlNote: return "Enables high-bandwidth HDMI 2.1 modes (4K 120 Hz and above) on compatible displays. Turn it off to fall back to HDMI 2.0."
        case .ocHdrSliderBridge: return "HDR10 Brightness Slider Bridge"
        case .ocHdrSliderOff: return "Off"
        case .ocHdrSliderAuto: return "Auto (Locked)"
        case .ocHdrSliderForce: return "Force in HDR10"
        case .ocHdrSliderNote: return "Auto maps the macOS brightness slider to HDR SDR reference white only when a monitor locks DDC/CI brightness in HDR10. Force bridges the slider in HDR10 even on unlocked monitors while keeping the SDR physical backlight isolated."
        case .ocSaveDisplaySettings: return "Save Display Settings"
        case .ocSaveDisplaySettingsPick: return "Save Display Settings…"
        case .ocUnsavedDisplay: return "Unsaved changes. Save Display Settings, then reboot."
        case .ocSavedToConfig: return "Saved to %1$@. Reboot to apply."
        case .ocDisplayFooter: return "Only display boot options in config.plist are updated, with a backup. Choose resolution, refresh rate, and HDR in System Settings > Displays."
        case .ocBootPowerFlags: return "Boot-Time Power Flags"
        case .ocBootPowerFlagsNote: return "These options rewrite power boot arguments in your OpenCore config.plist and need a reboot."
        case .ocGfxOff: return "Idle GPU Sleep (GFXOFF)"
        case .ocGfxOffNote: return "Lowers idle GPU temperature and power draw. On by default; turn it off if you notice wake issues."
        case .ocDmub: return "Display Power Firmware (DMUB)"
        case .ocDmubNote: return "Uses the AMD display firmware for power management. Recommended for daily use."
        case .ocS3: return "ACPI S3 Deep Sleep"
        case .ocS3Note: return "Allows macOS system sleep and wake. On by default; turn it off if your system has wake issues."
        case .ocExperimentalPower: return "Experimental Power Options"
        case .ocSubVP: return "High-Refresh Memory Saving (SubVP)"
        case .ocSubVPNote: return "May cause occasional horizontal flicker during 4K high-refresh memory clock switches. Leave it off for daily use."
        case .ocRunPM: return "Runtime Power Management (BACO)"
        case .ocRunPMNote: return "Powers down an idle headless or secondary GPU when no displays or HDMI audio streams are active."
        case .ocSavePowerSettings: return "Save Power Settings"
        case .ocSavePowerSettingsPick: return "Save Power Settings…"
        case .ocUnsavedPower: return "Unsaved changes. Save Power Settings, then reboot."
        case .ocPowerFooter: return "Only power boot options in config.plist are updated, with a backup. Reboot to apply."
        case .ocManualSetup: return "Manual Setup & Config Inspector"
        case .ocDropConfig: return "Drop config.plist here to inspect it without making changes"
        case .ocInspectReadOnly: return "Inspect Read-Only…"
        case .ocExportKext: return "Export GarnetPCIBarCompat.kext…"
        case .ocKextExportMessage: return "Choose a destination folder for GarnetPCIBarCompat.kext (for example EFI/OC/Kexts)"
        case .ocKextExported: return "Exported to %1$@"
        case .ocKextExportFailed: return "Export failed: %1$@"
        case .ocCopySnippet: return "Copy Config Snippet"
        case .ocCopiedSnippet: return "Copied snippet for %1$@ (%2$@)"
        case .ocRecoveryBootArgs: return "Recovery Boot-Arg Reference"
        case .ocPromptConfigure: return "Configure"
        case .ocPromptRestore: return "Restore"
        case .ocPromptExportHere: return "Export Here"
        case .ocPromptInspect: return "Inspect Read-Only"
        case .ocPromptUnlockProtection: return "Unlock Protection"
        case .ocPromptRelockSip: return "Re-lock Full SIP"

        case .instTitle: return "Install & Updates"
        case .instSubtitle: return "Install, upgrade, or remove the RDNA 4 graphics driver on this Mac."
        case .instReleaseBadge: return "Release %1$@ (%2$@)"
        case .instSystemCheck: return "System Check"
        case .instChecking: return "Checking this Mac..."
        case .instRecheck: return "Re-check"
        case .instCheckDetails: return "System Check Details"
        case .instComponents: return "Components: Garnet %1$@, GarnetAccel %2$@, GarnetPCIBarCompat %3$@ (%4$@, PCI IDs: %5$@)"
        case .instRecommendedMode: return "Recommended OpenCore Mode: %1$@"
        case .instRecommendedModeWarning: return "Recommended OpenCore mode: %1$@. Check BIOS Above 4G Decoding and Re-Size BAR before enabling Full-BAR."
        case .instReadyToInstall: return "Ready to install"
        case .instSipNeeded: return "SIP update needed before installing"
        case .instRequirementsNotMet: return "Requirements not met"
        case .instSummary: return "%1$d of %2$d checks passed. Recommended OpenCore mode: %3$@."
        case .instStatusReady: return "Ready"
        case .instStatusSipSetup: return "SIP Setup Needed"
        case .instStatusBlocked: return "Blocked"
        case .instSipGuideTitle: return "Adjust SIP in OpenCore Before Installing"
        case .instSipGuideBody: return "Apply your AuxKC configuration on the OpenCore page so macOS allows Garnet extensions, then reboot and return here."
        case .instOpenOpenCorePage: return "Open OpenCore Page"
        case .instSipCardTitle: return "Unlock Filesystem Protection to Make Changes"
        case .instSipCardBody: return "Full SIP keeps macOS graphics folders read-only. Unlock filesystem protection in OpenCore for one reboot to install or remove Garnet, then re-lock it when you finish."
        case .instUnlockFilesystem: return "Unlock Filesystem Protection"
        case .instUnlockFilesystemPick: return "Unlock Filesystem Protection…"
        case .instRelockTitle: return "Ready to Re-lock Full SIP"
        case .instRelockBody: return "Both the macOS driver files and your OpenCore EFI kexts match this release. Re-lock Full SIP, then reboot."
        case .instRelockButton: return "Re-lock Full SIP in OpenCore"
        case .instNextStepEFI: return "Next Step: Update Your OpenCore EFI"
        case .instNextStepEFIStale: return "Your macOS bundles are up to date, but your EFI kexts are older. Open the OpenCore page and apply your Full SIP (BootKC) configuration before rebooting."
        case .instNextStepEFIMount: return "Your macOS bundles are installed. Mount your EFI on the OpenCore page and apply your Full SIP (BootKC) configuration before rebooting."
        case .instUpdateEFINow: return "Update OpenCore EFI Now"
        case .instChannelSection: return "Release Channel & Updates"
        case .instReleaseChannel: return "Release Channel"
        case .instStable: return "Stable"
        case .instCuttingEdge: return "Cutting Edge"
        case .instStableNote: return "Signed release builds for daily use."
        case .instCuttingEdgeNote: return "Pre-release builds with experimental changes."
        case .instInstalledLabel: return "Installed:"
        case .instBundledLabel: return "Bundled:"
        case .instLatestKnown: return "Latest Known:"
        case .instLastChecked: return "Last Checked:"
        case .instCheckForUpdates: return "Check for Updates"
        case .instOpenReleasePage: return "Open Release Page"
        case .instBundledTransition: return "Bundled payload vs installed: %1$@"
        case .instInstallUpgrade: return "Install & Upgrade"
        case .instBeforeMacOSUpdate: return "Before macOS Updates"
        case .instBeforeUpdateBootKC: return "Switch to 256 MiB Small-BAR in OpenCore and keep GarnetRecover.efi ready before updating macOS."
        case .instBeforeUpdateAux: return "Disable Garnet (garnet=0) and switch to 256 MiB Small-BAR, or restore your OpenCore backup, before updating macOS."
        case .instVulkanToggle: return "Install Vulkan driver (RADV)"
        case .instVulkanNote: return "Installs native RADV Vulkan and the radv-app helper."
        case .instNavi48Toggle: return "Enable experimental Navi 48 support"
        case .instAmfiWarning: return "Configure OpenCore before rebooting so macOS can trust Garnet's graphics bundle."
        case .instInstallMismatchBootKC: return "Loaded kext version mismatch (%1$@). Apply your Full SIP (BootKC) configuration on the OpenCore page and reboot."
        case .instInstallMismatchAux: return "Loaded kext version mismatch (%1$@). Run Install or Upgrade below and reboot."
        case .instPreviewChanges: return "Preview Changes"
        case .instInstallOrUpgrade: return "Install or Upgrade…"
        case .instUninstallSection: return "Uninstall"
        case .instUninstallNoteBootKC: return "Removes Garnet files and firmware from macOS. Run Restore OpenCore before rebooting."
        case .instUninstallNoteAux: return "Removes Garnet files and rebuilds AuxKC. Run Restore OpenCore before rebooting."
        case .instRemoveDenylist: return "Also remove the saved app denylist"
        case .instPreviewUninstall: return "Preview Uninstall"
        case .instUninstallAction: return "Uninstall Garnet…"
        case .instUninstallTitleBootKC: return "Uninstall Garnet from this Mac?"
        case .instUninstallTitleAux: return "Uninstall Garnet and rebuild the extension cache?"
        case .instUninstallMessageBootKC: return "This removes Garnet bundles and firmware from macOS. Use Restore OpenCore on the OpenCore page to remove BootKC kexts from your EFI before rebooting."
        case .instUninstallMessageAux: return "This removes Garnet components from macOS and rebuilds AuxKC. Use Restore OpenCore on the OpenCore page to revert your OpenCore config before rebooting."
        case .instAmfiAlertTitle: return "OpenCore Trust Anchor Is Not Active Yet"
        case .instAmfiAlertBody: return "Neither AMFIAnchor nor legacy amfi=0x80 is active yet. Configure OpenCore before rebooting, or macOS will reject Garnet's graphics bundle and boot to a grey screen with only a cursor."
        case .instAmfiInstallAnyway: return "Install Anyway"
        case .instPostBootKCTitle: return "Update OpenCore EFI Before Rebooting"
        case .instPostBootKCBody: return "macOS driver files are now installed, but your OpenCore EFI still has older BootKC kexts. Do not reboot yet. Update your OpenCore EFI first so macOS boots with matching kernel extensions and graphics acceleration."
        case .instLater: return "Later"
        case .instActivityLog: return "Activity Log"
        case .instNoActions: return "No actions run yet."
        case .instMediaSection: return "AV1 & VP9 Hardware Video"
        case .mediaTitleEnabled: return "AV1 and VP9 Hardware Video Enabled"
        case .mediaTitleDisabled: return "Garnet Video Decoder Is Turned Off"
        case .mediaTitleApprove: return "Approve Garnet Video Decoder in System Settings"
        case .mediaTitleRegister: return "Register Garnet Video Decoder"
        case .mediaTitleNotIncluded: return "Video Decoder Extension Not Included"
        case .mediaBodyEnabled: return "AV1 and VP9 hardware video decoding is active across macOS."
        case .mediaBodyApprove: return "macOS requires a one-time approval for third-party video decoders. Open Login Items & Extensions and turn on Garnet Video Decoder."
        case .mediaBodyRegister: return "Copy Garnet.app to /Applications, click Register Extension, then turn on Garnet Video Decoder in Login Items & Extensions."
        case .mediaBodyNotIncluded: return "This build of Garnet.app does not include the AV1 and VP9 MediaExtension."
        case .mediaMoveApp: return "Move Garnet.app into /Applications so AV1 and VP9 hardware video stays available after ejecting the disk image."
        case .mediaOpenSettings: return "Open Login Items & Extensions…"
        case .mediaRegister: return "Register Extension"
        case .mediaRegistering: return "Registering Garnet Video Decoder with macOS..."

        case .migSection: return "Pure BootKC Guided Migration"
        case .migIntro: return "Three reboot-verified steps from legacy AuxKC to Full SIP BootKC."
        case .migStateNotStarted: return "Not Started"
        case .migStateStaged: return "Step 1 Done (Reboot Pending)"
        case .migStatePurged: return "Step 2 Done (Reboot Pending)"
        case .migStateCompleted: return "Pure BootKC Complete"
        case .migDarwinNotice: return "Darwin 24 / macOS 15 Notice"
        case .migStateFileError: return "Migration state file error: %1$@"
        case .migNextAction: return "Next Action:"
        case .migBootKCLateBind: return "BootKC Late-Bind:"
        case .migAccel: return "GarnetAccel:"
        case .migTier: return "Garnet Tier:"
        case .migLegacyAuxKC: return "Legacy AuxKC:"
        case .migLiveSIP: return "Live SIP:"
        case .migESPRecovery: return "ESP Recovery:"
        case .migPresentPathsOne: return "Present (1 path)"
        case .migPresentPathsMany: return "Present (%1$d paths)"
        case .migClean: return "Clean"
        case .migFsUnlocked: return "%1$@ (FS unlocked)"
        case .migFsLocked: return "%1$@ (FS locked)"
        case .migESPReady: return "Ready (GarnetRecover + rollback slot)"
        case .migESPPresent: return "GarnetRecover present (backup created on Step 1)"
        case .migESPPreparedOnStepOne: return "Prepared automatically on Step 1"
        case .migESPMountToInspect: return "Mount EFI to inspect"
        case .migStepOneTitle: return "Step 1: Stage BootKC kexts and the ESP rollback backup"
        case .migStepTwoTitle: return "Step 2: Verify BootKC is armed and purge legacy AuxKC"
        case .migStepThreeTitle: return "Step 3: Tighten Full SIP (0x00000000)"
        case .migPreview: return "Preview"
        case .migRunStepOne: return "Run Step 1"
        case .migRunStepTwo: return "Run Step 2"
        case .migRunStepThree: return "Run Step 3"
        case .migReset: return "Reset Migration State…"
        case .migResetTitle: return "Reset the saved BootKC migration state?"
        case .migResetConfirm: return "Reset Migration State"
        case .migResetMessage: return "Clears the saved migration checkpoint so you can restart the guided migration cleanly. Your OpenCore EFI and installed kexts are not modified."
        case .migRollbackDetails: return "Rollback & Migration Details"
        case .migStateFile: return "State file: %1$@"
        case .migTargetConfig: return "Target config: %1$@"
        case .migTargetNotMounted: return "Not mounted (you will be prompted to pick config.plist)"
        case .migUnavailable: return "BootKC migration status unavailable."
        case .migPromptPreviewStepOne: return "Preview Step 1"
        case .migPromptPreviewStepThree: return "Preview Step 3"
        case .migPromptStage: return "Stage BootKC"
        case .migPromptTighten: return "Tighten Full SIP"
        case .migStepOneDryRun: return "BootKC Migration Step 1 Preview"
        case .migStepTwoDryRun: return "BootKC Migration Step 2 Preview"
        case .migStepThreeDryRun: return "BootKC Migration Step 3 Preview"

        case .diagTitle: return "Diagnostics & Recovery"
        case .diagSubtitle: return "Boot watchdog, extension-cache recovery, and sanitized diagnostic export."
        case .diagWatchdogSection: return "Boot Watchdog"
        case .diagWatchdogState: return "State:"
        case .diagWatchdogFailCount: return "Failed Boot Count:"
        case .diagWatchdogHealthy: return "Healthy"
        case .diagWatchdogArmed: return "Armed"
        case .diagWatchdogParked: return "Parked (GPU acceleration paused)"
        case .diagWatchdogBypassed: return "Bypassed"
        case .diagResetWatchdog: return "Reset Boot Watchdog"
        case .diagResetWatchdogNote: return "Clears the failed-boot count and re-enables GPU acceleration on the next reboot."
        case .diagParkedTitle: return "Garnet is paused to prevent a boot loop"
        case .diagParkedBody: return "GPU acceleration paused after %1$d incomplete boots. macOS is running on safe display output."
        case .diagParkedReset: return "Reset Watchdog & Re-enable"
        case .diagExportSection: return "Export Diagnostics"
        case .diagExportNote: return "Saves logs, display info, and status with personal paths and hardware IDs scrubbed."
        case .diagExportDesktop: return "Export to Desktop"
        case .diagSaveAs: return "Save As…"
        case .diagAuxKCSection: return "AuxKC Recovery"
        case .diagAuxKCNote: return "Rebuilds the AuxKC extension cache after a macOS update without touching EFI."
        case .diagCheckLayout: return "Check Layout"
        case .diagRebuildAux: return "Rebuild AuxKC…"
        case .diagActivityLog: return "Activity Log"

        case .appsTitle: return "Apps & Metal"
        case .appsSubtitle: return "Per-app rendering overrides, Metal exclusion, and shader cache."
        case .appsAddApp: return "Add Application"
        case .appsAddAppNote: return "Apps use synchronous rendering by default. Overrides apply when you launch them from here or with garnetctl launch."
        case .appsDropMessage: return "Drop an app here or choose one to customize"
        case .appsBundleField: return "Bundle ID or executable name (for example com.example.Game)"
        case .appsAddAppButton: return "Add App"
        case .appsProfiles: return "App Profiles"
        case .appsNoProfiles: return "No app profiles yet."
        case .appsLaunch: return "Launch"
        case .appsDeleteProfile: return "Delete"
        case .appsAsyncPso: return "Async PSO (Graphics Only)"
        case .appsAsyncPsoNote: return "Reduces shader stutter in games. Compute, CoreML, and MPS workloads stay synchronous."
        case .appsAfmf: return "AFMF Frame Generation"
        case .appsAdaptiveGuard: return "Adaptive Guard"
        case .appsAfmfNote: return "Generates interpolated frames for smoother motion. Adaptive Guard pauses interpolation on scene cuts, fast pans, and low frame rates."
        case .appsGameMode: return "Game Mode"
        case .appsFrameRateCap: return "Frame Rate Cap"
        case .appsUnlimited: return "Unlimited"
        case .appsFpsOption: return "%1$d FPS"
        case .appsGameModeNote: return "Game Mode prioritizes low-latency frame pacing. Frame Rate Cap limits Metal presentation to hold steady frame times."
        case .appsTroubleshooting: return "Troubleshooting Overrides"
        case .appsDisableAsyncPrewarm: return "Disable Async Prewarm"
        case .appsDisableGpl: return "Disable Fast Graphics Pipeline Linking"
        case .appsDisableDiskCache: return "Disable Disk Shader Cache"
        case .appsDeleteTitle: return "Delete the app profile for %1$@?"
        case .appsDeleteMessage: return "This deletes the saved profile for %1$@ (%2$@) and removes its Async PSO, AFMF, frame rate cap, and Game Mode settings."
        case .appsDenylist: return "Metal App Denylist"
        case .appsDenylistNote: return "Exclude apps with crashes or glitches from Garnet Metal (WindowServer is exempt)."
        case .appsDenylistDrop: return "Drop an app here or choose one to exclude from Garnet Metal"
        case .appsExcludeApp: return "Exclude App"
        case .appsProcessField: return "Process name (for example AdobeIllustrator)"
        case .appsAddProcess: return "Add Process"
        case .appsClearAll: return "Clear All…"
        case .appsNoExcluded: return "No apps excluded."
        case .appsRemoveEntry: return "Remove Entry"
        case .appsClearDenylistTitleOne: return "Remove the excluded app?"
        case .appsClearDenylistTitleMany: return "Remove all %1$d excluded apps?"
        case .appsClearDenylistConfirm: return "Clear Metal Denylist"

        case .cacheSection: return "Shader Cache"
        case .cacheNote: return "Manages Garnet's user shader caches only. Sandboxed app containers are never touched."
        case .cacheSize: return "Cache Size:"
        case .cacheBudget: return "Budget:"
        case .cacheBudgetValue: return "%1$@ (%2$d-day limit)"
        case .cacheReclaimable: return "Reclaimable:"
        case .cacheFreeDisk: return "Free Disk:"
        case .cacheLowDisk: return "%1$@ (Low Disk)"
        case .cacheAutoCleanup: return "Auto Cleanup:"
        case .cacheAutoToggle: return "Clean old caches automatically"
        case .cacheAutoNote: return "Runs once a day in the background with low disk priority."
        case .cacheRemoveOld: return "Remove Old Caches"
        case .cacheClearActive: return "Clear Active Cache…"
        case .cacheChecking: return "Checking shader caches..."
        case .cacheUnavailable: return "Cache status unavailable."
        case .cacheClearTitle: return "Clear active Garnet shader caches?"
        case .cacheClearConfirm: return "Clear Active Shader Cache"
        case .cacheClearMessage: return "Running apps stay safe and rebuild shaders the next time they open. Sandboxed app containers are not affected."
        case .cacheJanitorBlocked: return "Blocked (agent file is a symlink)"
        case .cacheJanitorActive: return "Active (runs every 24 hours)"
        case .cacheJanitorInstalled: return "Installed (not running)"
        case .cacheJanitorOff: return "Off"

        case .vkTitle: return "Vulkan & OpenGL"
        case .vkSubtitle: return "Native RADV Vulkan and Zink OpenGL 4.6 routing without modifying apps."
        case .vkTabVulkan: return "Vulkan"
        case .vkTabOpenGL: return "OpenGL 4.6"
        case .vkTabWine: return "CrossOver & Wine"
        case .vkSteamRestart: return "Restart Steam to Apply"
        case .vkRoutingSection: return "Vulkan Routing"
        case .vkRouteToggle: return "Route Vulkan apps through Garnet"
        case .vkRouteNote: return "Directs compatible macOS apps to Garnet's native Vulkan driver without changing app bundles or code signatures."
        case .vkRuntimeDetails: return "Runtime Details"
        case .vkPresentationSection: return "Vulkan Presentation"
        case .vkPresentMode: return "Present Mode"
        case .vkApplyPresentMode: return "Apply Present Mode"
        case .vkExperimentalNote: return "Requires Full-BAR and at least 512 MiB of free VRAM. Switch back to Auto or Metal Blit if you see screen-capture issues or frame drops."
        case .vkOptOutSection: return "MoltenVK Opt-Out"
        case .vkOptOutNote: return "Apps on this list skip native RADV and use their bundled MoltenVK instead."
        case .vkOptOutDrop: return "Drop an app here or choose one to use MoltenVK"
        case .vkOptOutField: return "Bundle ID, app path, or executable name"
        case .vkAddOptOut: return "Add Opt-Out"
        case .vkNoOptOut: return "None."
        case .vkRemoveOptOut: return "Remove Opt-Out"
        case .vkInstalledAppsSection: return "Installed Vulkan Apps"
        case .vkScanApps: return "Scan Installed Apps"
        case .vkNoAppsFound: return "No Vulkan games or emulators found in the scanned locations."
        case .vkScanNote: return "Scans Steam libraries and emulators read-only to see how they load Vulkan, without changing any app."
        case .vkUseMoltenVK: return "Use MoltenVK"
        case .vkUsingMoltenVK: return "Using MoltenVK"

        case .glEnable: return "Enable OpenGL 4.6 (Zink)"
        case .glRoutingMode: return "Routing Mode"
        case .glWhitelistMode: return "Allowlist (Recommended)"
        case .glDenylistMode: return "Denylist (All Except Fallback)"
        case .glWhitelistNote: return "Only Minecraft, Blender, and listed apps use Zink OpenGL 4.6."
        case .glDenylistNote: return "All OpenGL apps use Zink unless listed under OpenGL 4.1 Fallback."
        case .glLwjgl: return "Auto-configure Minecraft (LWJGL 3)"
        case .glLwjglNote: return "Enables OpenGL 4.6 for shaders and mods (Sodium, Iris, Distant Horizons)."
        case .glCopyJvmArgs: return "Copy Minecraft JVM Args"
        case .glRunCheck: return "Run OpenGL Check"
        case .glVersion: return "Version: %1$@"
        case .glRenderer: return "Renderer: %1$@"
        case .glComputeResult: return "Compute shader: %1$@ · SSBO readback: %2$@"
        case .glRuntimeDetails: return "OpenGL Runtime Details"
        case .glModeCaption: return "Mode: %1$@ · LaunchAgent: %2$@ · GARNET_GL_ZINK: %3$@ · LWJGL tokens: %4$@"
        case .glJvmArguments: return "Minecraft JVM Arguments"
        case .glAllowlistSection: return "OpenGL 4.6 Allowlist"
        case .glAllowlistNote: return "Apps on this list use Zink OpenGL 4.6 while Allowlist mode is active. Built-in defaults stay active automatically."
        case .glAllowlistDrop: return "Drop an app here or choose one to use Zink OpenGL 4.6"
        case .glDenylistDrop: return "Drop an app here or choose one to use Apple OpenGL 4.1"
        case .glAllowlistField: return "Bundle ID, app path, or executable name"
        case .glAddAllowlist: return "Add to Allowlist"
        case .glNoAllowlist: return "No apps on the OpenGL 4.6 allowlist."
        case .glRemove: return "Remove"
        case .glFallbackSection: return "OpenGL 4.1 Fallback"
        case .glFallbackNote: return "Apps on this list skip Zink OpenGL 4.6 and use Apple's built-in OpenGL 4.1 instead."
        case .glAddFallback: return "Add Fallback"
        case .glRemoveFallback: return "Remove Fallback"
        case .glNoFallback: return "No apps on the OpenGL fallback list."

        case .wineSection: return "CrossOver & Wine Bottles"
        case .wineNoBottles: return "No CrossOver, Sikarugir, Kegworks, or Whisky bottles found."
        case .wineEnableDirect: return "Enable Direct RADV"
        case .wineUndoOverride: return "Undo Override"
        case .wineWindowsGL: return "Enable Windows OpenGL 4.6 (Zink)"

        case .fxTitle: return "MetalFX"
        case .fxSubtitle: return "Upscaling and frame generation backends, per-app overrides, and external plugins."
        case .fxGlobalSection: return "Global Defaults"
        case .fxUpscaler: return "MetalFX Upscaler"
        case .fxFrameGeneration: return "Frame Generation"
        case .fxExternalPlugin: return "External Plugin"
        case .fxAppliesNote: return "Applies automatically to standalone apps, Steam, and CrossOver without admin access. Sandboxed Mac App Store apps stay on Auto."
        case .fxOverridesSection: return "Per-App Overrides"
        case .fxKeyField: return "Bundle ID or executable name (for example com.example.game)"
        case .fxSaveOverride: return "Save Override"
        case .fxOverridePlugin: return "Override Plugin"
        case .fxUseGlobalFirst: return "Use Global / First Installed"
        case .fxNoOverrides: return "No per-app overrides."
        case .fxUpscalerSummary: return "Upscaler: %1$@ · FrameGen: %2$@%3$@"
        case .fxRemoveOverride: return "Remove Override"
        case .fxPluginsSection: return "External Plugins"
        case .fxPluginDrop: return "Drop a .garnetfx plugin or .dylib here to verify and install"
        case .fxImportPlugin: return "Import Plugin…"
        case .fxNoPlugins: return "No external plugins installed (FSR 3.1 and frame generation are built in)."
        case .fxQuarantined: return "Quarantined"
        case .fxPluginVerified: return "Plugin verified."
        case .fxPluginCheckFailed: return "Check failed: %1$@"
        case .fxSigningDetails: return "Signing & Hash Details"
        case .fxPluginId: return "Plugin ID: %1$@"
        case .fxPluginSha: return "SHA-256: %1$@"
        case .fxPluginSigning: return "Signing: %1$@"
        case .fxPluginFeatures: return "Required host features: 0x%1$@"
        case .fxCheckPlugin: return "Check Plugin"
        case .fxRemovePlugin: return "Remove Plugin"
        case .fxTrustTitle: return "Trust Downloaded Plugin?"
        case .fxTrustBody: return "macOS blocks newly downloaded plugins until you approve them. Garnet never removes quarantine automatically."
        case .fxTrustSource: return "Source: %1$@"
        case .fxTrustIdentity: return "Signing Identity: %1$@"
        case .fxTrustCompatibility: return "Compatibility: %1$@"
        case .fxTrustBinary: return "Binary: %1$@"
        case .fxTrustNote: return "Trusting this plugin copies it into your Garnet Plugins folder and clears quarantine on the installed copy only."
        case .fxTrustInstall: return "Trust and Install Plugin"
        case .fxPickMessage: return "Select a .garnetfx plugin bundle or bare .dylib library"
        case .fxPickPrompt: return "Import"

        case .actInstallDryRun: return "Install Preview"
        case .actInstallUpgrade: return "Install or Upgrade Driver"
        case .actUninstallDryRun: return "Uninstall Preview"
        case .actUninstall: return "Uninstall Garnet"
        case .actRebuildAuxDryRun: return "Rebuild AuxKC Preview"
        case .actRebuildAux: return "Rebuild AuxKC"
        case .actDenylistAddApp: return "Add App to Metal Denylist"
        case .actDenylistAddProcess: return "Add Process to Metal Denylist"
        case .actDenylistRemove: return "Remove Metal Denylist Entry"
        case .actDenylistClear: return "Clear Metal Denylist"
        case .actVulkanEnable: return "Enable Native Vulkan Routing"
        case .actVulkanDisable: return "Disable Native Vulkan Routing"
        case .actHdrLive: return "Apply HDR Reference White"
        case .actResetWatchdog: return "Reset Boot Watchdog"
        case .actMigrationReset: return "Reset BootKC Migration State"
        case .actFanSpeed: return "Set Fan Speed (%1$d%%)"
        case .actFanRestoreAuto: return "Restore Automatic Fan Control"
        case .actFanCurve: return "Apply 5-Point Fan Curve"
        case .actZeroRpm: return "Set Zero-RPM (%1$@)"
        case .actPptLimit: return "Set Power Limit (%1$@%2$d%%)"
        case .actPptReset: return "Reset Power Limit"
        case .actResetStock: return "Reset Fan and Power to Stock"
        case .actApplySavedTuning: return "Apply Saved Fan and Power Profile"
        case .actClearSavedTuning: return "Delete Saved Fan and Power Profile"
        case .actRotateDisplay: return "Rotate Display"
        case .msgBundledCLIMissing: return "Bundled garnetctl executable not found."
        case .msgPayloadMissing: return "Embedded driver payload not found in the application bundle."
        case .msgNavi48AckRequired: return "Experimental Navi 48 support must be enabled before installing."
        case .msgEfiInvalid: return "Invalid EFI partition identifier: %1$@"
        case .msgEfiMounting: return "Mounting %1$@..."
        case .msgEfiUnmounting: return "Unmounting %1$@..."
        case .msgEfiMountedWithConfig: return "Mounted %1$@. Found %2$@."
        case .msgEfiMountedNoConfig: return "Mounted %1$@, no OpenCore config.plist found."
        case .msgEfiUnmounted: return "Unmounted %1$@"
        case .msgCacheScanFailed: return "Cache status scan failed: %1$@"

        case .msgEfiActionFailed: return "%1$@ %2$@ failed (exit %3$d)"
        case .msgVulkanWSIFailed: return "Failed to update the present mode: %1$@"
        case .msgVulkanOptOutAdded: return "Added %1$@ to the MoltenVK opt-out list."
        case .msgVulkanOptOutAddFailed: return "Failed to add the MoltenVK opt-out: %1$@"
        case .msgVulkanOptOutRemoved: return "Removed %1$@ from the MoltenVK opt-out list (%2$d entries removed)."
        case .msgVulkanOptOutRemoveFailed: return "Failed to remove the MoltenVK opt-out. System entries may need sudo garnetctl vulkan deny remove: %1$@"
        case .msgVulkanScanResult: return "Vulkan read-only scan found %1$d apps and %2$d bottles."
        case .msgBottleEnableFailed: return "Failed to enable direct RADV for %1$@: %2$@"
        case .msgBottleOpenGLFailed: return "Failed to update OpenGL 4.6 for %1$@: %2$@"
        case .msgBottleUndoFailed: return "Failed to undo the override for %1$@: %2$@"
        case .msgOpenGLGlobalLWJGLFailed: return "Failed to update the global LWJGL 3 setting: %1$@"
        case .msgOpenGLModeWhitelist: return "OpenGL 4.6 Zink is in Allowlist mode (only listed apps use Zink)."
        case .msgOpenGLModeDenylist: return "OpenGL 4.6 Zink is in Denylist mode (every OpenGL app uses Zink unless it opts out)."
        case .msgOpenGLModeFailed: return "Failed to update the OpenGL routing mode: %1$@"
        case .msgOpenGLAllowAdded: return "Added %1$@ to the OpenGL 4.6 Zink allowlist."
        case .msgOpenGLAllowAddFailed: return "Failed to add the OpenGL allowlist entry: %1$@"
        case .msgOpenGLAllowRemoved: return "Removed %1$@ from the OpenGL 4.6 Zink allowlist (%2$d entries removed)."
        case .msgOpenGLAllowRemoveFailed: return "Failed to remove the OpenGL allowlist entry. System entries may need sudo garnetctl opengl allow remove: %1$@"
        case .msgOpenGLFallbackAdded: return "Added %1$@ to the OpenGL 4.1 fallback list."
        case .msgOpenGLFallbackAddFailed: return "Failed to add the OpenGL fallback entry: %1$@"
        case .msgOpenGLFallbackRemoved: return "Removed %1$@ from the OpenGL 4.1 fallback list (%2$d entries removed)."
        case .msgOpenGLFallbackRemoveFailed: return "Failed to remove the OpenGL fallback entry. System entries may need sudo garnetctl opengl deny remove: %1$@"
        case .msgOpenGLCopiedJvmArgs: return "Copied the Minecraft / LWJGL 3 JVM arguments to the clipboard."
        case .msgDefaultSettings: return "default settings"
        case .msgAppProfileSaved: return "Saved the profile for %1$@ (%2$@)."
        case .msgAppProfileSaveFailed: return "Failed to save the app profile: %1$@"
        case .msgAppProfileUpdated: return "Updated %1$@: %2$@"
        case .msgAppProfileUpdateFailed: return "Failed to update the app profile: %1$@"
        case .msgAppProfileDeleted: return "Deleted the profile for %1$@."
        case .msgAppProfileDeleteFailed: return "Failed to delete the app profile: %1$@"
        case .msgAppProfileLaunchFailed: return "Failed to launch %1$@: %2$@"
        case .msgAppProfileLaunched: return "Launched %1$@ (%2$@)."
        case .msgAppProfileLaunchMissing: return "Cannot locate %1$@ (.app bundle or executable). Add the .app bundle again to launch it."
        case .msgOCInspectFailed: return "Failed to inspect the plist read-only: %1$@"
        case .msgSIPUpdateFailed: return "Failed to update the OpenCore SIP setting: %1$@"
        case .msgOCConfigureFailed: return "Failed to configure OpenCore: %1$@"
        case .msgPowerSaveFailed: return "Failed to save the power settings: %1$@"
        case .msgDisplaySaveFailed: return "Failed to save the display settings: %1$@"
        case .msgHdrLiveApplied: return "Applied %1$@ to the active HDR10 displays."
        case .msgOCRestoreFailed: return "Failed to restore OpenCore: %1$@"
        case .msgMultiDisplayFailed: return "Failed to update the multi-display setting: %1$@"
        case .msgCacheJanitorFailed: return "Cache cleanup update failed: %1$@"
        case .msgCachePruning: return "Removing old shader caches..."
        case .msgCachePruneFailed: return "Cache prune failed: %1$@"
        case .msgCacheClearing: return "Clearing active shader caches..."
        case .msgCacheClearFailed: return "Cache clear failed: %1$@"
        case .msgCollectingDiagnostics: return "Collecting diagnostics..."
        case .msgDiagnosticsSaved: return "Saved to %1$@"
        case .msgDiagnosticsFailed: return "Export failed: %1$@"
        case .msgChannelSet: return "Release channel set to %1$@ (%2$@)."
        case .msgChannelSaveFailed: return "Failed to save the release channel: %1$@"
        case .msgCheckingChannel: return "Checking the %1$@ channel for updates..."
        case .msgUpdateCheckFailed: return "Update check failed: %1$@"
        case .msgMigrationPayloadMissing: return "The embedded driver payload is missing, so BootKC artifacts cannot be verified."
        case .msgMigrationResetting: return "Resetting the BootKC migration state..."
        case .msgMigrationResetDone: return "Migration state reset to not started."
        case .msgMigPreviewStage: return "Previewing Step 1 (stage BootKC kexts)..."
        case .msgMigRunStage: return "Running Step 1 (stage BootKC kexts)..."
        case .msgMigStagePreviewPassed: return "Step 1 preview passed. Review the activity log, then run Step 1 to stage the BootKC kexts."
        case .msgMigStageDone: return "Step 1 complete. Reboot now, then run Step 2 to verify BootKC is armed and purge legacy AuxKC."
        case .msgMigStageFailed: return "Step 1 failed (exit %1$d)."
        case .msgMigPreviewPurge: return "Previewing Step 2 (purge legacy AuxKC)..."
        case .msgMigRunPurge: return "Running Step 2 (purge legacy AuxKC)..."
        case .msgMigPurgePreviewPassed: return "Step 2 preview passed. BootKC is armed and ready to purge legacy AuxKC."
        case .msgMigPurgeDone: return "Step 2 complete. Reboot now to confirm Garnet,Tier=full before Step 3."
        case .msgMigPurgeFailed: return "Step 2 failed (exit %1$d)."
        case .msgMigPreviewTighten: return "Previewing Step 3 (tighten Full SIP)..."
        case .msgMigRunTighten: return "Running Step 3 (tighten Full SIP)..."
        case .msgMigTightenPreviewPassed: return "Step 3 preview passed. Ready to tighten csr-active-config to 0x00000000."
        case .msgMigTightenDone: return "Step 3 complete. Full SIP (0x00000000) is configured. Reboot to finish the Pure BootKC migration."
        case .msgMigTightenFailed: return "Step 3 failed (exit %1$d)."
        case .fxMsgSavedDefaults: return "Saved the global MetalFX and frame generation defaults."
        case .fxMsgEnterKey: return "Enter a bundle ID or executable name."
        case .fxMsgOverrideSaved: return "Saved the MetalFX override for %1$@."
        case .fxMsgOverrideRemoved: return "Removed the MetalFX override for %1$@."
        case .fxMsgInstalled: return "Installed plugin %1$@."
        case .fxMsgImportFailed: return "Plugin import failed: %1$@"
        case .fxMsgTrustedInstalled: return "Trusted and installed plugin %1$@."
        case .fxMsgTrustedFailed: return "Trusted install failed: %1$@"
        case .fxMsgCLIMissing: return "Bundled garnetctl not found, so the plugin cannot be checked."
        case .fxMsgVerified: return "Verified %1$@ v%2$@."
        case .fxMsgCheckFailed: return "Check failed for %1$@: %2$@"
        case .fxMsgRemoved: return "Removed plugin %1$@."
        case .fxMsgRemoveFailed: return "Failed to remove plugin %1$@: %2$@"
        case .fxMsgSaveFailed: return "Failed to save the MetalFX settings: %1$@"

        case .actOpenGLEnable: return "Enable OpenGL 4.6 Zink Runtime"
        case .actOpenGLDisable: return "Disable OpenGL 4.6 Zink Runtime"
        case .actVideoSelfcheckStart: return "Starting the hardware video selfcheck..."
        case .migStepOneRun: return "BootKC Migration Step 1 (Stage)"
        case .migStepTwoRun: return "BootKC Migration Step 2 (Purge Legacy)"
        case .migStepThreeRun: return "BootKC Migration Step 3 (Tighten Full SIP)"
        case .msgMigResetFailed: return "Reset failed (exit %1$d)."
        case .msgCacheJanitorEnabling: return "Enabling automatic cache cleanup..."
        case .msgCacheJanitorDisabling: return "Disabling automatic cache cleanup..."
        case .msgPowerBootArgsUpdated: return "Updated the power boot arguments in %1$@ (backup: %2$@). Reboot required."
        case .msgDisplayBootArgsUpdated: return "Updated the display boot arguments in %1$@ (backup: %2$@). Reboot required."
        case .msgMultiDisplayUpdated: return "Multi-Display (DP / HDMI) turned %1$@ in %2$@. Reboot required."
        case .msgDiagnosticsExported: return "Exported the diagnostics bundle to %1$@"
        case .msgDiagnosticsExportFailed: return "Diagnostics export failed: %1$@"
        case .msgUpdateCheckResult: return "Update check (%1$@): %2$@"
        case .msgRotatingDisplay: return "Rotating display %1$d to %2$d°..."

        case .mediaBadgeEnabled: return "Enabled"
        case .mediaBadgeDisabled: return "Disabled in System Settings"
        case .mediaBadgeNeedsApproval: return "Needs approval in System Settings"
        case .mediaBadgeNotRegistered: return "Not yet registered"
        case .mediaBadgeNotEmbedded: return "Not embedded"
        case .techSmuVerified: return "Verified"
        case .techSmuUnverified: return "Unverified"
        case .techSmuUnverifiedRange: return "Unverified (range check failed)"
        case .techPresent: return "Present"
        case .techMismatchDetail: return "Running kext (%1$@) differs from the installed macOS payload (%2$@). Update EFI/OC/Kexts or AuxKC and reboot."
        case .techLoadedParked: return "Loaded (Parked)"
        case .techCheckPass: return "PASS"
        case .techCheckWarn: return "WARN"
        case .techCheckFail: return "FAIL"
        case .techCheckSkip: return "SKIP"
        case .coolWaitingForGPU: return "Waiting for GPU fan status..."
        case .instBootKCInstallNote: return "Loads Garnet from EFI so macOS keeps Full SIP on."
        case .instAuxInstallNote: return "Installs Garnet as a system extension with partial SIP."
        case .ocRestorePickMessage: return "Select your mounted EFI folder, OC folder, or config.plist to restore from backup or strip Garnet entries"
        case .ocMultiDisplayEnablePrompt: return "Enable Multi-Display"
        case .ocMultiDisplayDisablePrompt: return "Disable Multi-Display"
        case .vkStatusActiveVersion: return "Active (Vulkan %1$@)"
        case .vkStatusInstalledOffVersion: return "Installed (Vulkan %1$@, routing off)"
        case .vkStatusActive: return "Active"
        case .vkStatusInstalledOff: return "Installed (routing off)"
        case .vkStatusMissing: return "Some Vulkan runtime components are missing. Open Runtime Details to inspect."
        case .vkWSIAutoNote: return "Uses Direct IOSurface zero-copy presentation on Full-BAR and falls back to Metal automatically."
        case .vkWSIIosurfaceNote: return "Presents directly through IOSurface zero-copy on Full-BAR."
        case .vkWSIMetalNote: return "Uses Metal blit presentation for broad compatibility."
        case .vkWSIVramShadowNote: return "Compatibility alias for Direct IOSurface presentation."
        case .techLblGarnet: return "Garnet.kext:"
        case .techLblAccel: return "GarnetAccel.kext:"
        case .techLblHdau: return "GarnetHDAU.kext:"
        case .techLblSmc: return "SMCGarnetGPU.kext:"
        case .techLblPciBar: return "GarnetPCIBarCompat:"
        case .techLblIopciUuid: return "IOPCIFamily UUID:"
        case .techLblBar0: return "BAR0 Aperture:"
        case .techLblDisplay: return "Display:"
        case .techLblIommu: return "AppleVTD / IOMMU:"
        case .techLblMultiDisplay: return "Multi-Display (DP / HDMI):"
        case .techLblInstalledPayload: return "Installed Payload:"
        case .techLblVulkanIcd: return "Vulkan ICD:"
        case .techLblRunningKext: return "Running Kext:"
        case .techLblVersionMismatch: return "Version Mismatch:"
        case .techLblVideoToolbox: return "VideoToolbox Bridge:"
        case .techLblVtLauncher: return "VT Launcher:"
        case .techLblVaDriver: return "VA-GVA Driver:"
        case .techLblThermal: return "Thermal:"
        case .techLblSmuTelemetry: return "SMU Telemetry:"
        case .techLblSmuDriverIf: return "SMU Driver IF:"
        case .techLblAmfiTrust: return "AMFI Trust Mode:"
        case .techLblAmfiAnchorStatus: return "AMFIAnchor Status:"
        case .techLblAuthenticatedRoot: return "Authenticated Root (SSV):"
        case .techLblSipPolicy: return "SIP Policy:"
        case .techLblWatchdog: return "Boot Watchdog:"
        case .techLblFailedBootCount: return "Failed Boot Count:"
        case .dispAutoShort: return "Auto (203)"
        case .techRunningBuild: return "%1$@ (build %2$d)"
        case .vkPillIcdManifest: return "ICD Manifest"
        case .vkPillMvkBridge: return "MoltenVK Bridge"
        case .vkPillSessionEnv: return "Session Env"
        case .vkApiLaunchAgent: return "Vulkan API: %1$@ · LaunchAgent: %2$@"
        case .fxPluginSummarySuffix: return " · Plugin: %1$@"
        case .msgActionFailedExit: return "%1$@ failed (exit %2$d)"
        case .msgActionSucceeded: return "%1$@ succeeded."
        }
    }
}
