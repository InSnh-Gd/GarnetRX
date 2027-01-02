// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Display machine, memory-map hooks, and snapshot-backed GarnetFramebuffer.

// ---- GarnetDisplayMachine ----

static garnetaccel::DisplayMachineLifecycleState gDmLifecycle {};

bool GarnetDisplayMachine::displayModeWillChange() {
    const uint64_t epoch = garnetaccel::dm_on_mode_will_change(&gDmLifecycle);
    if (!garnet_aux_killed() && gCtx && garnetaccel::lifecycle_enabled(gOps)) {
        gOps->notify_lifecycle(gCtx, GARNET_LIFECYCLE_MODE_WILL_CHG, epoch, 0ull);
    }
    return true;
}

bool GarnetDisplayMachine::displayModeDidChange() {
    const uint64_t epoch = garnetaccel::dm_on_mode_did_change(&gDmLifecycle);
    if (!garnet_aux_killed() && gCtx && garnetaccel::lifecycle_enabled(gOps)) {
        gOps->notify_lifecycle(gCtx, GARNET_LIFECYCLE_MODE_DID_CHG, epoch, 0ull);
    }
    return true;
}

// ---- GarnetMemoryMap ----

static bool garnet_mm_dispatch(uint32_t op, void *obj) {
    const bool ok = !garnet_aux_killed() && gOps != nullptr && gCtx != nullptr;
    const bool haveHook = ok && gOps->mm_hook != nullptr;
    const int rc = haveHook ? gOps->mm_hook(gCtx, op, obj) : -1;
    garnet_trace(GARNET_TR_MM, op, static_cast<uint64_t>(static_cast<int64_t>(rc)));
    return garnetaccel::mm_result(ok, haveHook, rc);
}

void GarnetMemoryMap::free() {
    (void)garnet_mm_dispatch(GARNET_MM_FREE, this);
    IOAccelMemoryMap::free();
}

bool GarnetMemoryMap::commitIntoGPUPageTable() {
    return garnet_mm_dispatch(GARNET_MM_COMMIT, this);
}

bool GarnetMemoryMap::releaseFromGPUPageTable() {
    return garnet_mm_dispatch(GARNET_MM_RELEASE, this);
}

bool GarnetMemoryMap::updateGPUPageTable() {
    return garnet_mm_dispatch(GARNET_MM_UPDATE, this);
}

// ---- GarnetFramebuffer ----

static const char *fb_gamma_scale_key(IOSelect attribute) {
    switch (attribute) {
    case kIOFBRedGammaScaleAttribute:   return "IOFBRedGammaScale";
    case kIOFBGreenGammaScaleAttribute: return "IOFBGreenGammaScale";
    case kIOFBBlueGammaScaleAttribute:  return "IOFBBlueGammaScale";
    default:                            return nullptr;
    }
}

static void fb_publish_gamma_properties(IOService *svc) {
    svc->setProperty(kIOFBGammaWidthKey, static_cast<uint64_t>(garnetaccel::kFbGammaWidthBits), 32);
    svc->setProperty(kIOFBGammaCountKey, static_cast<uint64_t>(garnetaccel::kFbGammaEntryCount), 32);
    svc->setProperty("IOFBGammaHeaderSize", static_cast<uint64_t>(garnetaccel::kFbGammaHeaderBytes), 32);
    svc->setProperty("IOFBRedGammaScale", static_cast<uint64_t>(garnetaccel::kFbGammaScaleOneQ16), 32);
    svc->setProperty("IOFBGreenGammaScale", static_cast<uint64_t>(garnetaccel::kFbGammaScaleOneQ16), 32);
    svc->setProperty("IOFBBlueGammaScale", static_cast<uint64_t>(garnetaccel::kFbGammaScaleOneQ16), 32);
}

static void fb_copy_dependent_properties(IOService *dst, IOService *provider) {
    if (!dst || !provider) return;
    if (OSObject *depId = provider->copyProperty("IOFBDependentID")) {
        dst->setProperty("IOFBDependentID", depId);
        depId->release();
    }
    if (OSObject *depIdx = provider->copyProperty("IOFBDependentIndex")) {
        dst->setProperty("IOFBDependentIndex", depIdx);
        depIdx->release();
    }
}

void GarnetFramebuffer::syncDisplayProperties() {
    if (!fHasModesFn || !fNub) {
        fSyncedPropsGen = fState.generation;
        return;
    }
    if (fState.online == 0u || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        fAllow30Bit = false;
        removeProperty(kIOFBTimingRangeKey);
        removeProperty(kIOFBScalerInfoKey);
        removeProperty("IOFBProbeOptions");
        removeProperty(kIOFBDetailedTimingsKey);
        removeProperty("DDC,EDID");
        fSyncedPropsGen = fState.generation;
        return;
    }
    GarnetDispCapsProps props {};
    GarnetDispModeReq req {};
    req.abi = GARNET_DISP_MODES_ABI;
    req.op = GARNET_DISP_MODE_OP_PROPS;
    req.buf = &props;
    req.bufLen = sizeof(props);
    if (fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
        fAllow30Bit = (props.allow30Bit != 0u);
        if (props.hasTimingRange != 0u) {
            if (OSData *d = OSData::withBytes(props.timingRange, sizeof(props.timingRange))) {
                setProperty(kIOFBTimingRangeKey, d);
                d->release();
            }
        } else {
            removeProperty(kIOFBTimingRangeKey);
        }
        if (props.hasScaler != 0u) {
            if (OSData *d = OSData::withBytes(props.scalerInfo, sizeof(props.scalerInfo))) {
                setProperty(kIOFBScalerInfoKey, d);
                d->release();
            }
            const uint32_t probeOpts =
                garnetaccel::fb_probe_options_for_scaler(props.hasScaler, props.scalerInfo);
            if (probeOpts != 0u) {
                setProperty("IOFBProbeOptions", static_cast<uint64_t>(probeOpts), 32);
            } else {
                removeProperty("IOFBProbeOptions");
            }
        } else {
            removeProperty(kIOFBScalerInfoKey);
            removeProperty("IOFBProbeOptions");
        }
        if (props.edidLen >= 128u && props.edidLen <= sizeof(props.edid)) {
            if (OSData *d = OSData::withBytes(props.edid, props.edidLen)) {
                setProperty("DDC,EDID", d);
                d->release();
            }
        }
    }
    fSyncedPropsGen = fState.generation;
}

