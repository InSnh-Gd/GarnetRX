// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Runtime vtable delegates for GarnetFramebuffer ([14]) and 15-class override
// table wiring when GarnetAccel.kext is built with GARNET_BOOTKC_LATEBIND=1.

const char *late_fb_gamma_scale_key(IOSelect attribute) {
    switch (attribute) {
    case kIOFBRedGammaScaleAttribute:   return "IOFBRedGammaScale";
    case kIOFBGreenGammaScaleAttribute: return "IOFBGreenGammaScale";
    case kIOFBBlueGammaScaleAttribute:  return "IOFBBlueGammaScale";
    default:                            return nullptr;
    }
}

void late_fb_publish_gamma_properties(IOService *svc) {
    svc->setProperty(kIOFBGammaWidthKey, static_cast<uint64_t>(garnetaccel::kFbGammaWidthBits), 32);
    svc->setProperty(kIOFBGammaCountKey, static_cast<uint64_t>(garnetaccel::kFbGammaEntryCount), 32);
    svc->setProperty("IOFBGammaHeaderSize", static_cast<uint64_t>(garnetaccel::kFbGammaHeaderBytes), 32);
    svc->setProperty("IOFBRedGammaScale", static_cast<uint64_t>(garnetaccel::kFbGammaScaleOneQ16), 32);
    svc->setProperty("IOFBGreenGammaScale", static_cast<uint64_t>(garnetaccel::kFbGammaScaleOneQ16), 32);
    svc->setProperty("IOFBBlueGammaScale", static_cast<uint64_t>(garnetaccel::kFbGammaScaleOneQ16), 32);
}

void late_fb_copy_dependent_properties(IOService *dst, IOService *provider) {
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

void late_fb_sync_display_properties(IOService *svc, LateFbExtra *fe) {
    if (!svc || !fe || !fe->fHasModesFn || !fe->fNub) {
        if (fe) fe->fSyncedPropsGen = fe->fState.generation;
        return;
    }
    if (fe->fState.online == 0u || __atomic_load_n(&fe->fStopping, __ATOMIC_ACQUIRE) != 0u) {
        fe->fAllow30Bit = false;
        svc->removeProperty(kIOFBTimingRangeKey);
        svc->removeProperty(kIOFBScalerInfoKey);
        svc->removeProperty("IOFBProbeOptions");
        svc->removeProperty(kIOFBDetailedTimingsKey);
        svc->removeProperty("DDC,EDID");
        fe->fSyncedPropsGen = fe->fState.generation;
        return;
    }
    GarnetDispCapsProps props {};
    GarnetDispModeReq req {};
    req.abi = GARNET_DISP_MODES_ABI;
    req.op = GARNET_DISP_MODE_OP_PROPS;
    req.buf = &props;
    req.bufLen = sizeof(props);
    if (fe->fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
        fe->fAllow30Bit = (props.allow30Bit != 0u);
        if (props.hasTimingRange != 0u) {
            if (OSData *d = OSData::withBytes(props.timingRange, sizeof(props.timingRange))) {
                svc->setProperty(kIOFBTimingRangeKey, d);
                d->release();
            }
        } else {
            svc->removeProperty(kIOFBTimingRangeKey);
        }
        if (props.hasScaler != 0u) {
            if (OSData *d = OSData::withBytes(props.scalerInfo, sizeof(props.scalerInfo))) {
                svc->setProperty(kIOFBScalerInfoKey, d);
                d->release();
            }
            const uint32_t probeOpts =
                garnetaccel::fb_probe_options_for_scaler(props.hasScaler, props.scalerInfo);
            if (probeOpts != 0u) {
                svc->setProperty("IOFBProbeOptions", static_cast<uint64_t>(probeOpts), 32);
            } else {
                svc->removeProperty("IOFBProbeOptions");
            }
        } else {
            svc->removeProperty(kIOFBScalerInfoKey);
            svc->removeProperty("IOFBProbeOptions");
        }
        if (props.edidLen >= 128u && props.edidLen <= sizeof(props.edid)) {
            if (OSData *d = OSData::withBytes(props.edid, props.edidLen)) {
                svc->setProperty("DDC,EDID", d);
                d->release();
            }
        }
    }
    fe->fSyncedPropsGen = fe->fState.generation;
}

bool late_fb_refresh_state(void *self, LateFbExtra *fe) {
    if (!fe || __atomic_load_n(&fe->fStopping, __ATOMIC_ACQUIRE) != 0u) {
        return false;
    }
    if (!fe->fHasStateFn) {
        return fe->fState.online != 0u;
    }
    if (!fe->fNub || !fe->fOps) {
        return false;
    }
    GarnetDispState st {};
    if (fe->fNub->callPlatformFunction(GARNET_DISP_FN_STATE, false, &st, nullptr, nullptr, nullptr) == kIOReturnSuccess &&
        st.abi == GARNET_DISP_STATE_ABI) {
        if (st.online != 0u &&
            garnetaccel::fb_snap_for_index_ops(fe->fOps, &st.snap, fe->fIndex) == GARNET_DSV_OK) {
            fe->fState = st;
            fe->fSnap = st.snap;
        } else {
            fe->fState = st;
            fe->fState.online = 0u;
            bzero(&fe->fSnap, sizeof(fe->fSnap));
        }
        if (self && fe->fHasModesFn && fe->fState.generation != fe->fSyncedPropsGen) {
            late_fb_sync_display_properties(reinterpret_cast<IOService *>(self), fe);
        }
    }
    return fe->fState.online != 0u;
}

void late_fb_init_pm(IOService *svc, LateFbExtra *fe) {
    if (!fe || fe->fPmRegistered) return;
    fe->fPmRegistered = true;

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

    svc->registerPowerDriver(svc, allowS3 ? s3PowerStates : powerStates, 3);
    svc->temporaryPowerClampOn();
    svc->changePowerStateTo(1ul);
    if (fe->fNub) {
        fe->fNub->setProperty("IOPMIsPowerManaged", kOSBooleanTrue);
    }
}

bool late_fb_start(void *self, IOService *provider) {
    const bool auxOn = !late_aux_killed();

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

    const bool layoutOk = (auxOn && !mwsBlocks && isNub) &&
                          __atomic_load_n(&gLate.armed, __ATOMIC_ACQUIRE);

    const GarnetDispOps *ops = nullptr;
    uint32_t opsVerdict = GARNET_DOV_NULL;
    uint32_t pidx = 0u;
    bool hasStateFn = false;
    GarnetDispState state {};
    int snapRc = -1;
    uint32_t snapVerdict = GARNET_DSV_NULL;
    LateFbExtra *fe = fb_extra(self);
    bzero(&fe->fSnap, sizeof(fe->fSnap));
    bzero(&fe->fState, sizeof(fe->fState));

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
                    snapRc = ops->snapshot(provider, &fe->fSnap);
                    if (snapRc == 0) {
                        snapVerdict = garnetaccel::fb_snap_for_index_ops(ops, &fe->fSnap, pidx);
                    }
                }
            }
        }
    }

    const garnetaccel::FbStartVerdict verdict = garnetaccel::fb_start_state_verdict(
        auxOn, mwsBlocks, isNub, layoutOk, opsVerdict, ops, pidx,
        hasStateFn, hasStateFn ? &state : nullptr, snapRc, snapVerdict);
    if (verdict != garnetaccel::kFbStartOk) {
        bzero(&fe->fSnap, sizeof(fe->fSnap));
        bzero(&fe->fState, sizeof(fe->fState));
        if (ops && ops->trace) {
            ops->trace(GARNET_DTR_START_REFUSED, static_cast<uint64_t>(verdict),
                       static_cast<uint64_t>(snapVerdict));
        }
        return false;
    }

    fe->fOps = ops;
    fe->fNub = provider;
    fe->fIndex = pidx;
    fe->fHasStateFn = hasStateFn;
    fe->fHasModesFn = false;
    fe->fHasCursorFn = false;
    fe->fAllow30Bit = false;
    fe->fSyncedPropsGen = 0ull;
    fe->fPmRegistered = false;
    fe->fCursorLock = nullptr;
    fe->fCursorStage = nullptr;
    __atomic_store_n(&fe->fCursorInFlight, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&fe->fStopping, 0u, __ATOMIC_RELEASE);
    fe->fPowerState = 2u;
    fe->fConnPower = 1u;
    if (hasStateFn) {
        fe->fState = state;
        if (state.online != 0u) {
            fe->fSnap = state.snap;
        } else {
            bzero(&fe->fSnap, sizeof(fe->fSnap));
        }
    } else {
        fe->fState.abi = GARNET_DISP_STATE_ABI;
        fe->fState.online = 1u;
        fe->fState.snap = fe->fSnap;
    }

    {
        GarnetDispModeReq probeReq {};
        probeReq.abi = GARNET_DISP_MODES_ABI;
        probeReq.op = GARNET_DISP_MODE_OP_COUNT;
        if (provider->callPlatformFunction(
                GARNET_DISP_FN_MODES, false, &probeReq, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
            fe->fHasModesFn = true;
            fe->fAllow30Bit = (probeReq.flags & GARNET_DISP_CAP_ALLOW_30BIT) != 0u;
        }
    }
    if (gLate.slots.fbCursorAvailable) {
        GarnetDispCursorReq curProbe {};
        curProbe.abi = GARNET_DISP_CURSOR_ABI;
        curProbe.op = GARNET_DISP_CURSOR_OP_QUERY;
        if (provider->callPlatformFunction(
                GARNET_DISP_FN_CURSOR, false, &curProbe, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
            fe->fCursorLock = IOLockAlloc();
            fe->fCursorStage = static_cast<uint32_t *>(IOMalloc(garnetaccel::kFbCursorSlotBytes));
            if (fe->fCursorLock && fe->fCursorStage) {
                bzero(fe->fCursorStage, garnetaccel::kFbCursorSlotBytes);
                fe->fHasCursorFn = true;
            } else {
                if (fe->fCursorStage) {
                    IOFree(fe->fCursorStage, garnetaccel::kFbCursorSlotBytes);
                    fe->fCursorStage = nullptr;
                }
                if (fe->fCursorLock) {
                    IOLockFree(fe->fCursorLock);
                    fe->fCursorLock = nullptr;
                }
            }
        }
    }

    IOService *svc = reinterpret_cast<IOService *>(self);
    late_fb_copy_dependent_properties(svc, provider);
    late_fb_publish_gamma_properties(svc);
    if (fe->fHasModesFn) {
        late_fb_sync_display_properties(svc, fe);
    }

    using BaseStartFn = bool (*)(void *, IOService *);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbStart);
    const bool started = base ? reinterpret_cast<BaseStartFn>(base)(self, provider) : false;
    if (started) {
        provider->setProperty(GARNET_DISP_STARTED_KEY, kOSBooleanTrue);
        GarnetDispDdcReq ddcReq {};
        ddcReq.abi = GARNET_DISP_DDC_ABI;
        ddcReq.op = GARNET_DISP_DDC_OP_ATTACH_FB;
        ddcReq.obj = svc;
        (void)provider->callPlatformFunction(
            GARNET_DISP_FN_DDC, false, &ddcReq, nullptr, nullptr, nullptr);
        if (fe->fOps && fe->fOps->trace) {
            fe->fOps->trace(GARNET_DTR_START_OK, reinterpret_cast<uintptr_t>(self), fe->fIndex);
        }
    } else {
        fe->fHasCursorFn = false;
        if (fe->fCursorStage) {
            IOFree(fe->fCursorStage, garnetaccel::kFbCursorSlotBytes);
            fe->fCursorStage = nullptr;
        }
        if (fe->fCursorLock) {
            IOLockFree(fe->fCursorLock);
            fe->fCursorLock = nullptr;
        }
    }
    return started;
}