bool GarnetFramebuffer::refreshState() {
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        return false;
    }
    if (!fHasStateFn) {
        return fState.online != 0u;
    }
    if (!fNub || !fOps) {
        return false;
    }
    GarnetDispState st {};
    if (fNub->callPlatformFunction(GARNET_DISP_FN_STATE, false, &st, nullptr, nullptr, nullptr) == kIOReturnSuccess &&
        st.abi == GARNET_DISP_STATE_ABI) {
        if (st.online != 0u &&
            garnetaccel::fb_snap_for_index_ops(fOps, &st.snap, fIndex) == GARNET_DSV_OK) {
            fState = st;
            fSnap = st.snap;
        } else {
            fState = st;
            fState.online = 0u;
            bzero(&fSnap, sizeof(fSnap));
        }
        if (fHasModesFn && fState.generation != fSyncedPropsGen) {
            syncDisplayProperties();
        }
    }
    return fState.online != 0u;
}

bool GarnetFramebuffer::start(IOService *provider) {
    const bool auxOn = !garnet_aux_killed();

    uint32_t multiVal = 1u, dualVal = 1u, mwsVal = 0u, m6Val = 0u;
    const bool multiPresent = PE_parse_boot_argn("garnet-multi-display", &multiVal, sizeof(multiVal));
    const bool dualPresent  = PE_parse_boot_argn("garnet-dual-display", &dualVal, sizeof(dualVal));
    const bool mwsPresent   = PE_parse_boot_argn("garnet-metal-ws", &mwsVal, sizeof(mwsVal));
    const bool m6Present    = PE_parse_boot_argn("garnet-m6", &m6Val, sizeof(m6Val));
    const bool mwsBlocks    = garnetaccel::fb_secondary_blocked_multi(
        multiPresent, multiVal, dualPresent, dualVal, mwsPresent, mwsVal, m6Present, m6Val);

    const bool isNub = provider != nullptr &&
                       provider->getMetaClass() != nullptr &&
                       strcmp(provider->getMetaClass()->getClassName(), GARNET_DISP_NUB_CLASS) == 0;

    const bool layoutOk = (auxOn && !mwsBlocks && isNub) ? run_layout_gate() : false;

    const GarnetDispOps *ops = nullptr;
    uint32_t opsVerdict = GARNET_DOV_NULL;
    uint32_t pidx = 0u;
    bool hasStateFn = false;
    GarnetDispState state {};
    int snapRc = -1;
    uint32_t snapVerdict = GARNET_DSV_NULL;
    GarnetDispSnap snap {};

    if (layoutOk) {
        const IOReturn fnRc = provider->callPlatformFunction(
            GARNET_DISP_FN_SYMBOL, false, &ops, nullptr, nullptr, nullptr);
        if (fnRc == kIOReturnSuccess) {
            OSNumber *idxNum = OSDynamicCast(OSNumber, provider->getProperty(GARNET_DISP_INDEX_KEY));
            pidx = garnetaccel::fb_provider_index(
                idxNum != nullptr, idxNum ? idxNum->unsigned32BitValue() : 0u);
            opsVerdict = garnetdisp_ops_check_for(ops, pidx);
            if (opsVerdict == GARNET_DOV_OK) {
                if (provider->callPlatformFunction(
                        GARNET_DISP_FN_STATE, false, &state, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
                    hasStateFn = true;
                } else {
                    snapRc = ops->snapshot(provider, &snap);
                    if (snapRc == 0) {
                        snapVerdict = garnetaccel::fb_snap_for_index_ops(ops, &snap, pidx);
                    }
                }
            }
        }
    }

    const garnetaccel::FbStartVerdict verdict = garnetaccel::fb_start_state_verdict(
        auxOn, mwsBlocks, isNub, layoutOk, opsVerdict, ops, pidx,
        hasStateFn, hasStateFn ? &state : nullptr, snapRc, snapVerdict);
    if (verdict != garnetaccel::kFbStartOk) {
        if (ops && ops->trace) {
            ops->trace(GARNET_DTR_START_REFUSED, static_cast<uint64_t>(verdict),
                       static_cast<uint64_t>(snapVerdict));
        }
        return false;
    }

    fOps = ops;
    fNub = provider;
    fIndex = pidx;
    fHasStateFn = hasStateFn;
    fHasModesFn = false;
    fHasCursorFn = false;
    fAllow30Bit = false;
    fSyncedPropsGen = 0ull;
    fPmRegistered = false;
    fCursorLock = nullptr;
    fCursorStage = nullptr;
    __atomic_store_n(&fCursorInFlight, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&fStopping, 0u, __ATOMIC_RELEASE);
    fPowerState = 2u;
    fConnPower = 1u;
    if (hasStateFn) {
        fState = state;
        if (state.online != 0u) {
            fSnap = state.snap;
        } else {
            bzero(&fSnap, sizeof(fSnap));
        }
    } else {
        bzero(&fState, sizeof(fState));
        fState.abi = GARNET_DISP_STATE_ABI;
        fState.online = 1u;
        fState.snap = snap;
        fSnap = snap;
    }

    {
        GarnetDispModeReq probeReq {};
        probeReq.abi = GARNET_DISP_MODES_ABI;
        probeReq.op = GARNET_DISP_MODE_OP_COUNT;
        if (provider->callPlatformFunction(
                GARNET_DISP_FN_MODES, false, &probeReq, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
            fHasModesFn = true;
            fAllow30Bit = (probeReq.flags & GARNET_DISP_CAP_ALLOW_30BIT) != 0u;
        }
    }

    {
        GarnetDispCursorReq curProbe {};
        curProbe.abi = GARNET_DISP_CURSOR_ABI;
        curProbe.op = GARNET_DISP_CURSOR_OP_QUERY;
        if (provider->callPlatformFunction(
                GARNET_DISP_FN_CURSOR, false, &curProbe, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
            IOLock *clk = IOLockAlloc();
            auto *stg = static_cast<uint32_t *>(IOMalloc(garnetaccel::kFbCursorSlotBytes));
            if (clk && stg) {
                bzero(stg, garnetaccel::kFbCursorSlotBytes);
                fCursorLock = clk;
                fCursorStage = stg;
                fHasCursorFn = true;
            } else {
                if (stg) IOFree(stg, garnetaccel::kFbCursorSlotBytes);
                if (clk) IOLockFree(clk);
            }
        }
    }

    fb_copy_dependent_properties(this, provider);
    fb_publish_gamma_properties(this);
    if (fHasModesFn) {
        syncDisplayProperties();
    }

    const bool started = IOFramebuffer::start(provider);
    if (started) {
        provider->setProperty(GARNET_DISP_STARTED_KEY, kOSBooleanTrue);
        GarnetDispDdcReq ddcReq {};
        ddcReq.abi = GARNET_DISP_DDC_ABI;
        ddcReq.op = GARNET_DISP_DDC_OP_ATTACH_FB;
        ddcReq.obj = static_cast<IOService *>(this);
        (void)provider->callPlatformFunction(
            GARNET_DISP_FN_DDC, false, &ddcReq, nullptr, nullptr, nullptr);
        if (fOps && fOps->trace) {
            fOps->trace(GARNET_DTR_START_OK, reinterpret_cast<uintptr_t>(this), fIndex);
        }
    } else {
        fHasCursorFn = false;
        if (fCursorStage) {
            IOFree(fCursorStage, garnetaccel::kFbCursorSlotBytes);
            fCursorStage = nullptr;
        }
        if (fCursorLock) {
            IOLockFree(fCursorLock);
            fCursorLock = nullptr;
        }
    }
    return started;
}

void GarnetFramebuffer::stop(IOService *provider) {
    __atomic_store_n(&fStopping, 1u, __ATOMIC_RELEASE);
    for (uint32_t i = 0u; i < 500u; ++i) {
        if (__atomic_load_n(&fCursorInFlight, __ATOMIC_ACQUIRE) == 0u) break;
        IOSleep(1);
    }
    if (fNub) {
        if (fHasCursorFn) {
            GarnetDispCursorReq curClr {};
            curClr.abi = GARNET_DISP_CURSOR_ABI;
            curClr.op = GARNET_DISP_CURSOR_OP_CLEAR;
            (void)fNub->callPlatformFunction(GARNET_DISP_FN_CURSOR, false, &curClr, nullptr, nullptr, nullptr);
        }
        GarnetDispDdcReq ddcReq {};
        ddcReq.abi = GARNET_DISP_DDC_ABI;
        ddcReq.op = GARNET_DISP_DDC_OP_DETACH_FB;
        ddcReq.obj = static_cast<IOService *>(this);
        (void)fNub->callPlatformFunction(GARNET_DISP_FN_DDC, false, &ddcReq, nullptr, nullptr, nullptr);
        GarnetDispIrqReg reg {};
        reg.action = 0u;
        (void)fNub->callPlatformFunction(GARNET_DISP_FN_VBL_IRQ, false, &reg, nullptr, nullptr, nullptr);
        (void)fNub->callPlatformFunction(GARNET_DISP_FN_IRQ, false, &reg, nullptr, nullptr, nullptr);
        fNub->removeProperty(GARNET_DISP_STARTED_KEY);
    }
    IOFramebuffer::stop(provider);
    fHasCursorFn = false;
    if (fCursorStage) {
        IOFree(fCursorStage, garnetaccel::kFbCursorSlotBytes);
        fCursorStage = nullptr;
    }
    if (fCursorLock) {
        IOLockFree(fCursorLock);
        fCursorLock = nullptr;
    }
}

void GarnetFramebuffer::initForPM() {
    if (fPmRegistered) return;
    fPmRegistered = true;

    uint32_t s3Val = 1u;
    const bool s3Present = PE_parse_boot_argn("garnet-s3", &s3Val, sizeof(s3Val));
    const bool allowS3 = !s3Present || s3Val != 0u;

    static IOPMPowerState powerStates[3] = {
        { kIOPMPowerStateVersion1, kIOPMPreventSystemSleep,                     0,            0,            0, 0, 0, 0, 0, 0, 0, 0 },
        { kIOPMPowerStateVersion1, kIOPMPreventSystemSleep,                     0,            kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
        { kIOPMPowerStateVersion1, kIOPMDeviceUsable | kIOPMPreventSystemSleep, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    static IOPMPowerState s3PowerStates[3] = {
        { kIOPMPowerStateVersion1, 0,                 0,            0,            0, 0, 0, 0, 0, 0, 0, 0 },
        { kIOPMPowerStateVersion1, 0,                 0,            kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
        { kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };

    registerPowerDriver(this, allowS3 ? s3PowerStates : powerStates, 3);
    temporaryPowerClampOn();
    changePowerStateTo(1ul);
    if (fNub) {
        fNub->setProperty("IOPMIsPowerManaged", kOSBooleanTrue);
    }
}

IOReturn GarnetFramebuffer::enableController() {
    if (garnet_aux_killed() || !fOps) return kIOReturnUnsupported;
    const IOReturn superRc = IOFramebuffer::enableController();
    if (superRc != kIOReturnSuccess) return superRc;
    initForPM();
    if (fOps->trace) {
        fOps->trace(GARNET_DTR_ENABLE, reinterpret_cast<uintptr_t>(this), fIndex);
    }
    return kIOReturnSuccess;
}

IODeviceMemory *GarnetFramebuffer::getApertureRange(IOPixelAperture aperture) {
    if (garnet_aux_killed()) return nullptr;
    (void)refreshState();
    garnetaccel::FbAperture ap {};
    if (!garnetaccel::fb_state_aperture(&fState, aperture, &ap)) {
        return nullptr;
    }
    return IODeviceMemory::withRange(ap.phys, ap.len);
}

IODeviceMemory *GarnetFramebuffer::getVRAMRange() {
    return getApertureRange(kIOFBSystemAperture);
}

const char *GarnetFramebuffer::getPixelFormats() {
    static const char kFormats30[] =
        IO32BitDirectPixels "\0--RRRRRRRRRRGGGGGGGGGGBBBBBBBBBB\0";
    static const char kFormats8[]  = IO32BitDirectPixels "\0";
    return (fHasModesFn && fAllow30Bit) ? kFormats30 : kFormats8;
}

IOItemCount GarnetFramebuffer::getDisplayModeCount() {
    const bool online = refreshState();
    if (fHasModesFn && fNub) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_COUNT;
        if (fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess &&
            req.outCount > 0u) {
            fAllow30Bit = (req.flags & GARNET_DISP_CAP_ALLOW_30BIT) != 0u;
            return static_cast<IOItemCount>(req.outCount);
        }
    }
    return garnetaccel::fb_state_mode_count(online);
}

IOReturn GarnetFramebuffer::getDisplayModes(IODisplayModeID *allDisplayModes) {
    if (!allDisplayModes) return kIOReturnBadArgument;
    const bool online = refreshState();
    if (fHasModesFn && fNub) {
        GarnetDispModeReq cntReq {};
        cntReq.abi = GARNET_DISP_MODES_ABI;
        cntReq.op = GARNET_DISP_MODE_OP_COUNT;
        if (fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &cntReq, nullptr, nullptr, nullptr) == kIOReturnSuccess &&
            cntReq.outCount > 0u) {
            GarnetDispModeReq listReq {};
            listReq.abi = GARNET_DISP_MODES_ABI;
            listReq.op = GARNET_DISP_MODE_OP_LIST;
            listReq.count = cntReq.outCount;
            listReq.buf = allDisplayModes;
            listReq.bufLen = static_cast<uint64_t>(cntReq.outCount) * sizeof(IODisplayModeID);
            if (fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &listReq, nullptr, nullptr, nullptr) == kIOReturnSuccess &&
                listReq.outCount > 0u) {
                return kIOReturnSuccess;
            }
        }
    }
    if (!online) return kIOReturnNotReady;
    allDisplayModes[0] = static_cast<IODisplayModeID>(garnetaccel::kFbModeId);
    return kIOReturnSuccess;
}

IOReturn GarnetFramebuffer::getInformationForDisplayMode(IODisplayModeID displayMode,
                                                         IODisplayModeInformation *info) {
    if (!info) return kIOReturnBadArgument;
    const bool online = refreshState();
    if (fHasModesFn && fNub) {
        GarnetDispModeInfo mi {};
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_INFO;
        req.modeId = static_cast<int32_t>(displayMode);
        req.buf = &mi;
        req.bufLen = sizeof(mi);
        const IOReturn rc = fNub->callPlatformFunction(
            GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
        if (rc == kIOReturnSuccess) {
            memset(info, 0, sizeof(*info));
            info->nominalWidth  = mi.nominalWidth;
            info->nominalHeight = mi.nominalHeight;
            info->refreshRate   = static_cast<IOFixed1616>(mi.refresh1616);
            info->maxDepthIndex = static_cast<IOIndex>(mi.maxDepthIndex);
            info->imageWidth    = mi.imageWidth;
            info->imageHeight   = mi.imageHeight;
            info->flags         = mi.flags;
            return kIOReturnSuccess;
        }
        return rc;
    }
    if (!online) return kIOReturnBadArgument;
    garnetaccel::FbModeInfo mi {};
    if (!garnetaccel::fb_mode_info(&fSnap, displayMode, &mi)) {
        return kIOReturnBadArgument;
    }
    memset(info, 0, sizeof(*info));
    info->nominalWidth = mi.width;
    info->nominalHeight = mi.height;
    info->refreshRate = mi.refresh1616;
    info->maxDepthIndex = mi.maxDepthIndex;
    info->flags = mi.flags;
    return kIOReturnSuccess;
}

UInt64 GarnetFramebuffer::getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) {
    return 0u;
}

IOReturn GarnetFramebuffer::getPixelInformation(IODisplayModeID displayMode, IOIndex depth,
                                                IOPixelAperture aperture,
                                                IOPixelInformation *pixelInfo) {
    if (!pixelInfo) return kIOReturnBadArgument;
    const bool online = refreshState();
    if (fHasModesFn && fNub) {
        GarnetDispPixelInfo pi {};
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_PIXEL;
        req.modeId = static_cast<int32_t>(displayMode);
        req.depth = static_cast<int32_t>(depth);
        req.aperture = static_cast<int32_t>(aperture);
        req.buf = &pi;
        req.bufLen = sizeof(pi);
        const IOReturn rc = fNub->callPlatformFunction(
            GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
        if (rc == kIOReturnSuccess) {
            memset(pixelInfo, 0, sizeof(*pixelInfo));
            pixelInfo->bytesPerRow       = pi.bytesPerRow;
            pixelInfo->bytesPerPlane     = pi.bytesPerPlane;
            pixelInfo->bitsPerPixel      = pi.bitsPerPixel;
            pixelInfo->pixelType         = pi.pixelType;
            pixelInfo->componentCount    = pi.componentCount;
            pixelInfo->bitsPerComponent  = pi.bitsPerComponent;
            pixelInfo->componentMasks[0] = pi.componentMasks[0];
            pixelInfo->componentMasks[1] = pi.componentMasks[1];
            pixelInfo->componentMasks[2] = pi.componentMasks[2];
            pixelInfo->flags             = pi.flags;
            pixelInfo->activeWidth       = pi.activeWidth;
            pixelInfo->activeHeight      = pi.activeHeight;
            memcpy(pixelInfo->pixelFormat, pi.pixelFormat, sizeof(pixelInfo->pixelFormat));
            return kIOReturnSuccess;
        }
        return rc;
    }
    if (!online) return kIOReturnBadArgument;
    garnetaccel::FbPixelInfo pi {};
    if (!garnetaccel::fb_pixel_info(&fSnap, displayMode, depth, aperture, &pi)) {
        return kIOReturnBadArgument;
    }
    memset(pixelInfo, 0, sizeof(*pixelInfo));
    pixelInfo->bytesPerRow = pi.bytesPerRow;
    pixelInfo->bitsPerPixel = pi.bitsPerPixel;
    pixelInfo->pixelType = pi.pixelType;
    pixelInfo->componentCount = pi.componentCount;
    pixelInfo->bitsPerComponent = pi.bitsPerComponent;
    pixelInfo->componentMasks[0] = pi.maskR;
    pixelInfo->componentMasks[1] = pi.maskG;
    pixelInfo->componentMasks[2] = pi.maskB;
    pixelInfo->flags = kFramebufferSupportsGammaCorrection;
    pixelInfo->activeWidth = pi.activeWidth;
    pixelInfo->activeHeight = pi.activeHeight;
    memcpy(pixelInfo->pixelFormat, pi.pixelFormat, sizeof(pixelInfo->pixelFormat));
    return kIOReturnSuccess;
}

IOReturn GarnetFramebuffer::getCurrentDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) {
    const bool online = refreshState();
    if (fHasModesFn && fNub) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_CURRENT;
        if (fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
            if (displayMode) *displayMode = static_cast<IODisplayModeID>(req.modeId);
            if (depth) *depth = static_cast<IOIndex>(req.depth);
            return kIOReturnSuccess;
        }
    }
    if (!online) return kIOReturnNotReady;
    if (displayMode) *displayMode = static_cast<IODisplayModeID>(garnetaccel::kFbModeId);
    if (depth) *depth = 0;
    return kIOReturnSuccess;
}

IOReturn GarnetFramebuffer::setDisplayMode(IODisplayModeID displayMode, IOIndex depth) {
    if (fOps && fOps->trace) {
        fOps->trace(GARNET_DTR_SETMODE, static_cast<uint64_t>(displayMode),
                    static_cast<uint64_t>(depth));
    }
    if (!refreshState()) return kIOReturnNotReady;
    if (fHasModesFn && fNub) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_SET;
        req.modeId = static_cast<int32_t>(displayMode);
        req.depth = static_cast<int32_t>(depth);
        const IOReturn rc = fNub->callPlatformFunction(
            GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
        if (rc == kIOReturnSuccess) {
            (void)refreshState();
        }
        return rc;
    }
    return garnetaccel::fb_mode_ok(displayMode, depth) ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn GarnetFramebuffer::getStartupDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) {
    const bool online = refreshState();
    if (fHasModesFn && fNub) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_CURRENT;
        if (fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
            if (displayMode) *displayMode = static_cast<IODisplayModeID>(req.value ? req.value : 1ull);
            if (depth) *depth = 0;
            return kIOReturnSuccess;
        }
    }
    if (!online) return kIOReturnNotReady;
    return getCurrentDisplayMode(displayMode, depth);
}

IOReturn GarnetFramebuffer::setGammaTable(UInt32 channelCount, UInt32 dataCount,
                                          UInt32 dataWidth, void *data) {
    return setGammaTable(channelCount, dataCount, dataWidth, data, true);
}

IOReturn GarnetFramebuffer::setGammaTable(UInt32 channelCount, UInt32 dataCount,
                                          UInt32 dataWidth, void *data, bool) {
    if (!data) return kIOReturnBadArgument;
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !refreshState() || !fNub) {
        return kIOReturnSuccess;
    }
    GarnetDispGammaReq req {};
    req.kind = GARNET_DISP_GAMMA_TABLE;
    req.channelCount = channelCount;
    req.dataCount = dataCount;
    req.dataWidth = dataWidth;
    req.data = data;
    const IOReturn rc = fNub->callPlatformFunction(
        GARNET_DISP_FN_GAMMA, false, &req, nullptr, nullptr, nullptr);
    return (rc == kIOReturnUnsupported) ? kIOReturnSuccess : rc;
}

IOReturn GarnetFramebuffer::setCLUTWithEntries(IOColorEntry *colors, UInt32 index,
                                               UInt32 numEntries, IOOptionBits options) {
    if (!colors || numEntries == 0u) return kIOReturnBadArgument;
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !refreshState() || !fNub) {
        return kIOReturnSuccess;
    }
    GarnetDispGammaReq req {};
    req.kind = GARNET_DISP_GAMMA_CLUT;
    req.dataCount = numEntries;
    req.clutIndex = index;
    req.clutOptions = static_cast<uint32_t>(options);
    req.data = colors;
    const IOReturn rc = fNub->callPlatformFunction(
        GARNET_DISP_FN_GAMMA, false, &req, nullptr, nullptr, nullptr);
    return (rc == kIOReturnUnsupported) ? kIOReturnSuccess : rc;
}

IOReturn GarnetFramebuffer::setAttribute(IOSelect attribute, uintptr_t value) {
    if (const char *gammaKey = fb_gamma_scale_key(attribute)) {
        return setProperty(gammaKey, static_cast<uint64_t>(value), 32)
                   ? kIOReturnSuccess
                   : kIOReturnNotWritable;
    }
    if (garnetaccel::fb_power_attr(attribute)) {
        const uint32_t prev = fPowerState;
        const uint32_t next = (static_cast<uint32_t>(value) > 2u) ? 2u : static_cast<uint32_t>(value);
        const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
        const bool online   = !stopping && refreshState();
        const auto evPlan   = garnetaccel::plan_fb_power_events(prev, next);
        if (!stopping) {
            if (evPlan.preWillPowerOff) handleEvent(kIOFBNotifyWillPowerOff, nullptr);
            if (evPlan.preWillSleep)    handleEvent(kIOFBNotifyWillSleep, reinterpret_cast<void *>(1));
            if (evPlan.preWillPowerOn)  handleEvent(kIOFBNotifyWillPowerOn, nullptr);
        }
        fPowerState = next;
        const uint32_t eff = garnetaccel::fb_effective_power(fPowerState, fConnPower);
        if (online && fOps && fOps->power) {
            (void)fOps->power(fNub, eff);
        }
        if (!stopping && fOps && fOps->trace) {
            fOps->trace(GARNET_DTR_POWER, eff, fIndex);
        }
        if (!stopping) {
            if (evPlan.postDidPowerOff) handleEvent(kIOFBNotifyDidPowerOff, nullptr);
            if (evPlan.postDidWake)     handleEvent(kIOFBNotifyDidWake, reinterpret_cast<void *>(1));
            if (evPlan.postDidPowerOn)  handleEvent(kIOFBNotifyDidPowerOn, nullptr);
        }
        return kIOReturnSuccess;
    }
    if (attribute == garnetaccel::kFbAttrHdrMeta && value != 0u) {
        return kIOReturnUnsupported;
    }
    if (garnetaccel::fb_attr_forwards_to_nub(attribute)) {
        if (!fHasModesFn || !fNub || !refreshState()) return kIOReturnUnsupported;
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_CONN_SET;
        req.attr = static_cast<uint32_t>(attribute);
        req.value = static_cast<uint64_t>(value);
        return fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
    }
    return IOFramebuffer::setAttribute(attribute, value);
}

bool GarnetFramebuffer::queryHardwareCursorReady() {
    if (!fHasCursorFn || !fNub || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        return false;
    }
    GarnetDispCursorReq req {};
    req.abi = GARNET_DISP_CURSOR_ABI;
    req.op = GARNET_DISP_CURSOR_OP_QUERY;
    if (fNub->callPlatformFunction(GARNET_DISP_FN_CURSOR, false, &req, nullptr, nullptr, nullptr) != kIOReturnSuccess) {
        return false;
    }
    return (req.flags & GARNET_DISP_CURSOR_CAP_READY) != 0u;
}

IOReturn GarnetFramebuffer::getAttribute(IOSelect attribute, uintptr_t *value) {
    if (const char *gammaKey = fb_gamma_scale_key(attribute)) {
        OSNumber *num = OSDynamicCast(OSNumber, getProperty(gammaKey));
        if (!num) return kIOReturnNotReadable;
        if (value) *value = static_cast<uintptr_t>(num->unsigned32BitValue());
        return kIOReturnSuccess;
    }
    uint64_t out = 0u;
    const bool hwCurReady = (attribute == garnetaccel::kFbAttrHWCursor) ? queryHardwareCursorReady() : false;
    const garnetaccel::FbAttrAction act = garnetaccel::fb_attr_with_cursor(attribute, hwCurReady, &out);
    if (act == garnetaccel::kFbAttrHandled) {
        if (!value) return kIOReturnBadArgument;
        *value = static_cast<uintptr_t>(out);
        return kIOReturnSuccess;
    }
    if (act == garnetaccel::kFbAttrUnsupported) {
        return kIOReturnUnsupported;
    }
    if (garnetaccel::fb_attr_forwards_to_nub(attribute) && attribute != garnetaccel::kFbAttrHdrMeta) {
        if (!fHasModesFn || !fNub || !refreshState()) return kIOReturnUnsupported;
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_CONN_GET;
        req.attr = static_cast<uint32_t>(attribute);
        const IOReturn rc = fNub->callPlatformFunction(
            GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
        if (rc == kIOReturnSuccess && value) *value = static_cast<uintptr_t>(req.value);
        return rc;
    }
    return IOFramebuffer::getAttribute(attribute, value);
}

IOReturn GarnetFramebuffer::setProperties(OSObject *properties) {
    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    OSObject *hdrObj = dict ? dict->getObject("Garnet,HdrMetaV1") : nullptr;
    OSObject *vrrObj = dict ? dict->getObject("Garnet,VrrEnabled") : nullptr;
    if (!hdrObj && !vrrObj) {
        return IOFramebuffer::setProperties(properties);
    }
    const bool isAdmin = (kauth_cred_getuid(kauth_cred_get()) == 0u) &&
                         (IOUserClient::clientHasPrivilege(current_task(),
                                                           kIOClientPrivilegeAdministrator) ==
                          kIOReturnSuccess);
    if (!isAdmin) return kIOReturnNotPrivileged;
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
        !fHasModesFn || !fNub || !refreshState()) {
        return kIOReturnNotReady;
    }

    if (vrrObj) {
        const OSBoolean *vb = OSDynamicCast(OSBoolean, vrrObj);
        if (!vb) return kIOReturnBadArgument;
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_CONN_SET;
        req.attr = garnetaccel::kFbAttrVrr;
        req.value = vb->isTrue() ? 1ull : 0ull;
        const IOReturn vrc = fNub->callPlatformFunction(
            GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
        if (!hdrObj || vrc != kIOReturnSuccess) return vrc;
    }

    const OSData *data = OSDynamicCast(OSData, hdrObj);
    const OSBoolean *b = OSDynamicCast(OSBoolean, hdrObj);
    const auto act = garnetaccel::classify_hdr_meta_payload(
        data != nullptr, data ? static_cast<size_t>(data->getLength()) : 0u,
        b != nullptr && b->isFalse());
    if (act == garnetaccel::HdrMetaPayloadAction::Invalid) {
        return kIOReturnBadArgument;
    }

    GarnetDispModeReq req {};
    req.abi = GARNET_DISP_MODES_ABI;
    req.op = GARNET_DISP_MODE_OP_CONN_SET;
    req.attr = garnetaccel::kFbAttrHdrMeta;
    req.flags = 1u;
    if (act == garnetaccel::HdrMetaPayloadAction::Apply && data && data->getLength() == 64u) {
        const void *raw64 = data->getBytesNoCopy();
        if (!raw64) return kIOReturnBadArgument;
        req.value = 1ull;
        req.buf = const_cast<void *>(raw64);
        req.bufLen = 64ull;
    } else {
        req.value = 0ull;
    }
    return fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
}

IOReturn GarnetFramebuffer::getTimingInfoForDisplayMode(IODisplayModeID displayMode,
                                                        IOTimingInformation *info) {
    if (!info) return kIOReturnBadArgument;
    if (fHasModesFn && fNub && refreshState()) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_TIMING;
        req.modeId = static_cast<int32_t>(displayMode);
        req.buf = info;
        req.bufLen = sizeof(*info);
        return fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
    }
    return IOFramebuffer::getTimingInfoForDisplayMode(displayMode, info);
}

IOReturn GarnetFramebuffer::validateDetailedTiming(void *description, IOByteCount descripSize) {
    if (!description) return kIOReturnBadArgument;
    if (fHasModesFn && fNub && refreshState()) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_VALIDATE;
        req.buf = description;
        req.bufLen = static_cast<uint64_t>(descripSize);
        return fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
    }
    return IOFramebuffer::validateDetailedTiming(description, descripSize);
}

IOReturn GarnetFramebuffer::setDetailedTimings(OSArray *array) {
    if (fHasModesFn && fNub && (array == nullptr || refreshState())) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_INSTALL;
        req.buf = array;
        const IOReturn rc = fNub->callPlatformFunction(
            GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
        if (req.outObj) {
            auto *filtered = static_cast<OSArray *>(req.outObj);
            setProperty(kIOFBDetailedTimingsKey, filtered);
            filtered->release();
        } else {
            removeProperty(kIOFBDetailedTimingsKey);
        }
        return rc;
    }
    return IOFramebuffer::setDetailedTimings(array);
}

IOItemCount GarnetFramebuffer::getConnectionCount() {
    return 1u;
}

IOReturn GarnetFramebuffer::setAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                                      uintptr_t value) {
    if (connectIndex == 0 && garnetaccel::fb_power_attr(attribute)) {
        fConnPower = static_cast<uint32_t>(value);
        const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
        const bool online = !stopping && refreshState();
        const uint32_t eff = garnetaccel::fb_effective_power(fPowerState, fConnPower);
        if (online && fOps && fOps->power) {
            (void)fOps->power(fNub, eff);
        }
        return kIOReturnSuccess;
    }
    if (connectIndex == 0 && attribute == garnetaccel::kFbAttrHdrMeta && value != 0u) {
        return kIOReturnUnsupported;
    }
    if (connectIndex == 0 && fHasModesFn && fNub && refreshState()) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_CONN_SET;
        req.attr = static_cast<uint32_t>(attribute);
        req.value = static_cast<uint64_t>(value);
        const IOReturn rc = fNub->callPlatformFunction(
            GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
        if (rc == kIOReturnSuccess || garnetaccel::fb_attr_forwards_to_nub(attribute)) {
            return rc;
        }
    }
    if (connectIndex == 0 && garnetaccel::fb_attr_forwards_to_nub(attribute)) {
        return kIOReturnUnsupported;
    }
    return IOFramebuffer::setAttributeForConnection(connectIndex, attribute, value);
}