void late_fb_stop(void *self, IOService *provider) {
    LateFbExtra *fe = fb_extra(self);
    __atomic_store_n(&fe->fStopping, 1u, __ATOMIC_RELEASE);
    for (uint32_t waitMs = 0u;
         waitMs < 500u && __atomic_load_n(&fe->fCursorInFlight, __ATOMIC_ACQUIRE) != 0u;
         ++waitMs) {
        IOSleep(1);
    }
    if (fe->fNub) {
        if (fe->fHasCursorFn) {
            GarnetDispCursorReq clrReq {};
            clrReq.abi = GARNET_DISP_CURSOR_ABI;
            clrReq.op = GARNET_DISP_CURSOR_OP_CLEAR;
            (void)fe->fNub->callPlatformFunction(
                GARNET_DISP_FN_CURSOR, false, &clrReq, nullptr, nullptr, nullptr);
        }
        GarnetDispDdcReq ddcReq {};
        ddcReq.abi = GARNET_DISP_DDC_ABI;
        ddcReq.op = GARNET_DISP_DDC_OP_DETACH_FB;
        ddcReq.obj = reinterpret_cast<IOService *>(self);
        (void)fe->fNub->callPlatformFunction(GARNET_DISP_FN_DDC, false, &ddcReq, nullptr, nullptr, nullptr);
        GarnetDispIrqReg reg {};
        reg.action = 0u;
        (void)fe->fNub->callPlatformFunction(GARNET_DISP_FN_VBL_IRQ, false, &reg, nullptr, nullptr, nullptr);
        (void)fe->fNub->callPlatformFunction(GARNET_DISP_FN_IRQ, false, &reg, nullptr, nullptr, nullptr);
        fe->fNub->removeProperty(GARNET_DISP_STARTED_KEY);
    }
    using BaseStopFn = void (*)(void *, IOService *);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbStop);
    if (base) reinterpret_cast<BaseStopFn>(base)(self, provider);
    fe->fHasCursorFn = false;
    if (fe->fCursorStage) {
        IOFree(fe->fCursorStage, garnetaccel::kFbCursorSlotBytes);
        fe->fCursorStage = nullptr;
    }
    if (fe->fCursorLock) {
        IOLockFree(fe->fCursorLock);
        fe->fCursorLock = nullptr;
    }
}

IOReturn late_fb_enable_controller(void *self) {
    LateFbExtra *fe = fb_extra(self);
    if (late_aux_killed() || !fe->fOps) return kIOReturnUnsupported;
    using BaseEnableFn = IOReturn (*)(void *);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbEnableController);
    if (base) {
        const IOReturn superRc = reinterpret_cast<BaseEnableFn>(base)(self);
        if (superRc != kIOReturnSuccess) return superRc;
    }
    late_fb_init_pm(reinterpret_cast<IOService *>(self), fe);
    if (fe->fOps->trace) {
        fe->fOps->trace(GARNET_DTR_ENABLE, reinterpret_cast<uintptr_t>(self), fe->fIndex);
    }
    return kIOReturnSuccess;
}

IODeviceMemory *late_fb_get_aperture(void *self, IOPixelAperture aperture) {
    if (late_aux_killed()) return nullptr;
    LateFbExtra *fe = fb_extra(self);
    (void)late_fb_refresh_state(self, fe);
    garnetaccel::FbAperture ap {};
    if (!garnetaccel::fb_state_aperture(&fe->fState, aperture, &ap)) {
        return nullptr;
    }
    return IODeviceMemory::withRange(ap.phys, ap.len);
}

IODeviceMemory *late_fb_get_vram(void *self) {
    return late_fb_get_aperture(self, kIOFBSystemAperture);
}

const char *late_fb_get_pixel_formats(void *self) {
    static const char kFormats30[] =
        IO32BitDirectPixels "\0--RRRRRRRRRRGGGGGGGGGGBBBBBBBBBB\0";
    static const char kFormats8[]  = IO32BitDirectPixels "\0";
    LateFbExtra *fe = fb_extra(self);
    return (fe && fe->fHasModesFn && fe->fAllow30Bit) ? kFormats30 : kFormats8;
}

IOItemCount late_fb_get_mode_count(void *self) {
    LateFbExtra *fe = fb_extra(self);
    const bool online = late_fb_refresh_state(self, fe);
    if (fe->fHasModesFn && fe->fNub) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_COUNT;
        if (fe->fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess &&
            req.outCount > 0u) {
            fe->fAllow30Bit = (req.flags & GARNET_DISP_CAP_ALLOW_30BIT) != 0u;
            return static_cast<IOItemCount>(req.outCount);
        }
    }
    return garnetaccel::fb_state_mode_count(online);
}

IOReturn late_fb_get_modes(void *self, IODisplayModeID *allDisplayModes) {
    if (!allDisplayModes) return kIOReturnBadArgument;
    LateFbExtra *fe = fb_extra(self);
    const bool online = late_fb_refresh_state(self, fe);
    if (fe->fHasModesFn && fe->fNub) {
        GarnetDispModeReq cntReq {};
        cntReq.abi = GARNET_DISP_MODES_ABI;
        cntReq.op = GARNET_DISP_MODE_OP_COUNT;
        if (fe->fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &cntReq, nullptr, nullptr, nullptr) == kIOReturnSuccess &&
            cntReq.outCount > 0u) {
            GarnetDispModeReq listReq {};
            listReq.abi = GARNET_DISP_MODES_ABI;
            listReq.op = GARNET_DISP_MODE_OP_LIST;
            listReq.count = cntReq.outCount;
            listReq.buf = allDisplayModes;
            listReq.bufLen = static_cast<uint64_t>(cntReq.outCount) * sizeof(IODisplayModeID);
            if (fe->fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &listReq, nullptr, nullptr, nullptr) == kIOReturnSuccess &&
                listReq.outCount > 0u) {
                return kIOReturnSuccess;
            }
        }
    }
    if (!online) return kIOReturnNotReady;
    allDisplayModes[0] = static_cast<IODisplayModeID>(garnetaccel::kFbModeId);
    return kIOReturnSuccess;
}