IOReturn GarnetFramebuffer::getAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                                      uintptr_t *value) {
    const bool online = refreshState();
    uint64_t out = 0u;
    const garnetaccel::FbAttrAction act = garnetaccel::fb_connection_attr_state(
        connectIndex, attribute, online, online ? fSnap.edidLen : 0u, &out);
    if (act == garnetaccel::kFbAttrHandled) {
        if (value && attribute != garnetaccel::kFbAttrHLDDC) {
            *value = static_cast<uintptr_t>(out);
        }
        return kIOReturnSuccess;
    }
    if (act == garnetaccel::kFbAttrUnsupported) {
        return kIOReturnUnsupported;
    }
    if (connectIndex == 0 && online && fHasModesFn && fNub) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_CONN_GET;
        req.attr = static_cast<uint32_t>(attribute);
        if (fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
            if (value) *value = static_cast<uintptr_t>(req.value);
            return kIOReturnSuccess;
        }
    }
    return IOFramebuffer::getAttributeForConnection(connectIndex, attribute, value);
}

IOReturn GarnetFramebuffer::setCursorImage(void *cursorImage) {
    __atomic_fetch_add(&fCursorInFlight, 1u, __ATOMIC_SEQ_CST);
    if (!fHasCursorFn || !fNub || !fCursorLock || !fCursorStage ||
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_fetch_sub(&fCursorInFlight, 1u, __ATOMIC_ACQ_REL);
        return kIOReturnUnsupported;
    }

    IOLockLock(fCursorLock);
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fCursorStage) {
        IOLockUnlock(fCursorLock);
        __atomic_fetch_sub(&fCursorInFlight, 1u, __ATOMIC_ACQ_REL);
        return kIOReturnUnsupported;
    }

    bzero(fCursorStage, garnetaccel::kFbCursorSlotBytes);

    IOHardwareCursorDescriptor desc {};
    bzero(&desc, sizeof(desc));
    desc.majorVersion = kHardwareCursorDescriptorMajorVersion;
    desc.minorVersion = kHardwareCursorDescriptorMinorVersion;
    desc.height       = garnetaccel::kFbCursorMaxDim;
    desc.width        = garnetaccel::kFbCursorMaxDim;
    desc.bitDepth     = kIO32ARGBPixelFormat;

    IOHardwareCursorInfo info {};
    bzero(&info, sizeof(info));
    info.majorVersion       = kHardwareCursorInfoMajorVersion;
    info.minorVersion       = kHardwareCursorInfoMinorVersion;
    info.hardwareCursorData = reinterpret_cast<UInt8 *>(fCursorStage);

    const bool conv = IOFramebuffer::convertCursorImage(cursorImage, &desc, &info);
    if (!conv || !garnetaccel::fb_cursor_image_valid(info.cursorWidth, info.cursorHeight)) {
        GarnetDispCursorReq clrReq {};
        clrReq.abi = GARNET_DISP_CURSOR_ABI;
        clrReq.op = GARNET_DISP_CURSOR_OP_CLEAR;
        (void)fNub->callPlatformFunction(GARNET_DISP_FN_CURSOR, false, &clrReq, nullptr, nullptr, nullptr);
        IOLockUnlock(fCursorLock);
        __atomic_fetch_sub(&fCursorInFlight, 1u, __ATOMIC_ACQ_REL);
        return kIOReturnUnsupported;
    }

    GarnetDispCursorReq req {};
    req.abi       = GARNET_DISP_CURSOR_ABI;
    req.op        = GARNET_DISP_CURSOR_OP_IMAGE;
    req.width     = info.cursorWidth;
    req.height    = info.cursorHeight;
    req.hotX      = info.cursorHotSpotX;
    req.hotY      = info.cursorHotSpotY;
    req.data      = fCursorStage;
    req.dataBytes = static_cast<uint64_t>(info.cursorWidth) *
                    static_cast<uint64_t>(info.cursorHeight) * 4ull;
    const IOReturn rc = fNub->callPlatformFunction(
        GARNET_DISP_FN_CURSOR, false, &req, nullptr, nullptr, nullptr);
    IOLockUnlock(fCursorLock);
    __atomic_fetch_sub(&fCursorInFlight, 1u, __ATOMIC_ACQ_REL);
    return rc;
}

IOReturn GarnetFramebuffer::setCursorState(SInt32 x, SInt32 y, bool visible) {
    __atomic_fetch_add(&fCursorInFlight, 1u, __ATOMIC_SEQ_CST);
    if (!fHasCursorFn || !fNub || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_fetch_sub(&fCursorInFlight, 1u, __ATOMIC_ACQ_REL);
        return kIOReturnUnsupported;
    }
    GarnetDispCursorReq req {};
    req.abi     = GARNET_DISP_CURSOR_ABI;
    req.op      = GARNET_DISP_CURSOR_OP_STATE;
    req.x       = x;
    req.y       = y;
    req.visible = visible ? 1u : 0u;
    const IOReturn rc = fNub->callPlatformFunction(
        GARNET_DISP_FN_CURSOR, false, &req, nullptr, nullptr, nullptr);
    __atomic_fetch_sub(&fCursorInFlight, 1u, __ATOMIC_ACQ_REL);
    return rc;
}

bool GarnetFramebuffer::hasDDCConnect(IOIndex connectIndex) {
    const bool online = refreshState();
    return garnetaccel::fb_has_ddc_state(connectIndex, online, online ? fSnap.edidLen : 0u);
}

IOReturn GarnetFramebuffer::getDDCBlock(IOIndex connectIndex, UInt32 blockNumber,
                                        IOSelect blockType, IOOptionBits,
                                        UInt8 *data, IOByteCount *length) {
    if (!data || !length) return kIOReturnBadArgument;
    if (!refreshState()) return kIOReturnUnsupported;
    uint64_t len = static_cast<uint64_t>(*length);
    if (!garnetaccel::fb_ddc_block(&fSnap, connectIndex, blockNumber, blockType, data, &len)) {
        return kIOReturnUnsupported;
    }
    *length = static_cast<IOByteCount>(len);
    return kIOReturnSuccess;
}