IOReturn late_fb_get_mode_info(void *self, IODisplayModeID displayMode,
                               IODisplayModeInformation *info) {
    if (!info) return kIOReturnBadArgument;
    LateFbExtra *fe = fb_extra(self);
    const bool online = late_fb_refresh_state(self, fe);
    if (fe->fHasModesFn && fe->fNub) {
        GarnetDispModeInfo mi {};
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_INFO;
        req.modeId = static_cast<int32_t>(displayMode);
        req.buf = &mi;
        req.bufLen = sizeof(mi);
        const IOReturn rc = fe->fNub->callPlatformFunction(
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
    if (!garnetaccel::fb_mode_info(&fe->fSnap, displayMode, &mi)) {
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

UInt64 late_fb_get_pixel_fmts_for_mode(void *, IODisplayModeID, IOIndex) {
    return 0u;
}

IOReturn late_fb_get_pixel_info(void *self, IODisplayModeID displayMode, IOIndex depth,
                                IOPixelAperture aperture, IOPixelInformation *pixelInfo) {
    if (!pixelInfo) return kIOReturnBadArgument;
    LateFbExtra *fe = fb_extra(self);
    const bool online = late_fb_refresh_state(self, fe);
    if (fe->fHasModesFn && fe->fNub) {
        GarnetDispPixelInfo pi {};
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_PIXEL;
        req.modeId = static_cast<int32_t>(displayMode);
        req.depth = static_cast<int32_t>(depth);
        req.aperture = static_cast<int32_t>(aperture);
        req.buf = &pi;
        req.bufLen = sizeof(pi);
        const IOReturn rc = fe->fNub->callPlatformFunction(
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
    if (!garnetaccel::fb_pixel_info(&fe->fSnap, displayMode, depth, aperture, &pi)) {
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

IOReturn late_fb_get_cur_mode(void *self, IODisplayModeID *displayMode, IOIndex *depth) {
    LateFbExtra *fe = fb_extra(self);
    const bool online = late_fb_refresh_state(self, fe);
    if (fe->fHasModesFn && fe->fNub) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_CURRENT;
        if (fe->fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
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

IOReturn late_fb_set_mode(void *self, IODisplayModeID displayMode, IOIndex depth) {
    LateFbExtra *fe = fb_extra(self);
    if (fe->fOps && fe->fOps->trace) {
        fe->fOps->trace(GARNET_DTR_SETMODE, static_cast<uint64_t>(displayMode),
                        static_cast<uint64_t>(depth));
    }
    if (!late_fb_refresh_state(self, fe)) return kIOReturnNotReady;
    if (fe->fHasModesFn && fe->fNub) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_SET;
        req.modeId = static_cast<int32_t>(displayMode);
        req.depth = static_cast<int32_t>(depth);
        const IOReturn rc = fe->fNub->callPlatformFunction(
            GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
        if (rc == kIOReturnSuccess) {
            (void)late_fb_refresh_state(self, fe);
        }
        return rc;
    }
    return garnetaccel::fb_mode_ok(displayMode, depth) ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn late_fb_get_startup_mode(void *self, IODisplayModeID *displayMode, IOIndex *depth) {
    LateFbExtra *fe = fb_extra(self);
    const bool online = late_fb_refresh_state(self, fe);
    if (fe->fHasModesFn && fe->fNub) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_CURRENT;
        if (fe->fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
            if (displayMode) *displayMode = static_cast<IODisplayModeID>(req.value ? req.value : 1ull);
            if (depth) *depth = 0;
            return kIOReturnSuccess;
        }
    }
    if (!online) return kIOReturnNotReady;
    return late_fb_get_cur_mode(self, displayMode, depth);
}

IOReturn late_fb_set_gamma5(void *self, UInt32 channelCount, UInt32 dataCount,
                            UInt32 dataWidth, void *data, bool) {
    if (!data) return kIOReturnBadArgument;
    LateFbExtra *fe = fb_extra(self);
    if (__atomic_load_n(&fe->fStopping, __ATOMIC_ACQUIRE) != 0u ||
        !late_fb_refresh_state(self, fe) || !fe->fNub) {
        return kIOReturnSuccess;
    }
    GarnetDispGammaReq req {};
    req.kind = GARNET_DISP_GAMMA_TABLE;
    req.channelCount = channelCount;
    req.dataCount = dataCount;
    req.dataWidth = dataWidth;
    req.data = data;
    const IOReturn rc = fe->fNub->callPlatformFunction(
        GARNET_DISP_FN_GAMMA, false, &req, nullptr, nullptr, nullptr);
    return (rc == kIOReturnUnsupported) ? kIOReturnSuccess : rc;
}

IOReturn late_fb_set_gamma4(void *self, UInt32 channelCount, UInt32 dataCount,
                            UInt32 dataWidth, void *data) {
    return late_fb_set_gamma5(self, channelCount, dataCount, dataWidth, data, true);
}

IOReturn late_fb_set_clut(void *self, IOColorEntry *colors, UInt32 index,
                          UInt32 numEntries, IOOptionBits options) {
    if (!colors || numEntries == 0u) return kIOReturnBadArgument;
    LateFbExtra *fe = fb_extra(self);
    if (__atomic_load_n(&fe->fStopping, __ATOMIC_ACQUIRE) != 0u ||
        !late_fb_refresh_state(self, fe) || !fe->fNub) {
        return kIOReturnSuccess;
    }
    GarnetDispGammaReq req {};
    req.kind = GARNET_DISP_GAMMA_CLUT;
    req.dataCount = numEntries;
    req.clutIndex = index;
    req.clutOptions = static_cast<uint32_t>(options);
    req.data = colors;
    const IOReturn rc = fe->fNub->callPlatformFunction(
        GARNET_DISP_FN_GAMMA, false, &req, nullptr, nullptr, nullptr);
    return (rc == kIOReturnUnsupported) ? kIOReturnSuccess : rc;
}

IOReturn late_fb_set_attr(void *self, IOSelect attribute, uintptr_t value) {
    IOService *svc = reinterpret_cast<IOService *>(self);
    if (const char *gammaKey = late_fb_gamma_scale_key(attribute)) {
        return svc->setProperty(gammaKey, static_cast<uint64_t>(value), 32)
                   ? kIOReturnSuccess
                   : kIOReturnNotWritable;
    }
    LateFbExtra *fe = fb_extra(self);
    if (garnetaccel::fb_power_attr(attribute)) {
        const uint32_t prev = fe->fPowerState;
        const uint32_t next = (static_cast<uint32_t>(value) > 2u) ? 2u : static_cast<uint32_t>(value);
        const bool stopping = (__atomic_load_n(&fe->fStopping, __ATOMIC_ACQUIRE) != 0u);
        const bool online   = !stopping && late_fb_refresh_state(self, fe);
        const auto evPlan   = garnetaccel::plan_fb_power_events(prev, next);
        if (!stopping && gLate.fbHandleEventFn) {
            if (evPlan.preWillPowerOff) (void)gLate.fbHandleEventFn(self, kIOFBNotifyWillPowerOff, nullptr);
            if (evPlan.preWillSleep)    (void)gLate.fbHandleEventFn(self, kIOFBNotifyWillSleep, reinterpret_cast<void *>(1));
            if (evPlan.preWillPowerOn)  (void)gLate.fbHandleEventFn(self, kIOFBNotifyWillPowerOn, nullptr);
        }
        fe->fPowerState = next;
        const uint32_t eff = garnetaccel::fb_effective_power(fe->fPowerState, fe->fConnPower);
        if (online && fe->fOps && fe->fOps->power) (void)fe->fOps->power(fe->fNub, eff);
        if (!stopping && fe->fOps && fe->fOps->trace) fe->fOps->trace(GARNET_DTR_POWER, eff, fe->fIndex);
        if (!stopping && gLate.fbHandleEventFn) {
            if (evPlan.postDidPowerOff) (void)gLate.fbHandleEventFn(self, kIOFBNotifyDidPowerOff, nullptr);
            if (evPlan.postDidWake)     (void)gLate.fbHandleEventFn(self, kIOFBNotifyDidWake, reinterpret_cast<void *>(1));
            if (evPlan.postDidPowerOn)  (void)gLate.fbHandleEventFn(self, kIOFBNotifyDidPowerOn, nullptr);
        }
        return kIOReturnSuccess;
    }
    if (attribute == garnetaccel::kFbAttrHdrMeta && value != 0u) {
        return kIOReturnUnsupported;
    }
    if (garnetaccel::fb_attr_forwards_to_nub(attribute)) {
        if (!fe->fHasModesFn || !fe->fNub || !late_fb_refresh_state(self, fe)) {
            return kIOReturnUnsupported;
        }
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_CONN_SET;
        req.attr = static_cast<uint32_t>(attribute);
        req.value = static_cast<uint64_t>(value);
        return fe->fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
    }
    using BaseFn = IOReturn (*)(void *, IOSelect, uintptr_t);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbSetAttr);
    return base ? reinterpret_cast<BaseFn>(base)(self, attribute, value) : kIOReturnUnsupported;
}

bool late_fb_query_hw_cursor(LateFbExtra *fe) {
    if (!gLate.slots.fbCursorAvailable || !fe || !fe->fHasCursorFn || !fe->fNub ||
        __atomic_load_n(&fe->fStopping, __ATOMIC_ACQUIRE) != 0u) {
        return false;
    }
    GarnetDispCursorReq req {};
    req.abi = GARNET_DISP_CURSOR_ABI;
    req.op = GARNET_DISP_CURSOR_OP_QUERY;
    return fe->fNub->callPlatformFunction(
               GARNET_DISP_FN_CURSOR, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess &&
           (req.flags & GARNET_DISP_CURSOR_CAP_READY) != 0u;
}

IOReturn late_fb_get_attr(void *self, IOSelect attribute, uintptr_t *value) {
    if (const char *gammaKey = late_fb_gamma_scale_key(attribute)) {
        IOService *svc = reinterpret_cast<IOService *>(self);
        OSNumber *num = OSDynamicCast(OSNumber, svc->getProperty(gammaKey));
        if (!num) return kIOReturnNotReadable;
        if (value) *value = static_cast<uintptr_t>(num->unsigned32BitValue());
        return kIOReturnSuccess;
    }
    uint64_t out = 0u;
    const bool hwCursorReady = (attribute == garnetaccel::kFbAttrHWCursor)
                                   ? late_fb_query_hw_cursor(fb_extra(self))
                                   : false;
    const garnetaccel::FbAttrAction act =
        garnetaccel::fb_attr_with_cursor(attribute, hwCursorReady, &out);
    if (act == garnetaccel::kFbAttrHandled) {
        if (!value) return kIOReturnBadArgument;
        *value = static_cast<uintptr_t>(out);
        return kIOReturnSuccess;
    }
    if (act == garnetaccel::kFbAttrUnsupported) return kIOReturnUnsupported;
    if (garnetaccel::fb_attr_forwards_to_nub(attribute) && attribute != garnetaccel::kFbAttrHdrMeta) {
        LateFbExtra *fe = fb_extra(self);
        if (!fe->fHasModesFn || !fe->fNub || !late_fb_refresh_state(self, fe)) {
            return kIOReturnUnsupported;
        }
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_CONN_GET;
        req.attr = static_cast<uint32_t>(attribute);
        const IOReturn rc = fe->fNub->callPlatformFunction(
            GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
        if (rc == kIOReturnSuccess && value) *value = static_cast<uintptr_t>(req.value);
        return rc;
    }
    using BaseFn = IOReturn (*)(void *, IOSelect, uintptr_t *);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbGetAttr);
    return base ? reinterpret_cast<BaseFn>(base)(self, attribute, value) : kIOReturnUnsupported;
}

IOReturn late_fb_set_cursor_image(void *self, void *cursorImage) {
    LateFbExtra *fe = fb_extra(self);
    if (!fe) return kIOReturnUnsupported;
    __atomic_fetch_add(&fe->fCursorInFlight, 1u, __ATOMIC_SEQ_CST);
    if (!gLate.slots.fbCursorAvailable || !fe->fHasCursorFn || !fe->fNub ||
        !fe->fCursorLock || !fe->fCursorStage ||
        __atomic_load_n(&fe->fStopping, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_fetch_sub(&fe->fCursorInFlight, 1u, __ATOMIC_ACQ_REL);
        return kIOReturnUnsupported;
    }

    using ConvertCursorFn = bool (*)(void *, void *, IOHardwareCursorDescriptor *, IOHardwareCursorInfo *);
    const uintptr_t convFn = parent_slot_fn(kClsFramebuffer, gLate.slots.fbConvertCursor);
    if (!convFn) {
        __atomic_fetch_sub(&fe->fCursorInFlight, 1u, __ATOMIC_ACQ_REL);
        return kIOReturnUnsupported;
    }

    IOLockLock(fe->fCursorLock);
    if (__atomic_load_n(&fe->fStopping, __ATOMIC_ACQUIRE) != 0u || !fe->fCursorStage) {
        IOLockUnlock(fe->fCursorLock);
        __atomic_fetch_sub(&fe->fCursorInFlight, 1u, __ATOMIC_ACQ_REL);
        return kIOReturnUnsupported;
    }

    bzero(fe->fCursorStage, garnetaccel::kFbCursorSlotBytes);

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
    info.hardwareCursorData = reinterpret_cast<UInt8 *>(fe->fCursorStage);

    const bool conv = reinterpret_cast<ConvertCursorFn>(convFn)(self, cursorImage, &desc, &info);
    if (!conv || !garnetaccel::fb_cursor_image_valid(info.cursorWidth, info.cursorHeight)) {
        GarnetDispCursorReq clrReq {};
        clrReq.abi = GARNET_DISP_CURSOR_ABI;
        clrReq.op = GARNET_DISP_CURSOR_OP_CLEAR;
        (void)fe->fNub->callPlatformFunction(
            GARNET_DISP_FN_CURSOR, false, &clrReq, nullptr, nullptr, nullptr);
        IOLockUnlock(fe->fCursorLock);
        __atomic_fetch_sub(&fe->fCursorInFlight, 1u, __ATOMIC_ACQ_REL);
        return kIOReturnUnsupported;
    }

    GarnetDispCursorReq req {};
    req.abi       = GARNET_DISP_CURSOR_ABI;
    req.op        = GARNET_DISP_CURSOR_OP_IMAGE;
    req.width     = info.cursorWidth;
    req.height    = info.cursorHeight;
    req.hotX      = info.cursorHotSpotX;
    req.hotY      = info.cursorHotSpotY;
    req.data      = fe->fCursorStage;
    req.dataBytes = static_cast<uint64_t>(info.cursorWidth) *
                    static_cast<uint64_t>(info.cursorHeight) * 4ull;
    const IOReturn rc = fe->fNub->callPlatformFunction(
        GARNET_DISP_FN_CURSOR, false, &req, nullptr, nullptr, nullptr);
    IOLockUnlock(fe->fCursorLock);
    __atomic_fetch_sub(&fe->fCursorInFlight, 1u, __ATOMIC_ACQ_REL);
    return rc;
}

IOReturn late_fb_set_cursor_state(void *self, SInt32 x, SInt32 y, bool visible) {
    LateFbExtra *fe = fb_extra(self);
    if (!fe) return kIOReturnUnsupported;
    __atomic_fetch_add(&fe->fCursorInFlight, 1u, __ATOMIC_SEQ_CST);
    if (!gLate.slots.fbCursorAvailable || !fe->fHasCursorFn || !fe->fNub ||
        __atomic_load_n(&fe->fStopping, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_fetch_sub(&fe->fCursorInFlight, 1u, __ATOMIC_ACQ_REL);
        return kIOReturnUnsupported;
    }
    GarnetDispCursorReq req {};
    req.abi     = GARNET_DISP_CURSOR_ABI;
    req.op      = GARNET_DISP_CURSOR_OP_STATE;
    req.x       = x;
    req.y       = y;
    req.visible = visible ? 1u : 0u;
    const IOReturn rc = fe->fNub->callPlatformFunction(
        GARNET_DISP_FN_CURSOR, false, &req, nullptr, nullptr, nullptr);
    __atomic_fetch_sub(&fe->fCursorInFlight, 1u, __ATOMIC_ACQ_REL);
    return rc;
}

IOReturn late_fb_set_properties(void *self, OSObject *properties) {
    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    OSObject *hdrObj = dict ? dict->getObject("Garnet,HdrMetaV1") : nullptr;
    OSObject *vrrObj = dict ? dict->getObject("Garnet,VrrEnabled") : nullptr;
    if (!hdrObj && !vrrObj) {
        using BaseFn = IOReturn (*)(void *, OSObject *);
        const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbSetProperties);
        return base ? reinterpret_cast<BaseFn>(base)(self, properties) : kIOReturnUnsupported;
    }
    const bool isAdmin = (kauth_cred_getuid(kauth_cred_get()) == 0u) &&
                         (IOUserClient::clientHasPrivilege(current_task(),
                                                           kIOClientPrivilegeAdministrator) ==
                          kIOReturnSuccess);
    if (!isAdmin) return kIOReturnNotPrivileged;
    LateFbExtra *fe = fb_extra(self);
    if (__atomic_load_n(&fe->fStopping, __ATOMIC_ACQUIRE) != 0u ||
        !fe->fHasModesFn || !fe->fNub || !late_fb_refresh_state(self, fe)) {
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
        const IOReturn vrc = fe->fNub->callPlatformFunction(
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
    return fe->fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
}

IOReturn late_fb_get_timing_info(void *self, IODisplayModeID displayMode,
                                 IOTimingInformation *info) {
    if (!info) return kIOReturnBadArgument;
    LateFbExtra *fe = fb_extra(self);
    if (fe->fHasModesFn && fe->fNub && late_fb_refresh_state(self, fe)) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_TIMING;
        req.modeId = static_cast<int32_t>(displayMode);
        req.buf = info;
        req.bufLen = sizeof(*info);
        return fe->fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
    }
    using BaseFn = IOReturn (*)(void *, IODisplayModeID, IOTimingInformation *);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbGetTimingInfo);
    return base ? reinterpret_cast<BaseFn>(base)(self, displayMode, info) : kIOReturnUnsupported;
}

IOReturn late_fb_validate_timing(void *self, void *description, IOByteCount descripSize) {
    if (!description) return kIOReturnBadArgument;
    LateFbExtra *fe = fb_extra(self);
    if (fe->fHasModesFn && fe->fNub && late_fb_refresh_state(self, fe)) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_VALIDATE;
        req.buf = description;
        req.bufLen = static_cast<uint64_t>(descripSize);
        return fe->fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
    }
    using BaseFn = IOReturn (*)(void *, void *, IOByteCount);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbValidateTiming);
    return base ? reinterpret_cast<BaseFn>(base)(self, description, descripSize) : kIOReturnUnsupported;
}

IOReturn late_fb_set_detailed_timings(void *self, OSArray *array) {
    LateFbExtra *fe = fb_extra(self);
    if (fe->fHasModesFn && fe->fNub && (array == nullptr || late_fb_refresh_state(self, fe))) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_INSTALL;
        req.buf = array;
        const IOReturn rc = fe->fNub->callPlatformFunction(
            GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
        IOService *svc = reinterpret_cast<IOService *>(self);
        if (req.outObj) {
            auto *filtered = static_cast<OSArray *>(req.outObj);
            svc->setProperty(kIOFBDetailedTimingsKey, filtered);
            filtered->release();
        } else {
            svc->removeProperty(kIOFBDetailedTimingsKey);
        }
        return rc;
    }
    using BaseFn = IOReturn (*)(void *, OSArray *);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbSetDetailedTimings);
    return base ? reinterpret_cast<BaseFn>(base)(self, array) : kIOReturnUnsupported;
}

IOItemCount late_fb_get_conn_count(void *) {
    return 1u;
}

IOReturn late_fb_set_attr_conn(void *self, IOIndex connectIndex, IOSelect attribute, uintptr_t value) {
    LateFbExtra *fe = fb_extra(self);
    if (connectIndex == 0 && garnetaccel::fb_power_attr(attribute)) {
        fe->fConnPower = static_cast<uint32_t>(value);
        const bool stopping = (__atomic_load_n(&fe->fStopping, __ATOMIC_ACQUIRE) != 0u);
        const bool online = !stopping && late_fb_refresh_state(self, fe);
        const uint32_t eff = garnetaccel::fb_effective_power(fe->fPowerState, fe->fConnPower);
        if (online && fe->fOps && fe->fOps->power) (void)fe->fOps->power(fe->fNub, eff);
        return kIOReturnSuccess;
    }
    if (connectIndex == 0 && attribute == garnetaccel::kFbAttrHdrMeta && value != 0u) {
        return kIOReturnUnsupported;
    }
    if (connectIndex == 0 && fe->fHasModesFn && fe->fNub && late_fb_refresh_state(self, fe)) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_CONN_SET;
        req.attr = static_cast<uint32_t>(attribute);
        req.value = static_cast<uint64_t>(value);
        const IOReturn rc = fe->fNub->callPlatformFunction(
            GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr);
        if (rc == kIOReturnSuccess || garnetaccel::fb_attr_forwards_to_nub(attribute)) {
            return rc;
        }
    }
    if (connectIndex == 0 && garnetaccel::fb_attr_forwards_to_nub(attribute)) {
        return kIOReturnUnsupported;
    }
    using BaseFn = IOReturn (*)(void *, IOIndex, IOSelect, uintptr_t);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbSetAttrConn);
    return base ? reinterpret_cast<BaseFn>(base)(self, connectIndex, attribute, value) : kIOReturnUnsupported;
}

IOReturn late_fb_get_attr_conn(void *self, IOIndex connectIndex, IOSelect attribute, uintptr_t *value) {
    LateFbExtra *fe = fb_extra(self);
    const bool online = late_fb_refresh_state(self, fe);
    uint64_t out = 0u;
    const garnetaccel::FbAttrAction act = garnetaccel::fb_connection_attr_state(
        connectIndex, attribute, online, online ? fe->fSnap.edidLen : 0u, &out);
    if (act == garnetaccel::kFbAttrHandled) {
        if (value && attribute != garnetaccel::kFbAttrHLDDC) {
            *value = static_cast<uintptr_t>(out);
        }
        return kIOReturnSuccess;
    }
    if (act == garnetaccel::kFbAttrUnsupported) return kIOReturnUnsupported;
    if (connectIndex == 0 && online && fe->fHasModesFn && fe->fNub) {
        GarnetDispModeReq req {};
        req.abi = GARNET_DISP_MODES_ABI;
        req.op = GARNET_DISP_MODE_OP_CONN_GET;
        req.attr = static_cast<uint32_t>(attribute);
        if (fe->fNub->callPlatformFunction(GARNET_DISP_FN_MODES, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
            if (value) *value = static_cast<uintptr_t>(req.value);
            return kIOReturnSuccess;
        }
    }
    using BaseFn = IOReturn (*)(void *, IOIndex, IOSelect, uintptr_t *);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbGetAttrConn);
    return base ? reinterpret_cast<BaseFn>(base)(self, connectIndex, attribute, value) : kIOReturnUnsupported;
}

bool late_fb_has_ddc(void *self, IOIndex connectIndex) {
    LateFbExtra *fe = fb_extra(self);
    const bool online = late_fb_refresh_state(self, fe);
    return garnetaccel::fb_has_ddc_state(connectIndex, online, online ? fe->fSnap.edidLen : 0u);
}

IOReturn late_fb_get_ddc_block(void *self, IOIndex connectIndex, UInt32 blockNumber,
                               IOSelect blockType, IOOptionBits,
                               UInt8 *data, IOByteCount *length) {
    if (!data || !length) return kIOReturnBadArgument;
    LateFbExtra *fe = fb_extra(self);
    if (!late_fb_refresh_state(self, fe)) return kIOReturnUnsupported;
    uint64_t len = static_cast<uint64_t>(*length);
    if (!garnetaccel::fb_ddc_block(&fe->fSnap, connectIndex, blockNumber, blockType, data, &len)) {
        return kIOReturnUnsupported;
    }
    *length = static_cast<IOByteCount>(len);
    return kIOReturnSuccess;
}

IOReturn late_fb_register_irq(void *self, IOSelect interruptType,
                              IOFBInterruptProc proc, OSObject *target, void *ref,
                              void **interruptRef) {
    LateFbExtra *fe = fb_extra(self);
    if (interruptType == kIOFBConnectInterruptType || interruptType == kIOFBVBLInterruptType) {
        if (!proc || !target || !interruptRef) return kIOReturnBadArgument;
        if (__atomic_load_n(&fe->fStopping, __ATOMIC_ACQUIRE) != 0u || !fe->fNub) {
            return kIOReturnNotReady;
        }
        GarnetDispIrqReg reg {};
        reg.action = 1u;
        reg.enabled = 1u;
        reg.proc = reinterpret_cast<GarnetDispIrqProc>(proc);
        reg.target = target;
        reg.ref = ref;
        const bool isVbl = (interruptType == kIOFBVBLInterruptType);
        const IOReturn rc = fe->fNub->callPlatformFunction(
            isVbl ? GARNET_DISP_FN_VBL_IRQ : GARNET_DISP_FN_IRQ,
            false, &reg, nullptr, nullptr, nullptr);
        if (rc != kIOReturnSuccess) return rc;
        *interruptRef = isVbl ? static_cast<void *>(&fe->fVblIrqToken)
                              : static_cast<void *>(&fe->fConnectIrqToken);
        return kIOReturnSuccess;
    }
    using BaseFn = IOReturn (*)(void *, IOSelect, IOFBInterruptProc, OSObject *, void *, void **);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbRegisterIrq);
    return base ? reinterpret_cast<BaseFn>(base)(self, interruptType, proc, target, ref, interruptRef)
                : kIOReturnUnsupported;
}

IOReturn late_fb_unregister_irq(void *self, void *interruptRef) {
    LateFbExtra *fe = fb_extra(self);
    if (interruptRef == &fe->fConnectIrqToken || interruptRef == &fe->fVblIrqToken) {
        if (fe->fNub) {
            GarnetDispIrqReg reg {};
            reg.action = 0u;
            const char *fn = (interruptRef == &fe->fVblIrqToken) ? GARNET_DISP_FN_VBL_IRQ : GARNET_DISP_FN_IRQ;
            (void)fe->fNub->callPlatformFunction(fn, false, &reg, nullptr, nullptr, nullptr);
        }
        return kIOReturnSuccess;
    }
    using BaseFn = IOReturn (*)(void *, void *);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbUnregisterIrq);
    return base ? reinterpret_cast<BaseFn>(base)(self, interruptRef) : kIOReturnUnsupported;
}

IOReturn late_fb_set_irq_state(void *self, void *interruptRef, UInt32 state) {
    LateFbExtra *fe = fb_extra(self);
    if (interruptRef == &fe->fConnectIrqToken || interruptRef == &fe->fVblIrqToken) {
        if (fe->fNub) {
            GarnetDispIrqReg reg {};
            reg.action = 2u;
            reg.enabled = state ? 1u : 0u;
            const char *fn = (interruptRef == &fe->fVblIrqToken) ? GARNET_DISP_FN_VBL_IRQ : GARNET_DISP_FN_IRQ;
            return fe->fNub->callPlatformFunction(fn, false, &reg, nullptr, nullptr, nullptr);
        }
        return kIOReturnSuccess;
    }
    using BaseFn = IOReturn (*)(void *, void *, UInt32);
    const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbSetIrqState);
    return base ? reinterpret_cast<BaseFn>(base)(self, interruptRef, state) : kIOReturnUnsupported;
}

IOReturn late_fb_do_i2c_request(void *self, UInt32 bus, struct IOI2CBusTiming *timing,
                                struct IOI2CRequest *request) {
    if (!request) return kIOReturnBadArgument;
    LateFbExtra *fe = fb_extra(self);
    if (!fe || __atomic_load_n(&fe->fStopping, __ATOMIC_ACQUIRE) != 0u || !fe->fNub) {
        return kIOReturnNotReady;
    }
    GarnetDispDdcReq req {};
    req.abi = GARNET_DISP_DDC_ABI;
    req.op = GARNET_DISP_DDC_OP_I2C_REQ;
    req.bus = static_cast<uint32_t>(bus);
    req.obj = request;
    const IOReturn rc = fe->fNub->callPlatformFunction(
        GARNET_DISP_FN_DDC, false, &req, nullptr, nullptr, nullptr);
    if (rc == kIOReturnUnsupported) {
        using BaseFn = IOReturn (*)(void *, UInt32, struct IOI2CBusTiming *, struct IOI2CRequest *);
        const uintptr_t base = parent_slot_fn(kClsFramebuffer, gLate.slots.fbDoI2CRequest);
        return base ? reinterpret_cast<BaseFn>(base)(self, bus, timing, request) : kIOReturnUnsupported;
    }
    return rc;
}

// ---- 15-class dynamic slot resolver + override table builder ----

constexpr uint32_t kMaxOverridesPerClass = 48u;

struct OverrideScratch {
    uint16_t  ovrSlots[kAccelClassCount][kMaxOverridesPerClass];
    uintptr_t ovrFns[kAccelClassCount][kMaxOverridesPerClass];
    uint32_t  ovrCounts[kAccelClassCount];
    uint16_t  accPure[17];
    uint16_t  emPure[4];
    uint16_t  dmPure[2];
    uint16_t  mmPure[3];
    uint16_t  vmPure[3];
    uint16_t  resPure[7];
    uint16_t  ctxPure[2];
    uint16_t  subPure[5];
    uint16_t  fbPure[8];
};

bool populate_15_class_overrides(const uint8_t *accNl, uint32_t accNsyms,
                                 const uint8_t *accStr, uint32_t accStrSize,
                                 const uint8_t *gfxNl, uint32_t gfxNsyms,
                                 const uint8_t *gfxStr, uint32_t gfxStrSize,
                                 uint64_t slide,
                                 uintptr_t pureVirtAddr,
                                 const AccelResolvedLayout &resolvedLayout,
                                 ObservedClassBinding bindings[kAccelClassCount],
                                 OverrideScratch *ov,
                                 AccelResolvedSlots &outSlots,
                                 bool allowIoreport = true) {
    bzero(ov, sizeof(*ov));
    outSlots = AccelResolvedSlots {};

    auto discoverClsPure = [&](uint32_t clsIdx, uint16_t *dst, uint32_t expected) -> bool {
        uint32_t got = 0u;
        return discover_pure_virtual_slots(bindings[clsIdx].liveVtWithHdr,
                                           resolvedLayout.classes[clsIdx].nSlots,
                                           pureVirtAddr, dst, expected, got) &&
               got == expected;
    };

    if (!discoverClsPure(kClsAccelerator,    ov->accPure, 17u) ||
        !discoverClsPure(kClsEventMachine,   ov->emPure,   4u) ||
        !discoverClsPure(kClsDisplayMachine, ov->dmPure,   2u) ||
        !discoverClsPure(kClsMemoryMap,      ov->mmPure,   3u) ||
        !discoverClsPure(kClsVidMemory,      ov->vmPure,   3u) ||
        !discoverClsPure(kClsResource,       ov->resPure,  7u) ||
        !discoverClsPure(kCls2DContext,      ov->ctxPure,  2u) ||
        !discoverClsPure(kClsSubmitter,      ov->subPure,  5u) ||
        !discoverClsPure(kClsFramebuffer,    ov->fbPure,   8u)) {
        return false;
    }

    auto resolveSym = [&](uint32_t clsIdx, const char *sym, int32_t fallback, uint16_t &dst) -> bool {
        const bool isAcc = (kAccel15ClassSpecs[clsIdx].owner == kOwnerIOAccel2);
        const uint8_t *nl = isAcc ? accNl : gfxNl;
        const uint32_t ns = isAcc ? accNsyms : gfxNsyms;
        const uint8_t *st = isAcc ? accStr : gfxStr;
        const uint32_t ss = isAcc ? accStrSize : gfxStrSize;
        const uint32_t nslots = resolvedLayout.classes[clsIdx].nSlots;
        return resolve_vtable_slot_checked(
            nl, ns, st, ss, slide, bindings[clsIdx].liveVtWithHdr, nslots,
            sym, resolvedLayout.fromDynamicDiscovery, fallback, dst);
    };

    const int32_t accDelta  = static_cast<int32_t>(resolvedLayout.classes[kClsAccelerator].nSlots) - 350;
    const int32_t cmdqDelta = static_cast<int32_t>(resolvedLayout.classes[kClsCommandQueue].nSlots) - 337;
    const int32_t pipeDelta = static_cast<int32_t>(resolvedLayout.classes[kClsDisplayPipe].nSlots) - 306;

    if (!resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator24freeEv", 18, outSlots.accelFree) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator25startEP9IOService", 184, outSlots.accelStart) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator24stopEP9IOService", 185, outSlots.accelStop) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator213newUserClientEP4taskPvjPP12IOUserClient", 239, outSlots.accelNewUC4) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator214submitSwapCopyEP12IOAccelEventP16IOAccelResource2S3_", 309 + accDelta, outSlots.accelSubmitSwapCopy) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator215systemWillSleepEv", 315 + accDelta, outSlots.accelWillSleep) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator213systemDidWakeEv", 316 + accDelta, outSlots.accelDidWake) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator219newSharedUserClientEv", 322 + accDelta, outSlots.accelNewSharedUC) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator214newDisplayPipeEv", 329 + accDelta, outSlots.accelNewDisplayPipe) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator213newStatisticsEv", 336 + accDelta, outSlots.accelNewStatistics) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator225describeDriverAllocationsEP21IOAccelAllocationInfo", 347 + accDelta, outSlots.accelDescribeAllocs) ||
        !resolveSym(kClsAccelerator, "__ZN22IOGraphicsAccelerator215newCommandQueueEv", 348 + accDelta, outSlots.accelNewCommandQueue)) {
        return false;
    }
    if (outSlots.accelStart == 0u || outSlots.accelNewUC4 == 0u ||
        outSlots.accelStop != static_cast<uint16_t>(outSlots.accelStart + 1u) ||
        static_cast<uint32_t>(outSlots.accelStop) >= resolvedLayout.classes[kClsAccelerator].nSlots) {
        return false;
    }
    outSlots.accelProbe  = static_cast<uint16_t>(outSlots.accelStart - 1u);
    outSlots.accelNewUC5 = static_cast<uint16_t>(outSlots.accelNewUC4 - 1u);

    if (!resolveSym(kClsEventMachine, "__ZN24IOAccelEventMachineFast24initEP22IOGraphicsAccelerator2ji", 35, outSlots.emInit) ||
        !resolveSym(kClsEventMachine, "__ZN20IOAccelEventMachine219setStampBaseAddressEPVj", 38, outSlots.emSetStampBase) ||
        !resolveSym(kClsEventMachine, "__ZN24IOAccelEventMachineFast212eventTimeoutEi", 68, outSlots.emEventTimeout) ||
        !resolveSym(kClsEventMachine, "__ZN20IOAccelEventMachine220enableStampInterruptEi", 72, outSlots.emEnableStampIrq) ||
        !resolveSym(kClsEventMachine, "__ZN20IOAccelEventMachine221disableStampInterruptEi", 73, outSlots.emDisableStampIrq)) {
        return false;
    }

    uint16_t resGetInfoSlot = 0u;
    if (!resolveSym(kClsMemoryMap, "__ZN16IOAccelMemoryMap4freeEv", 18, outSlots.mmFree) ||
        !resolveSym(kClsVidMemory, "__ZN16IOAccelVidMemory4freeEv", 18, outSlots.vmFree) ||
        !resolveSym(kClsVidMemory, "__ZN16IOAccelVidMemory12setPurgeableEjPj", 44, outSlots.vmSetPurgeable) ||
        !resolveSym(kClsResource, "__ZN16IOAccelResource24freeEv", 18, outSlots.resFree) ||
        !resolveSym(kClsResource, "__ZN16IOAccelResource210initializeEP22IOAccelNewResourceArgsy", 40, outSlots.resInitialize) ||
        !resolveSym(kClsResource, "__ZN16IOAccelResource27prepareEv", 46, outSlots.resPrepare) ||
        !resolveSym(kClsResource, "__ZN16IOAccelResource28completeEv", 47, outSlots.resComplete) ||
        !resolveSym(kClsResource, "__ZN16IOAccelResource215getResourceInfoEP32IOAccelGetResourceInfoReturnDataPj", 53, resGetInfoSlot)) {
        return false;
    }
    // Non-exported pageon (55) and pageoff (57) sit strictly between exported getResourceInfo (53)
    // and pure rebuildPagingBuffer (58 = ov->resPure[0]); fail closed if that 5-slot bracket drifts.
    const uint32_t resNSlots = resolvedLayout.classes[kClsResource].nSlots;
    if (ov->resPure[0] != static_cast<uint16_t>(resGetInfoSlot + 5u) ||
        static_cast<uint32_t>(resGetInfoSlot + 4u) >= resNSlots) {
        return false;
    }
    outSlots.resPageon  = static_cast<uint16_t>(resGetInfoSlot + 2u);
    outSlots.resPageoff = static_cast<uint16_t>(resGetInfoSlot + 4u);

    // externalMethod / clientClose / clientMemoryForType live in IOUserClient's base
    // slot range (never shifted by leaf tail deltas). Resolve each by symbol across
    // IOUserClient subclasses and fail closed on mismatch under dynamic discovery.
    uint16_t shucCloseSlot = 0u;
    uint16_t cmdqCloseSlot = 0u;
    uint16_t ctxMemSlot = 0u;
    if (!resolveSym(kClsSharedUC, "__ZN24IOAccelSharedUserClient214externalMethodEjP25IOExternalMethodArgumentsP24IOExternalMethodDispatchP8OSObjectPv",
                    266, outSlots.sharedUcExtMethod) ||
        !resolveSym(kClsSharedUC, "__ZN24IOAccelSharedUserClient211clientCloseEv",
                    286, shucCloseSlot) ||
        !resolveSym(kClsCommandQueue, "__ZN19IOAccelCommandQueue11clientCloseEv",
                    286, cmdqCloseSlot) ||
        !resolveSym(kCls2DContext, "__ZN15IOAccelContext219clientMemoryForTypeEjPjPP18IOMemoryDescriptor",
                    292, ctxMemSlot) ||
        shucCloseSlot != cmdqCloseSlot) {
        return false;
    }

    outSlots.cmdqGetOwningTask   = ov->subPure[0];
    outSlots.cmdqGetGPUTask      = ov->subPure[1];
    outSlots.cmdqGetOwningTaskPid = ov->subPure[2];
    outSlots.cmdqAffectedByReset = ov->subPure[3];
    outSlots.cmdqShouldNoop      = ov->subPure[4];
    const uint32_t cmdqNSlots = resolvedLayout.classes[kClsCommandQueue].nSlots;
    if (cmdqNSlots < 32u ||
        !resolveSym(kClsCommandQueue, "__ZN19IOAccelCommandQueue17commandQueueStartEv", 316 + cmdqDelta, outSlots.cmdqStart) ||
        !resolveSym(kClsCommandQueue, "__ZN19IOAccelCommandQueue27processSegmentKernelCommandEP26IOAccelSegmentResourceListPK20IOAccelKernelCommandS4_",
                    321 + cmdqDelta, outSlots.cmdqProcSegCmd) ||
        !resolveSym(kClsCommandQueue, "__ZN19IOAccelCommandQueue16parseSegmentListEP14IOAccelShared2PK32IOAccelSegmentResourceListHeaderP18IOAccelDeviceShmem",
                    326 + cmdqDelta, outSlots.cmdqParseSegList) ||
        !resolveSym(kClsCommandQueue, "__ZN19IOAccelCommandQueue22canSubmitCommandBufferEv",
                    335 + cmdqDelta, outSlots.cmdqCanSubmit) ||
        !resolveSym(kClsCommandQueue, "__ZN19IOAccelCommandQueue24pauseSubmitCommandBufferEv",
                    336 + cmdqDelta, outSlots.cmdqPauseSubmit)) {
        return false;
    }

    if (!resolveSym(kClsDisplayPipe, "__ZN18IOAccelDisplayPipe23initFramebufferResourceEjP16IOAccelResource2", 267 + pipeDelta, outSlots.pipeInitFbRes) ||
        !resolveSym(kClsDisplayPipe, "__ZN18IOAccelDisplayPipe19validateTransactionEP30IOAccelDisplayPipeTransaction2", 276 + pipeDelta, outSlots.pipeValidateTxn) ||
        !resolveSym(kClsDisplayPipe, "__ZN18IOAccelDisplayPipe18performTransactionEP30IOAccelDisplayPipeTransaction2", 277 + pipeDelta, outSlots.pipePerformTxn) ||
        !resolveSym(kClsDisplayPipe, "__ZN18IOAccelDisplayPipe21isTransactionCompleteEP30IOAccelDisplayPipeTransaction2", 278 + pipeDelta, outSlots.pipeIsTxnComplete) ||
        !resolveSym(kClsDisplayPipe, "__ZN18IOAccelDisplayPipe17submitTransactionEP30IOAccelDisplayPipeTransaction2", 279 + pipeDelta, outSlots.pipeSubmitTxn) ||
        !resolveSym(kClsDisplayPipe, "__ZN18IOAccelDisplayPipe6triageEPPcPy", 295 + pipeDelta, outSlots.pipeTriage)) {
        return false;
    }

    if (!resolveSym(kClsStatistics, "__ZN18IOAccelStatistics221writePerformanceStatsEP12OSDictionaryb", 36, outSlots.statsWritePerf)) {
        return false;
    }
    // Optional IOReport overrides (slots 39/40/41): skip cleanly if disabled or absent.
    const bool iorepSlotsOk = allowIoreport &&
        resolveSym(kClsStatistics, "__ZN18IOAccelStatistics213setupChannelsEv", 39, outSlots.statsSetupChannels) &&
        resolveSym(kClsStatistics, "__ZN18IOAccelStatistics215configureReportEP19IOReportChannelListjPvS2_", 40, outSlots.statsConfigureReport) &&
        resolveSym(kClsStatistics, "__ZN18IOAccelStatistics212updateReportEP19IOReportChannelListjPvS2_", 41, outSlots.statsUpdateReport);
    outSlots.ioreportAvailable = iorepSlotsOk;
    if (!iorepSlotsOk) {
        outSlots.statsSetupChannels   = 0u;
        outSlots.statsConfigureReport = 0u;
        outSlots.statsUpdateReport    = 0u;
    }

    outSlots.subFree = outSlots.accelFree;
    if (!resolveSym(kClsSubmitter, "__ZN17IOAccelSubmitter25startEP9IOService", 184, outSlots.subStart) ||
        !resolveSym(kClsSubmitter, "__ZN17IOAccelSubmitter24stopEP9IOService", 185, outSlots.subStop)) {
        return false;
    }
    const uint32_t subNSlots = resolvedLayout.classes[kClsSubmitter].nSlots;
    const int32_t subSerCand = static_cast<int32_t>(outSlots.subStart) - 89;
    if (outSlots.subStart != outSlots.accelStart || outSlots.subStop != outSlots.accelStop ||
        subSerCand < 0 ||
        static_cast<uint32_t>(outSlots.accelProbe) >= subNSlots ||
        static_cast<uint32_t>(subSerCand) >= subNSlots ||
        static_cast<uint32_t>(outSlots.sharedUcExtMethod) >= subNSlots ||
        static_cast<uint32_t>(shucCloseSlot) >= subNSlots ||
        static_cast<uint32_t>(ctxMemSlot) >= subNSlots ||
        bindings[kClsAccelerator].liveVtWithHdr[kVtableHeaderPtrs + outSlots.accelProbe] !=
            bindings[kClsSubmitter].liveVtWithHdr[kVtableHeaderPtrs + outSlots.accelProbe] ||
        bindings[kClsAccelerator].liveVtWithHdr[kVtableHeaderPtrs + static_cast<uint32_t>(subSerCand)] !=
            bindings[kClsSubmitter].liveVtWithHdr[kVtableHeaderPtrs + static_cast<uint32_t>(subSerCand)]) {
        return false;
    }
    outSlots.subSerializeProps   = static_cast<uint16_t>(subSerCand);
    outSlots.subExtMethod        = outSlots.sharedUcExtMethod;
    outSlots.subClientClose      = shucCloseSlot;
    outSlots.subClientMemForType = ctxMemSlot;

    if (!resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer5startEP9IOService", 184, outSlots.fbStart) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer4stopEP9IOService", static_cast<int32_t>(outSlots.fbStart) + 1, outSlots.fbStop) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer12doI2CRequestEjP14IOI2CBusTimingP12IOI2CRequest", 271, outSlots.fbDoI2CRequest) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer13setGammaTableEjjjPvb", 273, outSlots.fbSetGammaTable5) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer12getVRAMRangeEv", static_cast<int32_t>(ov->fbPure[0]) + 1, outSlots.fbGetVRAMRange) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer16enableControllerEv", static_cast<int32_t>(ov->fbPure[0]) + 2, outSlots.fbEnableController) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer14setDisplayModeEii", static_cast<int32_t>(ov->fbPure[7]) + 1, outSlots.fbSetDisplayMode) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer21getStartupDisplayModeEPiS0_", static_cast<int32_t>(ov->fbPure[7]) + 4, outSlots.fbGetStartupMode) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer18setCLUTWithEntriesEP12IOColorEntryjjj", static_cast<int32_t>(ov->fbPure[7]) + 5, outSlots.fbSetCLUT) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer13setGammaTableEjjjPv", static_cast<int32_t>(ov->fbPure[7]) + 6, outSlots.fbSetGammaTable4) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer12setAttributeEjm", static_cast<int32_t>(ov->fbPure[7]) + 7, outSlots.fbSetAttr) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer12getAttributeEjPm", static_cast<int32_t>(ov->fbPure[7]) + 8, outSlots.fbGetAttr) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer27getTimingInfoForDisplayModeEiP19IOTimingInformation", static_cast<int32_t>(ov->fbPure[7]) + 9, outSlots.fbGetTimingInfo) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer22validateDetailedTimingEPvy", static_cast<int32_t>(ov->fbPure[7]) + 10, outSlots.fbValidateTiming) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer18setDetailedTimingsEP7OSArray", static_cast<int32_t>(ov->fbPure[7]) + 11, outSlots.fbSetDetailedTimings) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer18getConnectionCountEv", static_cast<int32_t>(ov->fbPure[7]) + 12, outSlots.fbGetConnCount) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer25setAttributeForConnectionEijm", static_cast<int32_t>(ov->fbPure[7]) + 13, outSlots.fbSetAttrConn) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer25getAttributeForConnectionEijPm", static_cast<int32_t>(ov->fbPure[7]) + 14, outSlots.fbGetAttrConn) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer13hasDDCConnectEi", static_cast<int32_t>(ov->fbPure[7]) + 26, outSlots.fbHasDDC) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer11getDDCBlockEijjjPhPy", static_cast<int32_t>(ov->fbPure[7]) + 27, outSlots.fbGetDDCBlock) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer24registerForInterruptTypeEjPFvP8OSObjectPvES1_S2_PS2_", static_cast<int32_t>(ov->fbPure[7]) + 28, outSlots.fbRegisterIrq) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer19unregisterInterruptEPv", static_cast<int32_t>(ov->fbPure[7]) + 29, outSlots.fbUnregisterIrq) ||
        !resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer17setInterruptStateEPvj", static_cast<int32_t>(ov->fbPure[7]) + 30, outSlots.fbSetIrqState)) {
        return false;
    }
    {
        const uint32_t fbNSlots = resolvedLayout.classes[kClsFramebuffer].nSlots;
        const int32_t fbSetPropsCand = static_cast<int32_t>(outSlots.fbStart) - 88;
        if (!resolveSym(kClsFramebuffer, "__ZN13IOFramebuffer13setPropertiesEP8OSObject",
                        fbSetPropsCand, outSlots.fbSetProperties)) {
            // IORegistryEntry::setProperties sits immediately after serializeProperties (slot 95 -> 96)
            // when inherited without a local IOGraphicsFamily symbol override.
            const uint32_t serSlot = outSlots.subSerializeProps;
            if (fbSetPropsCand < 0 ||
                static_cast<uint32_t>(fbSetPropsCand) != serSlot + 1u ||
                static_cast<uint32_t>(fbSetPropsCand) >= fbNSlots ||
                serSlot >= fbNSlots ||
                bindings[kClsFramebuffer].liveVtWithHdr[kVtableHeaderPtrs + serSlot] !=
                    bindings[kClsAccelerator].liveVtWithHdr[kVtableHeaderPtrs + serSlot] ||
                bindings[kClsFramebuffer].liveVtWithHdr[kVtableHeaderPtrs + static_cast<uint32_t>(fbSetPropsCand)] == 0u ||
                bindings[kClsFramebuffer].liveVtWithHdr[kVtableHeaderPtrs + static_cast<uint32_t>(fbSetPropsCand)] == pureVirtAddr) {
                return false;
            }
            outSlots.fbSetProperties = static_cast<uint16_t>(fbSetPropsCand);
        }
    }
    {
        // Optional DCN hardware cursor slots: strictly resolved from IOGraphicsFamily
        // LC_SYMTAB + live IOFramebuffer vtable (zero guessed slot numbers, fail-closed).
        const FbCursorSlots curSlots = resolve_fb_cursor_slots(
            gfxNl, gfxNsyms, gfxStr, gfxStrSize, slide,
            bindings[kClsFramebuffer].liveVtWithHdr,
            resolvedLayout.classes[kClsFramebuffer].nSlots);
        outSlots.fbCursorAvailable = curSlots.available;
        outSlots.fbConvertCursor   = curSlots.convertCursor;
        outSlots.fbSetCursorImage  = curSlots.setCursorImage;
        outSlots.fbSetCursorState  = curSlots.setCursorState;
    }

    auto add = [&](uint32_t c, uint16_t slot, auto fnPtr) -> bool {
        const uint32_t k = ov->ovrCounts[c];
        if (k >= kMaxOverridesPerClass) return false;
        ov->ovrSlots[c][k] = slot;
        ov->ovrFns[c][k] = reinterpret_cast<uintptr_t>(fnPtr);
        ov->ovrCounts[c] = k + 1u;
        return true;
    };