IOReturn GarnetFramebuffer::registerForInterruptType(IOSelect interruptType,
                                                     IOFBInterruptProc proc, OSObject *target,
                                                     void *ref, void **interruptRef) {
    if (interruptType == kIOFBConnectInterruptType || interruptType == kIOFBVBLInterruptType) {
        if (!proc || !target || !interruptRef) return kIOReturnBadArgument;
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fNub) {
            return kIOReturnNotReady;
        }
        GarnetDispIrqReg reg {};
        reg.action = 1u;
        reg.enabled = 1u;
        reg.proc = reinterpret_cast<GarnetDispIrqProc>(proc);
        reg.target = target;
        reg.ref = ref;
        const bool isVbl = (interruptType == kIOFBVBLInterruptType);
        const IOReturn rc = fNub->callPlatformFunction(
            isVbl ? GARNET_DISP_FN_VBL_IRQ : GARNET_DISP_FN_IRQ,
            false, &reg, nullptr, nullptr, nullptr);
        if (rc != kIOReturnSuccess) return rc;
        *interruptRef = isVbl ? static_cast<void *>(&fVblIrqToken)
                              : static_cast<void *>(&fConnectIrqToken);
        return kIOReturnSuccess;
    }
    return IOFramebuffer::registerForInterruptType(interruptType, proc, target, ref, interruptRef);
}

IOReturn GarnetFramebuffer::unregisterInterrupt(void *interruptRef) {
    if (interruptRef == &fConnectIrqToken || interruptRef == &fVblIrqToken) {
        if (fNub) {
            GarnetDispIrqReg reg {};
            reg.action = 0u;
            const char *fn = (interruptRef == &fVblIrqToken) ? GARNET_DISP_FN_VBL_IRQ : GARNET_DISP_FN_IRQ;
            (void)fNub->callPlatformFunction(fn, false, &reg, nullptr, nullptr, nullptr);
        }
        return kIOReturnSuccess;
    }
    return IOFramebuffer::unregisterInterrupt(interruptRef);
}

IOReturn GarnetFramebuffer::setInterruptState(void *interruptRef, UInt32 state) {
    if (interruptRef == &fConnectIrqToken || interruptRef == &fVblIrqToken) {
        if (fNub) {
            GarnetDispIrqReg reg {};
            reg.action = 2u;
            reg.enabled = state ? 1u : 0u;
            const char *fn = (interruptRef == &fVblIrqToken) ? GARNET_DISP_FN_VBL_IRQ : GARNET_DISP_FN_IRQ;
            return fNub->callPlatformFunction(fn, false, &reg, nullptr, nullptr, nullptr);
        }
        return kIOReturnSuccess;
    }
    return IOFramebuffer::setInterruptState(interruptRef, state);
}

IOReturn GarnetFramebuffer::doI2CRequest(UInt32 bus, struct IOI2CBusTiming *timing,
                                         struct IOI2CRequest *request) {
    if (!request) return kIOReturnBadArgument;
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fNub) {
        return kIOReturnNotReady;
    }
    GarnetDispDdcReq req {};
    req.abi = GARNET_DISP_DDC_ABI;
    req.op = GARNET_DISP_DDC_OP_I2C_REQ;
    req.bus = static_cast<uint32_t>(bus);
    req.obj = request;
    const IOReturn rc = fNub->callPlatformFunction(
        GARNET_DISP_FN_DDC, false, &req, nullptr, nullptr, nullptr);
    if (rc == kIOReturnUnsupported) {
        return IOFramebuffer::doI2CRequest(bus, timing, request);
    }
    return rc;
}