#define GARNET_ADD_OSDEFINE(C) \
    if (!add((C), 0u, &late_cls_d1<(C)>) || \
        !add((C), 1u, &late_cls_d0<(C)>) || \
        !add((C), 7u, &late_cls_get_metaclass<(C)>)) return false

    GARNET_ADD_OSDEFINE(0u);
    GARNET_ADD_OSDEFINE(1u);
    GARNET_ADD_OSDEFINE(2u);
    GARNET_ADD_OSDEFINE(3u);
    GARNET_ADD_OSDEFINE(4u);
    GARNET_ADD_OSDEFINE(5u);
    GARNET_ADD_OSDEFINE(6u);
    GARNET_ADD_OSDEFINE(7u);
    GARNET_ADD_OSDEFINE(8u);
    GARNET_ADD_OSDEFINE(9u);
    GARNET_ADD_OSDEFINE(10u);
    GARNET_ADD_OSDEFINE(11u);
    GARNET_ADD_OSDEFINE(12u);
    GARNET_ADD_OSDEFINE(13u);
    GARNET_ADD_OSDEFINE(14u);
#undef GARNET_ADD_OSDEFINE

    // [0] GarnetAccelerator (30 method overrides + 3 OSDefine = 33)
    if (!add(kClsAccelerator, outSlots.accelFree,           &late_accel_free) ||
        !add(kClsAccelerator, outSlots.accelProbe,          &late_accel_probe) ||
        !add(kClsAccelerator, outSlots.accelStart,          &late_accel_start) ||
        !add(kClsAccelerator, outSlots.accelNewUC5,         &late_accel_new_uc5) ||
        !add(kClsAccelerator, outSlots.accelNewUC4,         &late_accel_new_uc4) ||
        !add(kClsAccelerator, ov->accPure[0],               &late_accel_stamp_mem) ||
        !add(kClsAccelerator, ov->accPure[1],               &late_accel_new_em) ||
        !add(kClsAccelerator, ov->accPure[2],               &late_accel_new_user_task) ||
        !add(kClsAccelerator, outSlots.accelSubmitSwapCopy, &late_accel_submit_swap_copy) ||
        !add(kClsAccelerator, ov->accPure[3],               &late_accel_populate_cfg) ||
        !add(kClsAccelerator, ov->accPure[4],               &late_accel_configure) ||
        !add(kClsAccelerator, ov->accPure[5],               &late_accel_teardown) ||
        !add(kClsAccelerator, ov->accPure[6],               &late_accel_new_kern_task) ||
        !add(kClsAccelerator, outSlots.accelWillSleep,      &late_accel_will_sleep) ||
        !add(kClsAccelerator, outSlots.accelDidWake,        &late_accel_did_wake) ||
        !add(kClsAccelerator, ov->accPure[7],               &late_accel_new_disp_machine) ||
        !add(kClsAccelerator, outSlots.accelNewSharedUC,    &late_accel_new_shared_uc) ||
        !add(kClsAccelerator, ov->accPure[8],               &late_accel_new_gl_ctx) ||
        !add(kClsAccelerator, ov->accPure[9],               &late_accel_new_cl_ctx) ||
        !add(kClsAccelerator, ov->accPure[10],              &late_accel_new_surface) ||
        !add(kClsAccelerator, ov->accPure[11],              &late_accel_new_2d_ctx) ||
        !add(kClsAccelerator, ov->accPure[12],              &late_accel_new_video_ctx) ||
        !add(kClsAccelerator, outSlots.accelNewDisplayPipe, &late_accel_new_disp_pipe) ||
        !add(kClsAccelerator, ov->accPure[13],              &late_accel_new_sys_mem) ||
        !add(kClsAccelerator, ov->accPure[14],              &late_accel_new_vid_mem) ||
        !add(kClsAccelerator, ov->accPure[15],              &late_accel_new_resource) ||
        !add(kClsAccelerator, outSlots.accelNewStatistics,  &late_accel_new_statistics) ||
        !add(kClsAccelerator, ov->accPure[16],              &late_accel_new_mem_map) ||
        !add(kClsAccelerator, outSlots.accelDescribeAllocs, &late_accel_describe_allocs) ||
        !add(kClsAccelerator, outSlots.accelNewCommandQueue,&late_accel_new_cmd_queue)) {
        return false;
    }

    // [1] GarnetEventMachine
    if (!add(kClsEventMachine, outSlots.emInit,            &late_em_init) ||
        !add(kClsEventMachine, outSlots.emEventTimeout,    &late_em_event_timeout) ||
        !add(kClsEventMachine, outSlots.emEnableStampIrq,  &late_em_enable_irq) ||
        !add(kClsEventMachine, outSlots.emDisableStampIrq, &late_em_disable_irq) ||
        !add(kClsEventMachine, ov->emPure[0],              &late_em_write_stamp) ||
        !add(kClsEventMachine, ov->emPure[1],              &late_em_prepare_barrier) ||
        !add(kClsEventMachine, ov->emPure[2],              &late_em_complete_barrier) ||
        !add(kClsEventMachine, ov->emPure[3],              &late_em_write_barrier_elem)) {
        return false;
    }

    // [3] GarnetDisplayMachine
    if (!add(kClsDisplayMachine, ov->dmPure[0], &late_dm_will_change) ||
        !add(kClsDisplayMachine, ov->dmPure[1], &late_dm_did_change)) {
        return false;
    }

    // [5] GarnetMemoryMap
    if (!add(kClsMemoryMap, outSlots.mmFree, &late_mm_free) ||
        !add(kClsMemoryMap, ov->mmPure[0], &late_mm_commit) ||
        !add(kClsMemoryMap, ov->mmPure[1], &late_mm_release) ||
        !add(kClsMemoryMap, ov->mmPure[2], &late_mm_update)) {
        return false;
    }

    // [6] GarnetVidMemory
    if (!add(kClsVidMemory, outSlots.vmFree,         &late_vidmem_free) ||
        !add(kClsVidMemory, outSlots.vmSetPurgeable, &late_vidmem_set_purgeable) ||
        !add(kClsVidMemory, ov->vmPure[0],           &late_vidmem_phys_seg) ||
        !add(kClsVidMemory, ov->vmPure[1],           &late_vidmem_alloc) ||
        !add(kClsVidMemory, ov->vmPure[2],           &late_vidmem_dealloc)) {
        return false;
    }

    // [7] GarnetResource
    if (!add(kClsResource, outSlots.resFree,       &late_res_free) ||
        !add(kClsResource, outSlots.resInitialize, &late_res_initialize) ||
        !add(kClsResource, outSlots.resPrepare,    &late_res_prepare) ||
        !add(kClsResource, outSlots.resComplete,   &late_res_complete) ||
        !add(kClsResource, outSlots.resPageon,     &late_res_pageon) ||
        !add(kClsResource, outSlots.resPageoff,    &late_res_pageoff) ||
        !add(kClsResource, ov->resPure[0], &late_res_rebuild_paging) ||
        !add(kClsResource, ov->resPure[1], &late_res_level_off) ||
        !add(kClsResource, ov->resPure[2], &late_res_backing_off) ||
        !add(kClsResource, ov->resPure[3], &late_res_calc_iosurf_vram) ||
        !add(kClsResource, ov->resPure[4], &late_res_add_aper) ||
        !add(kClsResource, ov->resPure[5], &late_res_rem_aper) ||
        !add(kClsResource, ov->resPure[6], &late_res_aper_md)) {
        return false;
    }

    // [8] Garnet2DContext
    if (!add(kCls2DContext, ov->ctxPure[0], &late_ctx2d_blit_copy) ||
        !add(kCls2DContext, ov->ctxPure[1], &late_ctx2d_blit_fill)) {
        return false;
    }

    // [9] GarnetSharedUserClient
    if (!add(kClsSharedUC, outSlots.sharedUcExtMethod, &late_shareduc_ext_method)) {
        return false;
    }

    // [10] GarnetCommandQueue
    if (!add(kClsCommandQueue, outSlots.cmdqGetOwningTask,    &late_cmdq_tramp0<300u, &AccelResolvedSlots::cmdqGetOwningTask>) ||
        !add(kClsCommandQueue, outSlots.cmdqGetGPUTask,       &late_cmdq_tramp0<301u, &AccelResolvedSlots::cmdqGetGPUTask>) ||
        !add(kClsCommandQueue, outSlots.cmdqGetOwningTaskPid, &late_cmdq_tramp0<302u, &AccelResolvedSlots::cmdqGetOwningTaskPid>) ||
        !add(kClsCommandQueue, outSlots.cmdqAffectedByReset,  &late_cmdq_affected_by_reset) ||
        !add(kClsCommandQueue, outSlots.cmdqShouldNoop,       &late_cmdq_tramp0<305u, &AccelResolvedSlots::cmdqShouldNoop>) ||
        !add(kClsCommandQueue, outSlots.cmdqStart,            &late_cmdq_tramp0<316u, &AccelResolvedSlots::cmdqStart>) ||
        !add(kClsCommandQueue, outSlots.cmdqProcSegCmd,       &late_cmdq_tramp3p<321u, &AccelResolvedSlots::cmdqProcSegCmd>) ||
        !add(kClsCommandQueue, outSlots.cmdqParseSegList,     &late_cmdq_tramp3p<326u, &AccelResolvedSlots::cmdqParseSegList>) ||
        !add(kClsCommandQueue, outSlots.cmdqCanSubmit,        &late_cmdq_tramp0<335u, &AccelResolvedSlots::cmdqCanSubmit>) ||
        !add(kClsCommandQueue, outSlots.cmdqPauseSubmit,      &late_cmdq_tramp0<336u, &AccelResolvedSlots::cmdqPauseSubmit>)) {
        return false;
    }

    // [11] GarnetDisplayPipe
    if (!add(kClsDisplayPipe, outSlots.pipeInitFbRes,     &late_pipe_init_fb_res) ||
        !add(kClsDisplayPipe, outSlots.pipeValidateTxn,   &late_pipe_validate_txn) ||
        !add(kClsDisplayPipe, outSlots.pipePerformTxn,    &late_pipe_perform_txn) ||
        !add(kClsDisplayPipe, outSlots.pipeIsTxnComplete, &late_pipe_is_txn_complete) ||
        !add(kClsDisplayPipe, outSlots.pipeSubmitTxn,     &late_pipe_submit_txn) ||
        !add(kClsDisplayPipe, outSlots.pipeTriage,        &late_pipe_triage)) {
        return false;
    }

    // [12] GarnetStatistics (PerformanceStatistics required; IOReport channels optional)
    if (!add(kClsStatistics, outSlots.statsWritePerf, &late_stats_write_perf)) {
        return false;
    }
    if (outSlots.ioreportAvailable) {
        if (!add(kClsStatistics, outSlots.statsSetupChannels,   &late_stats_setup_channels) ||
            !add(kClsStatistics, outSlots.statsConfigureReport, &late_stats_configure_report) ||
            !add(kClsStatistics, outSlots.statsUpdateReport,    &late_stats_update_report)) {
            return false;
        }
    }

    // [13] IOAccelGarnetSubmitter
    if (!add(kClsSubmitter, outSlots.subFree,             &late_sub_free) ||
        !add(kClsSubmitter, outSlots.subSerializeProps,   &late_sub_serialize_props) ||
        !add(kClsSubmitter, outSlots.subStart,            &late_sub_start) ||
        !add(kClsSubmitter, outSlots.subStop,             &late_sub_stop) ||
        !add(kClsSubmitter, outSlots.subExtMethod,        &late_sub_external_method) ||
        !add(kClsSubmitter, outSlots.subClientClose,      &late_sub_client_close) ||
        !add(kClsSubmitter, outSlots.subClientMemForType, &late_sub_client_mem) ||
        !add(kClsSubmitter, ov->subPure[0],               &late_sub_get_owning_task) ||
        !add(kClsSubmitter, ov->subPure[1],               &late_sub_get_gpu_task) ||
        !add(kClsSubmitter, ov->subPure[2],               &late_sub_get_owning_pid) ||
        !add(kClsSubmitter, ov->subPure[3],               &late_sub_affected_by_reset) ||
        !add(kClsSubmitter, ov->subPure[4],               &late_sub_should_noop)) {
        return false;
    }

    // [14] GarnetFramebuffer
    if (!add(kClsFramebuffer, outSlots.fbSetProperties,    &late_fb_set_properties) ||
        !add(kClsFramebuffer, outSlots.fbStart,            &late_fb_start) ||
        !add(kClsFramebuffer, outSlots.fbStop,             &late_fb_stop) ||
        !add(kClsFramebuffer, outSlots.fbDoI2CRequest,     &late_fb_do_i2c_request) ||
        !add(kClsFramebuffer, outSlots.fbSetGammaTable5,   &late_fb_set_gamma5) ||
        !add(kClsFramebuffer, ov->fbPure[0],               &late_fb_get_aperture) ||
        !add(kClsFramebuffer, outSlots.fbGetVRAMRange,     &late_fb_get_vram) ||
        !add(kClsFramebuffer, outSlots.fbEnableController, &late_fb_enable_controller) ||
        !add(kClsFramebuffer, ov->fbPure[1],               &late_fb_get_pixel_formats) ||
        !add(kClsFramebuffer, ov->fbPure[2],               &late_fb_get_mode_count) ||
        !add(kClsFramebuffer, ov->fbPure[3],               &late_fb_get_modes) ||
        !add(kClsFramebuffer, ov->fbPure[4],               &late_fb_get_mode_info) ||
        !add(kClsFramebuffer, ov->fbPure[5],               &late_fb_get_pixel_fmts_for_mode) ||
        !add(kClsFramebuffer, ov->fbPure[6],               &late_fb_get_pixel_info) ||
        !add(kClsFramebuffer, ov->fbPure[7],               &late_fb_get_cur_mode) ||
        !add(kClsFramebuffer, outSlots.fbSetDisplayMode,   &late_fb_set_mode) ||
        !add(kClsFramebuffer, outSlots.fbGetStartupMode,   &late_fb_get_startup_mode) ||
        !add(kClsFramebuffer, outSlots.fbSetCLUT,          &late_fb_set_clut) ||
        !add(kClsFramebuffer, outSlots.fbSetGammaTable4,   &late_fb_set_gamma4) ||
        !add(kClsFramebuffer, outSlots.fbSetAttr,             &late_fb_set_attr) ||
        !add(kClsFramebuffer, outSlots.fbGetAttr,             &late_fb_get_attr) ||
        !add(kClsFramebuffer, outSlots.fbGetTimingInfo,       &late_fb_get_timing_info) ||
        !add(kClsFramebuffer, outSlots.fbValidateTiming,      &late_fb_validate_timing) ||
        !add(kClsFramebuffer, outSlots.fbSetDetailedTimings,  &late_fb_set_detailed_timings) ||
        !add(kClsFramebuffer, outSlots.fbGetConnCount,        &late_fb_get_conn_count) ||
        !add(kClsFramebuffer, outSlots.fbSetAttrConn,      &late_fb_set_attr_conn) ||
        !add(kClsFramebuffer, outSlots.fbGetAttrConn,      &late_fb_get_attr_conn) ||
        !add(kClsFramebuffer, outSlots.fbHasDDC,           &late_fb_has_ddc) ||
        !add(kClsFramebuffer, outSlots.fbGetDDCBlock,      &late_fb_get_ddc_block) ||
        !add(kClsFramebuffer, outSlots.fbRegisterIrq,      &late_fb_register_irq) ||
        !add(kClsFramebuffer, outSlots.fbUnregisterIrq,    &late_fb_unregister_irq) ||
        !add(kClsFramebuffer, outSlots.fbSetIrqState,      &late_fb_set_irq_state)) {
        return false;
    }
    if (outSlots.fbCursorAvailable) {
        if (!add(kClsFramebuffer, outSlots.fbSetCursorImage, &late_fb_set_cursor_image) ||
            !add(kClsFramebuffer, outSlots.fbSetCursorState, &late_fb_set_cursor_state)) {
            return false;
        }
    }

    for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
        bindings[c].overrideSlots = ov->ovrSlots[c];
        bindings[c].overrideFns   = ov->ovrFns[c];
        bindings[c].numOverrides  = ov->ovrCounts[c];
    }
    return true;
}
