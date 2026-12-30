// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host ASan+UBSan tests for DCN 4.01 HDCP 1.4 / 2.3 live hardware runtime controller
// (dcn41_hdcp_hw.{hpp,cpp}, dcn41_hdcp_hw_pure.h) and secondary FB attribute forwarding
// (garnetaccel_pure.h). Deterministic mocked AUX/I2C/PSP/VRAM backends verify strict
// fail-closed behavior, TA shared-memory marshaling, immediate teardown/scrub, and
// kill-switch enforcement.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dcn/dcn41_hdcp_hw.hpp"
#include "dcn/dcn41_hdcp_hw_pure.h"
#include "../../garnet-accel/src/garnetaccel_pure.h"

namespace {

using namespace garnet::dcn;
using namespace garnet::dcn::hdcp_hw;
using namespace rdna4hdcp;
using namespace amdgpu::psp_ta;

unsigned gFailures = 0u;
const char *gScenario = "";

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "FAIL [%s:%d] (%s): %s\n", __FILE__, __LINE__, gScenario,    \
                    #cond);                                                              \
            ++gFailures;                                                                 \
        }                                                                                \
    } while (0)

// Valid 40-bit KSVs (exactly 20 ones, 20 zeros).
constexpr uint8_t kValidAksv[5] = { 0x0Fu, 0x0Fu, 0x0Fu, 0x0Fu, 0x0Fu };
constexpr uint8_t kValidBksv[5] = { 0xF0u, 0xF0u, 0xF0u, 0xF0u, 0xF0u };

struct MockHwEnv {
    // Clock
    uint64_t nowMs = 1000ull;

    // PSP TA state
    bool     dtmAvailable        = true;
    bool     hdcpAvailable       = true;
    bool     failInitialize      = false;
    bool     failDtmV3           = false;
    bool     failDpStreamEnc     = false;
    bool     zeroEncStatus       = false;
    bool     dtmLoaded           = false;
    bool     hdcpLoaded          = false;
    uint32_t nextSessionHandle   = 0x100u;
    uint32_t dtmLoadCalls        = 0u;
    uint32_t hdcpLoadCalls       = 0u;
    uint32_t unloadOrderCount    = 0u;
    TaFwType unloadOrder[8] {};
    uint32_t dtmV3Calls          = 0u;
    uint32_t dtmV2Calls          = 0u;
    uint32_t lastDtmEncoderType  = 0u;
    uint32_t lastDtmController   = 0u;
    uint32_t lastDtmDdcLine      = 0u;
    uint32_t lastDtmPhyId        = 0u;
    uint32_t lastDtmDioOutputId  = 0u;
    uint32_t lastDtmLinkCap      = 0u;
    uint32_t lastDtmHandle       = 0u;
    uint32_t dtmActiveCount      = 0u;
    uint32_t dtmDeactivateCount  = 0u;
    uint32_t hdcp2EncEnableCalls = 0u;
    uint32_t hdcp2DpStreamCalls  = 0u;
    uint32_t hdcp1EncEnableCalls = 0u;
    uint32_t hdcp1DpStreamCalls  = 0u;
    uint32_t destroySessionCalls = 0u;
    uint32_t destroyAllCalls     = 0u;
    uint32_t shmemZeroCount      = 0u;
    uint32_t activeHandle        = 0u;
    bool     hwEncrypted         = false;

    alignas(16) uint8_t dtmShmem[kTaDtmSharedMemBytes] {};
    alignas(16) uint8_t hdcpShmem[kTaHdcpSharedMemBytes] {};

    // Transport stats & mocked sink state
    uint32_t dpcdReads    = 0u;
    uint32_t dpcdWrites   = 0u;
    uint32_t maxDpcdChunk = 0u;
    uint32_t i2cReads     = 0u;
    uint32_t i2cWrites    = 0u;
    uint32_t maxI2cRead   = 0u;
    uint32_t maxI2cWrite  = 0u;

    bool    sinkHdcp23    = true;
    bool    sinkHdcp14    = true;
    bool    dpLinkFail    = false;
    uint8_t hdmiMsgStage  = 0u; // 0=cert, 1=hprime, 2=pairing, 3=lprime
    uint16_t hdmiRiPrime  = 0xBEEFu;

    void reset() {
        memset(this, 0, sizeof(*this));
        nowMs             = 1000ull;
        dtmAvailable      = true;
        hdcpAvailable     = true;
        nextSessionHandle = 0x100u;
        sinkHdcp23        = true;
        sinkHdcp14        = true;
        hdmiRiPrime       = 0xBEEFu;
    }

    bool shmemIsAllZero() const {
        for (uint32_t i = 0u; i < kTaHdcpSharedMemBytes; ++i) {
            if (hdcpShmem[i] != 0u) return false;
        }
        for (uint32_t i = 0u; i < kTaDtmSharedMemBytes; ++i) {
            if (dtmShmem[i] != 0u) return false;
        }
        return true;
    }

    HdcpHwOps makeOps() {
        HdcpHwOps ops {};
        ops.ctx            = this;
        ops.dpcdRead       = &cbDpcdRead;
        ops.dpcdWrite      = &cbDpcdWrite;
        ops.i2cRead        = &cbI2cRead;
        ops.i2cWrite       = &cbI2cWrite;
        ops.pspTaReady     = &cbTaReady;
        ops.pspTaLoad      = &cbTaLoad;
        ops.pspTaInvoke    = &cbTaInvoke;
        ops.pspTaUnload    = &cbTaUnload;
        ops.pspTaUnloadAll = &cbTaUnloadAll;
        ops.shmemWrite     = &cbShmemWrite;
        ops.shmemRead      = &cbShmemRead;
        ops.shmemZero      = &cbShmemZero;
        ops.nowMs          = &cbNowMs;
        ops.sleepMs        = &cbSleepMs;
        return ops;
    }

    static uint64_t cbNowMs(void *c) {
        return static_cast<MockHwEnv *>(c)->nowMs;
    }

    static void cbSleepMs(void *c, uint32_t ms) {
        static_cast<MockHwEnv *>(c)->nowMs += ms;
    }

    static bool cbTaReady(void *c) {
        auto *e = static_cast<MockHwEnv *>(c);
        return e->dtmLoaded && e->hdcpLoaded;
    }

    static bool cbTaLoad(void *c, TaFwType fwType, uint64_t shmemMc, uint32_t shmemSize,
                         uint32_t *outSid, uint32_t *outStatus) {
        auto *e = static_cast<MockHwEnv *>(c);
        if (validate_shmem_for_ta(fwType, shmemMc, shmemSize) != TaStatus::Ok) {
            if (outStatus) *outStatus = 0x5u;
            return false;
        }
        if (fwType == TaFwType::Dtm) {
            ++e->dtmLoadCalls;
            if (!e->dtmAvailable) {
                if (outStatus) *outStatus = 0x2u;
                return false;
            }
            e->dtmLoaded = true;
            if (outSid) *outSid = 0xD001u;
            if (outStatus) *outStatus = 0u;
            return true;
        }
        if (fwType == TaFwType::Hdcp) {
            ++e->hdcpLoadCalls;
            if (!e->hdcpAvailable) {
                if (outStatus) *outStatus = 0x2u;
                return false;
            }
            e->hdcpLoaded = true;
            if (outSid) *outSid = 0xA001u;
            if (outStatus) *outStatus = 0u;
            return true;
        }
        return false;
    }

    static bool cbTaUnload(void *c, TaFwType fwType) {
        auto *e = static_cast<MockHwEnv *>(c);
        if (e->unloadOrderCount < 8u) {
            e->unloadOrder[e->unloadOrderCount++] = fwType;
        }
        if (fwType == TaFwType::Hdcp) e->hdcpLoaded = false;
        if (fwType == TaFwType::Dtm)  e->dtmLoaded = false;
        return true;
    }

    static bool cbTaUnloadAll(void *c) {
        auto *e = static_cast<MockHwEnv *>(c);
        // Mirror PSP TaSessionTable::build_unload_order(): HDCP strictly before DTM.
        if (e->hdcpLoaded) cbTaUnload(c, TaFwType::Hdcp);
        if (e->dtmLoaded)  cbTaUnload(c, TaFwType::Dtm);
        return true;
    }

    static bool cbShmemWrite(void *c, TaFwType fwType, const void *src, uint32_t bytes) {
        auto *e = static_cast<MockHwEnv *>(c);
        if (fwType == TaFwType::Dtm && bytes <= kTaDtmSharedMemBytes) {
            memcpy(e->dtmShmem, src, bytes);
            return true;
        }
        if (fwType == TaFwType::Hdcp && bytes <= kTaHdcpSharedMemBytes) {
            memcpy(e->hdcpShmem, src, bytes);
            return true;
        }
        return false;
    }

    static bool cbShmemRead(void *c, TaFwType fwType, void *dst, uint32_t bytes) {
        auto *e = static_cast<MockHwEnv *>(c);
        if (fwType == TaFwType::Dtm && bytes <= kTaDtmSharedMemBytes) {
            memcpy(dst, e->dtmShmem, bytes);
            return true;
        }
        if (fwType == TaFwType::Hdcp && bytes <= kTaHdcpSharedMemBytes) {
            memcpy(dst, e->hdcpShmem, bytes);
            return true;
        }
        return false;
    }

    static void cbShmemZero(void *c, TaFwType fwType) {
        auto *e = static_cast<MockHwEnv *>(c);
        ++e->shmemZeroCount;
        if (fwType == TaFwType::Dtm)  memset(e->dtmShmem, 0, sizeof(e->dtmShmem));
        if (fwType == TaFwType::Hdcp) memset(e->hdcpShmem, 0, sizeof(e->hdcpShmem));
    }

    static bool cbTaInvoke(void *c, TaFwType fwType, uint32_t taCmdId, uint32_t *outStatus) {
        auto *e = static_cast<MockHwEnv *>(c);
        if (outStatus) *outStatus = 0u;

        if (fwType == TaFwType::Dtm) {
            if (!e->dtmLoaded) return false;
            auto *shm = reinterpret_cast<TaDtmSharedMemory *>(e->dtmShmem);
            if (taCmdId == TaDtmCmd::TopologyUpdateV3) {
                ++e->dtmV3Calls;
                if (e->failDtmV3) {
                    shm->dtm_status = static_cast<uint32_t>(TaDtmStatus::InvalidCommand);
                    return true;
                }
                const auto &in = shm->dtm_in_message.topology_update_v3;
                e->lastDtmEncoderType = in.encoder_type;
                e->lastDtmController  = in.controller;
                e->lastDtmDdcLine     = in.ddc_line;
                e->lastDtmPhyId       = in.phy_id;
                e->lastDtmDioOutputId = in.dio_output_id;
                e->lastDtmLinkCap     = in.link_hdcp_cap;
                e->lastDtmHandle      = in.display_handle;
                if (in.is_active != 0u) ++e->dtmActiveCount;
                else ++e->dtmDeactivateCount;
                shm->dtm_status = static_cast<uint32_t>(TaDtmStatus::Success);
                return true;
            }
            if (taCmdId == TaDtmCmd::TopologyUpdateV2) {
                ++e->dtmV2Calls;
                const auto &in = shm->dtm_in_message.topology_update_v2;
                e->lastDtmController = in.controller;
                e->lastDtmDdcLine    = in.ddc_line;
                e->lastDtmHandle     = in.display_handle;
                if (in.is_active != 0u) ++e->dtmActiveCount;
                else ++e->dtmDeactivateCount;
                shm->dtm_status = static_cast<uint32_t>(TaDtmStatus::Success);
                return true;
            }
            shm->dtm_status = static_cast<uint32_t>(TaDtmStatus::InvalidCommand);
            return true;
        }

        if (fwType == TaFwType::Hdcp) {
            if (!e->hdcpLoaded) return false;
            auto *shm = reinterpret_cast<TaHdcpSharedMemory *>(e->hdcpShmem);
            switch (taCmdId) {
            case TaHdcpCmd::Initialize:
                shm->hdcp_status = e->failInitialize
                    ? static_cast<uint32_t>(TaHdcpStatus::GenericFailure)
                    : static_cast<uint32_t>(TaHdcpStatus::Success);
                return true;

            case TaHdcpCmd::HdcpDestroyAllSessions:
                ++e->destroyAllCalls;
                e->activeHandle = 0u;
                e->hwEncrypted  = false;
                shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::Success);
                return true;

            case TaHdcpCmd::Hdcp2CreateSessionV2: {
                const uint32_t h = e->nextSessionHandle++;
                e->activeHandle = h;
                e->hwEncrypted  = false;
                shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::Success);
                shm->out_msg.hdcp2_create_session_v2.session_handle = h;
                return true;
            }

            case TaHdcpCmd::Hdcp2DestroySession:
            case TaHdcpCmd::Hdcp1DestroySession:
                ++e->destroySessionCalls;
                e->activeHandle = 0u;
                e->hwEncrypted  = false;
                shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::Success);
                return true;

            case TaHdcpCmd::Hdcp2PrepareProcessAuthMsgV2: {
                const auto &in = shm->in_msg.hdcp2_prepare_process_authentication_message_v2;
                auto &out = shm->out_msg.hdcp2_prepare_process_authentication_message_v2;
                memset(&out, 0, sizeof(out));
                shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::Success);

                if (in.prepare.msg1_id == TaHdcp2MsgId::AkeInit) {
                    out.prepare.msg1_status = 0u;
                    out.prepare.prepare_message[0] = Hdcp2MsgId::AkeInit;
                    for (uint32_t i = 0u; i < kHdcp2RtxBytes; ++i) {
                        out.prepare.prepare_message[1u + i] = static_cast<uint8_t>(0x10u + i);
                    }
                    out.prepare.prepare_message[9]  = 0x02u;
                    out.prepare.prepare_message[10] = 0x00u;
                    out.prepare.prepare_message[11] = 0x00u;
                } else if (in.process.msg1_desc.msg_id == TaHdcp2MsgId::AkeSendCert) {
                    out.process.msg1_status = 0u;
                    out.prepare.msg1_status = 0u;
                    out.prepare.msg2_status = 1u; // Use AKE_No_Stored_km
                    out.prepare.prepare_message[0] = Hdcp2MsgId::AkeNoStoredKm;
                    memset(out.prepare.prepare_message + 1u, 0x5Au, kHdcp2EkpubKmBytes);
                } else if (in.process.msg1_desc.msg_id == TaHdcp2MsgId::AkeSendHPrime ||
                           in.process.msg1_desc.msg_id == TaHdcp2MsgId::AkeSendPairingInfo ||
                           in.process.msg1_desc.msg_id == TaHdcp2MsgId::LcSendLPrime) {
                    out.process.msg1_status = 0u;
                } else if (in.prepare.msg1_id == TaHdcp2MsgId::LcInit) {
                    out.prepare.msg1_status = 0u;
                    out.prepare.prepare_message[0] = Hdcp2MsgId::LcInit;
                    memset(out.prepare.prepare_message + 1u, 0x33u, kHdcp2RnBytes);
                } else if (in.prepare.msg1_id == TaHdcp2MsgId::SkeSendEks) {
                    out.prepare.msg1_status = 0u;
                    out.prepare.prepare_message[0] = Hdcp2MsgId::SkeSendEks;
                    memset(out.prepare.prepare_message + 1u, 0x77u, kHdcp2EdkeyKsBytes);
                    memset(out.prepare.prepare_message + 1u + kHdcp2EdkeyKsBytes, 0x88u, kHdcp2RivBytes);
                } else {
                    shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::InvalidParameter);
                }
                return true;
            }

            case TaHdcpCmd::Hdcp2SetEncryption:
                ++e->hdcp2EncEnableCalls;
                e->hwEncrypted = true;
                shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::Success);
                return true;

            case TaHdcpCmd::Hdcp2EnableDpStreamEncryption:
                ++e->hdcp2DpStreamCalls;
                if (e->failDpStreamEnc) {
                    shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::GenericFailure);
                    return true;
                }
                shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::Success);
                return true;

            case TaHdcpCmd::Hdcp2GetEncryptionStatus:
                shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::Success);
                shm->out_msg.hdcp2_get_encryption_status.protection_level =
                    (e->hwEncrypted && !e->zeroEncStatus) ? 2u : 0u;
                return true;

            case TaHdcpCmd::Hdcp1CreateSession: {
                const uint32_t h = e->nextSessionHandle++;
                e->activeHandle = h;
                e->hwEncrypted  = false;
                shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::Success);
                auto &out = shm->out_msg.hdcp1_create_session;
                out.session_handle = h;
                memset(out.an_primary, 0xA5u, kHdcp14AnBytes);
                memcpy(out.aksv_primary, kValidAksv, kHdcp14KsvBytes);
                return true;
            }

            case TaHdcpCmd::Hdcp1FirstPartAuth:
                shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::Success);
                shm->out_msg.hdcp1_first_part_authentication.authentication_status =
                    static_cast<uint32_t>(TaHdcpAuthStatus::AuthSuccess);
                return true;

            case TaHdcpCmd::Hdcp1EnableEncryption:
                ++e->hdcp1EncEnableCalls;
                e->hwEncrypted = true;
                shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::Success);
                return true;

            case TaHdcpCmd::Hdcp1EnableDpStreamEncryption:
                ++e->hdcp1DpStreamCalls;
                if (e->failDpStreamEnc) {
                    shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::GenericFailure);
                    return true;
                }
                shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::Success);
                return true;

            case TaHdcpCmd::Hdcp1GetEncryptionStatus:
                shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::Success);
                shm->out_msg.hdcp1_get_encryption_status.protection_level =
                    (e->hwEncrypted && !e->zeroEncStatus) ? 1u : 0u;
                return true;

            default:
                shm->hdcp_status = static_cast<uint32_t>(TaHdcpStatus::GenericFailure);
                return true;
            }
        }
        return false;
    }

    static bool cbDpcdRead(void *c, const DisplayBinding &, uint32_t addr, uint8_t *buf, uint32_t len) {
        auto *e = static_cast<MockHwEnv *>(c);
        ++e->dpcdReads;
        if (len > e->maxDpcdChunk) e->maxDpcdChunk = len;
        if (len == 0u || len > kDpAuxMaxChunk) return false;
        memset(buf, 0, len);

        if (addr == kDpcdHdcp2RxCaps && len == kHdcp2RxCapsBytes) {
            if (e->sinkHdcp23) {
                buf[0] = kDpHdcp2RxCapsVersion;
                buf[2] = kDpHdcp2RxCapsCapable;
            }
            return true;
        }
        if (addr == kDpcdHdcp14Bcaps && len == 1u) {
            buf[0] = e->sinkHdcp14 ? kDpBcapsHdcpCapable : 0u;
            return true;
        }
        if (addr == kDpcdHdcp14Bksv && len == kHdcp14KsvBytes) {
            memcpy(buf, kValidBksv, kHdcp14KsvBytes);
            return true;
        }
        if (addr == kDpcdHdcp14R0Prime && len == 2u) {
            buf[0] = 0x34u;
            buf[1] = 0x12u;
            return true;
        }
        if (addr == kDpcdHdcp14Bstatus && len == 1u) {
            buf[0] = e->dpLinkFail ? kDpBstatusLinkIntegrity : kDpBstatusR0Avail;
            return true;
        }
        if (addr == kDpcdHdcp2RxStatus && len == 1u) {
            uint8_t st = kDpHdcp2RxStatusHPrime | kDpHdcp2RxStatusPairing;
            if (e->dpLinkFail) st |= kDpHdcp2RxStatusLinkFail;
            buf[0] = st;
            return true;
        }
        if (addr >= kDpcdHdcp2CertRx && addr + len <= kDpcdHdcp2Rrx) {
            memset(buf, 0x42u, len);
            return true;
        }
        if (addr == kDpcdHdcp2Rrx && len == kHdcp2RrxBytes) {
            memset(buf, 0x24u, len);
            return true;
        }
        if (addr >= kDpcdHdcp2HPrime && addr + len <= kDpcdHdcp2HPrime + kHdcp2HPrimeBytes) {
            memset(buf, 0x66u, len);
            return true;
        }
        if (addr == kDpcdHdcp2EkhKmRead && len == kHdcp2EkhKmBytes) {
            memset(buf, 0x77u, len);
            return true;
        }
        if (addr >= kDpcdHdcp2LPrime && addr + len <= kDpcdHdcp2LPrime + kHdcp2LPrimeBytes) {
            memset(buf, 0x99u, len);
            return true;
        }
        return true;
    }

    static bool cbDpcdWrite(void *c, const DisplayBinding &, uint32_t, const uint8_t *, uint32_t len) {
        auto *e = static_cast<MockHwEnv *>(c);
        ++e->dpcdWrites;
        if (len > e->maxDpcdChunk) e->maxDpcdChunk = len;
        return len > 0u && len <= kDpAuxMaxChunk;
    }

    static bool cbI2cRead(void *c, const DisplayBinding &, uint8_t addr7, uint8_t offset,
                          uint8_t *buf, uint32_t len) {
        auto *e = static_cast<MockHwEnv *>(c);
        if (addr7 != kHdmiHdcpI2cAddr7) return false;
        ++e->i2cReads;
        if (len > e->maxI2cRead) e->maxI2cRead = len;
        memset(buf, 0, len);

        if (offset == kHdmiHdcp2Version && len == 1u) {
            buf[0] = e->sinkHdcp23 ? kHdmiHdcp2VersionCapBit : 0u;
            return true;
        }
        if (offset == kHdmiHdcp14Bksv && len == kHdcp14KsvBytes) {
            if (!e->sinkHdcp14) return false;
            memcpy(buf, kValidBksv, kHdcp14KsvBytes);
            return true;
        }
        if (offset == kHdmiHdcp14Bcaps && len == 1u) {
            buf[0] = 0u;
            return true;
        }
        if (offset == kHdmiHdcp14RiPrime && len == 2u) {
            buf[0] = static_cast<uint8_t>(e->hdmiRiPrime & 0xFFu);
            buf[1] = static_cast<uint8_t>((e->hdmiRiPrime >> 8u) & 0xFFu);
            return true;
        }
        if (offset == kHdmiHdcp2RxStatus && len == 2u) {
            uint16_t sz = 0u;
            if (e->hdmiMsgStage == 0u)      sz = 534u;
            else if (e->hdmiMsgStage == 1u) sz = 33u;
            else if (e->hdmiMsgStage == 2u) sz = 17u;
            else if (e->hdmiMsgStage == 3u) sz = 33u;
            buf[0] = static_cast<uint8_t>(sz & 0xFFu);
            buf[1] = static_cast<uint8_t>((sz >> 8u) & 0x03u);
            return true;
        }
        if (offset == kHdmiHdcp2ReadMessage) {
            if (e->hdmiMsgStage == 0u && len == 534u) {
                buf[0] = Hdcp2MsgId::AkeSendCert;
                memset(buf + 1u, 0x42u, kHdcp2CertRxBytes);
                memset(buf + 1u + kHdcp2CertRxBytes, 0x24u, kHdcp2RrxBytes);
                buf[1u + kHdcp2CertRxBytes + kHdcp2RrxBytes] = kDpHdcp2RxCapsVersion;
                e->hdmiMsgStage = 1u;
                return true;
            }
            if (e->hdmiMsgStage == 1u && len == 33u) {
                buf[0] = Hdcp2MsgId::AkeSendHPrime;
                memset(buf + 1u, 0x66u, kHdcp2HPrimeBytes);
                e->hdmiMsgStage = 2u;
                return true;
            }
            if (e->hdmiMsgStage == 2u && len == 17u) {
                buf[0] = Hdcp2MsgId::AkeSendPairingInfo;
                memset(buf + 1u, 0x77u, kHdcp2EkhKmBytes);
                e->hdmiMsgStage = 3u;
                return true;
            }
            if (e->hdmiMsgStage == 3u && len == 33u) {
                buf[0] = Hdcp2MsgId::LcSendLPrime;
                memset(buf + 1u, 0x99u, kHdcp2LPrimeBytes);
                e->hdmiMsgStage = 4u;
                return true;
            }
            return false;
        }
        return true;
    }

    static bool cbI2cWrite(void *c, const DisplayBinding &, uint8_t addr7, uint8_t offset,
                           const uint8_t *buf, uint32_t len) {
        auto *e = static_cast<MockHwEnv *>(c);
        if (addr7 != kHdmiHdcpI2cAddr7 || !buf || len == 0u) return false;
        ++e->i2cWrites;
        if (len > e->maxI2cWrite) e->maxI2cWrite = len;
        if (offset == kHdmiHdcp2WriteMessage && buf[0] == Hdcp2MsgId::AkeInit) {
            e->hdmiMsgStage = 0u;
        }
        return true;
    }
};

DisplayBinding makeDpBinding(uint32_t head = 0u) {
    DisplayBinding b {};
    b.otg        = head;
    b.dig        = head;
    b.link       = head;
    b.hpd        = head;
    b.aux_or_ddc = head;
    b.display_id = head + 1u;
    b.transport  = LinkTransport::DisplayPortAux;
    return b;
}

DisplayBinding makeHdmiBinding(uint32_t head = 0u) {
    DisplayBinding b {};
    b.otg        = head;
    b.dig        = head;
    b.link       = head;
    b.hpd        = head;
    b.aux_or_ddc = head;
    b.display_id = head + 1u;
    b.transport  = LinkTransport::HdmiI2c;
    return b;
}

void test_hdmi_i2c_chunk_planner() {
    HdcpI2cChunkPlan plan {};

    // Single burst: 129 B AKE_No_Stored_km write to 0x60 fits in one DC_I2C burst (< 240 B).
    CHECK(plan_hdmi_i2c_chunks(kHdmiHdcp2WriteMessage, 129u, true, plan));
    CHECK(plan.count == 1u);
    CHECK(plan.chunks[0].hasSubAddr && plan.chunks[0].subAddr == 0x60u && plan.chunks[0].len == 129u);

    // Multi-chunk FIFO read: 534 B AKE_Send_Cert from 0x80 splits cleanly into 240 + 240 + 54.
    CHECK(plan_hdmi_i2c_chunks(kHdmiHdcp2ReadMessage, 534u, false, plan));
    CHECK(plan.count == 3u);
    CHECK(plan.chunks[0].hasSubAddr && plan.chunks[0].subAddr == 0x80u && plan.chunks[0].len == 240u);
    CHECK(!plan.chunks[1].hasSubAddr && plan.chunks[1].bufOffset == 240u && plan.chunks[1].len == 240u);
    CHECK(!plan.chunks[2].hasSubAddr && plan.chunks[2].bufOffset == 480u && plan.chunks[2].len == 54u);

    // Multi-chunk HDCP 1.4 KSV FIFO read: 635 B (127 KSVs) from 0x43 -> 240 + 240 + 155.
    CHECK(plan_hdmi_i2c_chunks(kHdmiHdcp14KsvFifo, 635u, false, plan));
    CHECK(plan.count == 3u);
    CHECK(plan.chunks[0].hasSubAddr && plan.chunks[0].subAddr == 0x43u && plan.chunks[0].len == 240u);
    CHECK(!plan.chunks[1].hasSubAddr && plan.chunks[2].len == 155u);

    // Reject zero-length, oversized, and split FIFO write.
    CHECK(!plan_hdmi_i2c_chunks(0x80u, 0u, false, plan));
    CHECK(!plan_hdmi_i2c_chunks(0x80u, 2000u, false, plan));
    CHECK(!plan_hdmi_i2c_chunks(kHdmiHdcp2WriteMessage, 300u, true, plan));
}

struct TestHarness {
    MockHwEnv env {};
    DisplayHdcpController ctrl {};

    void reset() {
        env.reset();
        ctrl.setHwOps(env.makeOps());
    }
};

TestHarness &harness() {
    static TestHarness sHarness;
    sHarness.reset();
    return sHarness;
}

void test_ta_absent_and_partial_load_fail_closed() {
    TestHarness &h = harness();
    MockHwEnv &env = h.env;
    DisplayHdcpController &ctrl = h.ctrl;
    env.dtmAvailable  = false;
    env.hdcpAvailable = false;

    ctrl.bindHead(0u, makeDpBinding(0u), /*connected=*/true);

    CHECK(!ctrl.authenticateHead(0u));
    CHECK(!ctrl.areTasLoaded());
    CHECK(env.hdcp2EncEnableCalls == 0u && env.hdcp1EncEnableCalls == 0u);

    const HdcpAttrResult lim = ctrl.getHdcpLimitAttr(0u);
    CHECK(!lim.supported && !lim.ok && lim.value == kHdcpLimitDisableAll);

    const HdcpAttrResult req = ctrl.setHdcpStateAttr(0u, 1u);
    CHECK(!req.supported && !req.ok && req.value == 0u);

    HdcpCapabilityReport rep {};
    CHECK(ctrl.getCapabilityReport(0u, &rep));
    CHECK(!rep.psp_ta_ready && !rep.link_authenticated && !rep.fairplay_cdm_capable);
    CHECK(rep.last_failure == FailureReason::PspTaUnavailable);

    // Partial load: DTM succeeds, HDCP fails -> DTM must be unloaded cleanly (no leaked session).
    env.dtmAvailable  = true;
    env.hdcpAvailable = false;
    env.unloadOrderCount = 0u;
    CHECK(!ctrl.authenticateHead(0u));
    CHECK(!env.dtmLoaded && !env.hdcpLoaded);
    CHECK(env.unloadOrderCount == 1u && env.unloadOrder[0] == TaFwType::Dtm);

    // INITIALIZE failure -> both HDCP and DTM unloaded cleanly in HDCP-before-DTM order.
    env.hdcpAvailable  = true;
    env.failInitialize = true;
    env.unloadOrderCount = 0u;
    CHECK(!ctrl.authenticateHead(0u));
    CHECK(!env.dtmLoaded && !env.hdcpLoaded);
    CHECK(env.unloadOrderCount == 2u &&
          env.unloadOrder[0] == TaFwType::Hdcp &&
          env.unloadOrder[1] == TaFwType::Dtm);
}

void test_ta_status_error_never_fakes_encryption() {
    // 1. DP stream encryption TA command returns error -> fail closed.
    {
        TestHarness &h = harness();
        h.env.failDpStreamEnc = true;
        h.ctrl.bindHead(0u, makeDpBinding(0u), true);
        CHECK(!h.ctrl.authenticateHead(0u));
        HdcpCapabilityReport rep {};
        CHECK(h.ctrl.getCapabilityReport(0u, &rep));
        CHECK(!rep.link_authenticated && rep.state == HdcpState::FailedClosed);
        CHECK(rep.last_failure == FailureReason::EncryptionEnableFailed);
        CHECK(h.env.destroySessionCalls >= 1u);
    }

    // 2. GET_ENCRYPTION_STATUS reports protection_level == 0 -> fail closed.
    {
        TestHarness &h = harness();
        h.env.zeroEncStatus = true;
        h.ctrl.bindHead(0u, makeDpBinding(0u), true);
        CHECK(!h.ctrl.authenticateHead(0u));
        const HdcpAttrResult st = h.ctrl.getHdcpStateAttr(0u);
        CHECK(st.supported && st.value == 0u);
        HdcpCapabilityReport rep {};
        CHECK(h.ctrl.getCapabilityReport(0u, &rep));
        CHECK(!rep.link_authenticated && !rep.fairplay_cdm_capable);
    }
}

void test_dp_hdcp23_e2e_and_cp_irq() {
    TestHarness &h = harness();
    MockHwEnv &env = h.env;
    DisplayHdcpController &ctrl = h.ctrl;
    ctrl.bindHead(0u, makeDpBinding(0u), /*connected=*/true, /*isHpo=*/true, /*isFrl=*/false);

    const HdcpAttrResult setRes = ctrl.setHdcpStateAttr(0u, 1u);
    CHECK(setRes.supported && setRes.ok && setRes.value == 0u);
    CHECK(ctrl.areTasLoaded());
    CHECK(ctrl.runPendingAuthWork(0u));
    CHECK(ctrl.getHdcpStateAttr(0u).value == 2u);
    CHECK(env.dtmV3Calls >= 1u && env.lastDtmEncoderType == TaDtmEncoderType::Dp2);
    CHECK(env.lastDtmController == 1u && env.lastDtmDdcLine == 1u && env.lastDtmLinkCap == 1u);
    CHECK(env.hdcp2EncEnableCalls == 1u && env.hdcp2DpStreamCalls == 1u);
    CHECK(env.maxDpcdChunk > 0u && env.maxDpcdChunk <= kDpAuxMaxChunk);

    HdcpCapabilityReport rep {};
    CHECK(ctrl.getCapabilityReport(0u, &rep));
    CHECK(rep.policy_enabled && rep.psp_ta_ready && rep.link_authenticated);
    CHECK(rep.active_version == HdcpVersion::Hdcp23 && !rep.fairplay_cdm_capable);

    char tel[192] {};
    CHECK(ctrl.formatStateTelemetry(0u, tel, sizeof(tel)) > 0u);
    CHECK(strstr(tel, "state=authenticated") != nullptr);
    CHECK(strstr(tel, "ver=2.3") != nullptr);
    CHECK(strstr(tel, "enc=1") != nullptr);
    CHECK(strstr(tel, "link=dp") != nullptr);
    CHECK(strstr(tel, "fairplay=0") != nullptr);

    // Simulate CP_IRQ link integrity failure -> immediate encryption teardown & shmem scrub.
    env.dpLinkFail = true;
    CHECK(!ctrl.onCpIrq(0u));
    CHECK(!env.hwEncrypted && env.destroySessionCalls == 1u);
    CHECK(env.shmemIsAllZero());
    CHECK(ctrl.getHdcpStateAttr(0u).value == 0u);
}

void test_hdmi_hdcp23_and_v2_dtm_fallback() {
    TestHarness &h = harness();
    MockHwEnv &env = h.env;
    DisplayHdcpController &ctrl = h.ctrl;
    env.failDtmV3 = true; // Force DTM V3 -> V2 fallback
    ctrl.bindHead(0u, makeHdmiBinding(0u), /*connected=*/true, /*isHpo=*/false, /*isFrl=*/true);

    CHECK(ctrl.authenticateHead(0u));
    CHECK(env.dtmV3Calls >= 1u && env.dtmV2Calls >= 1u);
    CHECK(env.hdcp2EncEnableCalls == 1u);
    CHECK(env.hdcp2DpStreamCalls == 0u); // Never called on HDMI
    CHECK(env.maxI2cRead == 534u);       // Full AKE_Send_Cert read
    CHECK(env.maxI2cWrite == 129u);      // Full AKE_No_Stored_km write

    const HdcpAttrResult st = ctrl.getHdcpStateAttr(0u);
    CHECK(st.supported && st.ok && st.value == 2u);
}

void test_hdmi_hdcp14_fallback_and_ri_mismatch() {
    TestHarness &h = harness();
    MockHwEnv &env = h.env;
    DisplayHdcpController &ctrl = h.ctrl;
    env.sinkHdcp23 = false;
    env.sinkHdcp14 = true;
    ctrl.bindHead(0u, makeHdmiBinding(0u), true);

    CHECK(ctrl.authenticateHead(0u));
    CHECK(env.hdcp1EncEnableCalls == 1u && env.hdcp1DpStreamCalls == 0u);
    CHECK(ctrl.getHdcpStateAttr(0u).value == 1u);

    // Advance clock past 2 s link integrity poll interval -> passes while Ri' valid & PSP encrypted.
    env.nowMs += kLinkIntegrityPollMs + 10u;
    CHECK(ctrl.pollLinkIntegrity(0u));
    CHECK(ctrl.getHdcpStateAttr(0u).value == 1u);

    // Simulate Ri' = 0 / encryption lost -> integrity poll fails closed & tears down immediately.
    env.hdmiRiPrime = 0u;
    env.nowMs += kLinkIntegrityPollMs + 10u;
    CHECK(!ctrl.pollLinkIntegrity(0u));
    CHECK(!env.hwEncrypted && env.destroySessionCalls == 1u);
    CHECK(ctrl.getHdcpStateAttr(0u).value == 0u);
}

void test_lifecycle_teardown_and_s3_unload_order() {
    TestHarness &h = harness();
    MockHwEnv &env = h.env;
    DisplayHdcpController &ctrl = h.ctrl;
    const DisplayBinding b = makeDpBinding(0u);
    ctrl.bindHead(0u, b, true);

    // 1. HPD unplug tears down cleanly with exactly 1 destroy_session (no double-destroy) and zero shmem.
    CHECK(ctrl.authenticateHead(0u));
    env.destroySessionCalls = 0u;
    ctrl.onHpdUnplug(0u);
    CHECK(!env.hwEncrypted && env.destroySessionCalls == 1u);
    CHECK(env.shmemIsAllZero());
    CHECK(ctrl.getHdcpStateAttr(0u).value == 0u);

    // 2. Modeset begin -> complete
    ctrl.bindHead(0u, b, true);
    CHECK(ctrl.authenticateHead(0u));
    env.destroySessionCalls = 0u;
    ctrl.onModesetBegin(0u);
    CHECK(!env.hwEncrypted && env.destroySessionCalls == 1u);
    CHECK(!ctrl.authenticateHead(0u)); // Refused while modeset active
    ctrl.onModesetComplete(0u, b, true);
    CHECK(ctrl.authenticateHead(0u));

    // 3. DPMS blank -> wake
    env.destroySessionCalls = 0u;
    ctrl.onDpmsBlank(0u);
    CHECK(!env.hwEncrypted && env.destroySessionCalls == 1u);
    CHECK(!ctrl.authenticateHead(0u)); // Refused while DPMS blanked
    ctrl.onDpmsWake(0u);
    CHECK(ctrl.authenticateHead(0u));

    // 4. S3 suspend -> resume: verifies DESTROY_ALL_SESSIONS, HDCP unloaded strictly before DTM,
    //    shmem zeroed, and clean re-authentication after wake.
    env.unloadOrderCount = 0u;
    env.destroyAllCalls  = 0u;
    ctrl.onS3Suspend();
    CHECK(!env.hwEncrypted && !env.hdcpLoaded && !env.dtmLoaded);
    CHECK(env.destroyAllCalls == 1u);
    CHECK(env.unloadOrderCount == 2u &&
          env.unloadOrder[0] == TaFwType::Hdcp &&
          env.unloadOrder[1] == TaFwType::Dtm);
    CHECK(env.shmemIsAllZero());
    CHECK(!ctrl.authenticateHead(0u)); // Refused while suspended

    ctrl.onS3Resume();
    CHECK(ctrl.authenticateHead(0u));
    CHECK(ctrl.getHdcpStateAttr(0u).value == 2u);
}

void test_kill_switch_garnet_hdcp_0() {
    TestHarness &h = harness();
    MockHwEnv &env = h.env;
    DisplayHdcpController &ctrl = h.ctrl;
    ctrl.bindHead(0u, makeDpBinding(0u), true);
    CHECK(ctrl.authenticateHead(0u));

    // Flip garnet-hdcp=0: immediately tears down & unloads TAs.
    env.unloadOrderCount = 0u;
    ctrl.setBootPolicy(/*argPresent=*/true, /*argValue=*/0u);
    CHECK(!ctrl.isBootPolicyEnabled());
    CHECK(!env.hwEncrypted && !env.hdcpLoaded && !env.dtmLoaded);
    CHECK(env.unloadOrderCount == 2u &&
          env.unloadOrder[0] == TaFwType::Hdcp &&
          env.unloadOrder[1] == TaFwType::Dtm);
    CHECK(env.shmemIsAllZero());

    // Zero PSP TA loads and zero AUX/I2C traffic after kill-switch.
    const uint32_t prevLoads = env.dtmLoadCalls + env.hdcpLoadCalls;
    const uint32_t prevAux   = env.dpcdReads + env.dpcdWrites;
    CHECK(!ctrl.authenticateHead(0u));
    CHECK(!ctrl.getHdcpLimitAttr(0u).supported);
    CHECK(!ctrl.setHdcpLimitAttr(0u, 0u).supported);
    CHECK(!ctrl.setHdcpStateAttr(0u, 1u).supported);
    CHECK((env.dtmLoadCalls + env.hdcpLoadCalls) == prevLoads);
    CHECK((env.dpcdReads + env.dpcdWrites) == prevAux);
}

void test_hdcp_limit_attribute_and_type1() {
    TestHarness &h = harness();
    MockHwEnv &env = h.env;
    DisplayHdcpController &ctrl = h.ctrl;
    env.sinkHdcp23 = false;
    env.sinkHdcp14 = true;
    ctrl.bindHead(0u, makeHdmiBinding(0u), true);

    CHECK(ctrl.authenticateHead(0u));
    CHECK(ctrl.getHdcpStateAttr(0u).value == 1u);

    // Enforcing Type 1 only (NoHDCP1x | NoHDCP20Type0 = 0x3) immediately tears down HDCP 1.4!
    const HdcpAttrResult lim = ctrl.setHdcpLimitAttr(0u, kHdcpLimitNoHdcp1x | kHdcpLimitNoHdcp20Type0);
    CHECK(lim.supported && lim.ok && lim.value == (kHdcpLimitNoHdcp1x | kHdcpLimitNoHdcp20Type0));
    CHECK(!env.hwEncrypted && ctrl.getHdcpStateAttr(0u).value == 0u);
    // Re-auth on HDCP 1.4-only sink fails closed with Type1RequiresHdcp23.
    CHECK(!ctrl.authenticateHead(0u));
    HdcpCapabilityReport rep {};
    CHECK(ctrl.getCapabilityReport(0u, &rep));
    CHECK(rep.last_failure == FailureReason::Type1RequiresHdcp23);

    // Verify secondary GarnetFramebuffer attribute forwarding contract.
    CHECK(garnetaccel::fb_attr_forwards_to_nub(garnetaccel::kFbAttrHdcp));
    CHECK(garnetaccel::fb_attr_forwards_to_nub(garnetaccel::kFbAttrHdcpState));
}

void test_ta_init_failure_backoff_and_abi_offsets() {
    // Upstream Linux drivers/gpu/drm/amd/display/modules/hdcp/hdcp_psp.h ABI invariants.
    CHECK(TaHdcpCmd::Initialize == 0u);
    CHECK(TaHdcpCmd::Hdcp1CreateSession == 1u);
    CHECK(TaHdcpCmd::Hdcp2CreateSessionV2 == 14u);
    CHECK(TaDtmCmd::TopologyUpdateV2 == 2u);
    CHECK(TaDtmCmd::TopologyAssrEn == 3u);
    CHECK(TaDtmCmd::TopologyUpdateV3 == 4u);
    CHECK(TaDtmDioOutputType::Direct == 1u);
    CHECK(TaDtmHdcpMaxVer::Hdcp23 == 23u);
    CHECK(offsetof(TaHdcpSharedMemory, out_msg) == 5136u);

    TestHarness &h = harness();
    MockHwEnv &env = h.env;
    DisplayHdcpController &ctrl = h.ctrl;
    env.failInitialize = true;
    ctrl.bindHead(0u, makeDpBinding(0u), true);

    for (uint32_t i = 0u; i < 6u; ++i) {
        CHECK(!ctrl.authenticateHead(0u));
    }
    // Latch stops spinning PSP load/unload after 3 consecutive TA INITIALIZE failures.
    CHECK(env.dtmLoadCalls == 3u && env.hdcpLoadCalls == 3u);
    CHECK(!env.dtmLoaded && !env.hdcpLoaded);

    // S3 resume clears the failure latch so recovery works on fresh PSP state.
    env.failInitialize = false;
    ctrl.onS3Suspend();
    ctrl.onS3Resume();
    CHECK(ctrl.authenticateHead(0u));
    CHECK(ctrl.getHdcpStateAttr(0u).value == 2u);
}

void test_multi_head_independent_sessions() {
    TestHarness &h = harness();
    DisplayHdcpController &ctrl = h.ctrl;
    ctrl.bindHead(0u, makeDpBinding(0u), true);
    ctrl.bindHead(1u, makeHdmiBinding(1u), true);

    CHECK(ctrl.authenticateHead(0u));
    CHECK(ctrl.authenticateHead(1u));
    CHECK(ctrl.getHdcpStateAttr(0u).value == 2u);
    CHECK(ctrl.getHdcpStateAttr(1u).value == 2u);

    // Unplug secondary head 1: head 1 fails closed while primary head 0 stays authenticated.
    ctrl.onHpdUnplug(1u);
    CHECK(ctrl.getHdcpStateAttr(1u).value == 0u);
    CHECK(ctrl.getHdcpStateAttr(0u).value == 2u);

    // Disable head 0 via 'sHDC' = 0.
    const HdcpAttrResult offRes = ctrl.setHdcpStateAttr(0u, 0u);
    CHECK(offRes.supported && offRes.ok && offRes.value == 0u);
    CHECK(ctrl.getHdcpStateAttr(0u).value == 0u);
}

void test_dual_display_dtm_topology_and_async_modeset_resume() {
    TestHarness &h = harness();
    MockHwEnv &env = h.env;
    DisplayHdcpController &ctrl = h.ctrl;

    // Head 0: DP UHBR (HPO) on OTG 0, AUX 0, HPO link 0 mapped to physical PHY 2.
    DisplayBinding dp0 = makeDpBinding(0u);
    HdcpHeadBinding hb0(dp0, /*phyId=*/2u, /*dioOutputId=*/2u,
                        TaDtmDioOutputType::Direct, /*linkCap=*/1u,
                        /*hpo=*/true, /*frl=*/false);
    // Head 1: secondary HDMI 2.1 FRL on OTG 2, DDC 3, link 3 -> must report Frl (not Dig).
    DisplayBinding hdmi1 = makeHdmiBinding(1u);
    hdmi1.otg = 2u;
    hdmi1.dig = 2u;
    hdmi1.link = 3u;
    hdmi1.aux_or_ddc = 3u;
    hdmi1.display_id = 2u;
    HdcpHeadBinding hb1(hdmi1, /*phyId=*/3u, /*dioOutputId=*/3u,
                        TaDtmDioOutputType::Direct, /*linkCap=*/1u,
                        /*hpo=*/false, /*frl=*/true);

    ctrl.bindHead(0u, hb0, true);
    ctrl.bindHead(1u, hb1, true);

    // Requesting auth on head 0 loads TAs and eagerly registers BOTH connected heads in DTM.
    const HdcpAttrResult req0 = ctrl.setHdcpStateAttr(0u, 1u);
    CHECK(req0.supported && req0.ok);
    CHECK(env.dtmActiveCount == 2u);
    CHECK(env.lastDtmHandle == 2u);
    CHECK(env.lastDtmEncoderType == TaDtmEncoderType::Frl);
    CHECK(env.lastDtmController == 3u && env.lastDtmDdcLine == 4u);
    CHECK(env.lastDtmPhyId == 3u && env.lastDtmDioOutputId == 3u && env.lastDtmLinkCap == 1u);

    // Completing pending async work authenticates head 0 without re-registering DTM.
    const uint32_t dtmBeforeAuth = env.dtmV3Calls;
    CHECK(ctrl.runPendingAuthWork(0u));
    CHECK(ctrl.getHdcpStateAttr(0u).value == 2u);
    CHECK(env.dtmV3Calls == dtmBeforeAuth);

    // Modeset on head 0 tears down and automatically re-queues async auth on completion.
    ctrl.onModesetBegin(0u);
    CHECK(ctrl.getHdcpStateAttr(0u).value == 0u);
    ctrl.onModesetComplete(0u, hb0, true);
    CHECK(env.lastDtmHandle == 1u && env.lastDtmController == 1u &&
          env.lastDtmDdcLine == 1u && env.lastDtmPhyId == 2u &&
          env.lastDtmEncoderType == TaDtmEncoderType::Dp2);
    CHECK(ctrl.runPendingAuthWork(0u));
    CHECK(ctrl.getHdcpStateAttr(0u).value == 2u);

    // Requesting auth on secondary HDMI FRL head 1 also authenticates cleanly via async worker.
    const HdcpAttrResult req1 = ctrl.setHdcpStateAttr(1u, 1u);
    CHECK(req1.supported && req1.ok);
    CHECK(ctrl.runPendingAuthWork(1u));
    CHECK(ctrl.getHdcpStateAttr(1u).value == 2u);

    // Shutdown cleanly drains and clears pending workers.
    ctrl.onShutdown(/*skipTaUnload=*/false);
    CHECK(!ctrl.runPendingAuthWork(0u) && !ctrl.runPendingAuthWork(1u));
    CHECK(!ctrl.isLinkPollArmed());
}

void test_periodic_link_poll_and_secondary_dp_cp_irq() {
    TestHarness &h = harness();
    MockHwEnv &env = h.env;
    DisplayHdcpController &ctrl = h.ctrl;

    // Bind two DP heads on non-zero OTG/AUX instances (OTG 1 / AUX 2 and OTG 3 / AUX 1)
    // to verify multi-monitor parameterization without hardcoding OTG0/AUX0.
    DisplayBinding dpPrimary = makeDpBinding(0u);
    dpPrimary.otg = 1u;
    dpPrimary.dig = 1u;
    dpPrimary.link = 1u;
    dpPrimary.aux_or_ddc = 2u;
    dpPrimary.display_id = 1u;

    DisplayBinding dpSecondary = makeDpBinding(1u);
    dpSecondary.otg = 3u;
    dpSecondary.dig = 3u;
    dpSecondary.link = 3u;
    dpSecondary.aux_or_ddc = 1u;
    dpSecondary.display_id = 2u;

    ctrl.bindHead(0u, dpPrimary, true);
    ctrl.bindHead(1u, dpSecondary, true);

    CHECK(ctrl.authenticateHead(0u));
    CHECK(ctrl.authenticateHead(1u));
    CHECK(ctrl.isLinkPollArmed());

    // Periodic poll across all authenticated heads succeeds while both links are healthy.
    env.nowMs += DisplayHdcpController::kLinkIntegrityPollIntervalMs;
    CHECK(ctrl.pollAllAuthenticatedHeads() == 2u);
    CHECK(ctrl.getHdcpStateAttr(0u).value == 2u);
    CHECK(ctrl.getHdcpStateAttr(1u).value == 2u);
    CHECK(ctrl.isLinkPollArmed());

    // Inject DP CP_IRQ link failure on secondary DP head via parameterized AUX forwarding.
    // Primary head (AUX 2 / OTG 1) must stay authenticated; secondary head (AUX 1 / OTG 3)
    // must tear down fail-closed and automatically queue re-authentication.
    env.dpLinkFail = true;
    CHECK(!ctrl.forwardDpCpIrqByAux(1u));
    CHECK(ctrl.getHdcpStateAttr(1u).value == 0u);
    CHECK(ctrl.getHdcpStateAttr(0u).value == 2u);
    CHECK(ctrl.isLinkPollArmed());

    // Clear sink fault and drain queued re-auth worker on secondary head: must recover cleanly.
    env.dpLinkFail = false;
    CHECK(ctrl.runPendingAuthWork(1u));
    CHECK(ctrl.getHdcpStateAttr(1u).value == 2u);

    // Inject link failure during periodic poll across all authenticated heads:
    // both heads fail closed, disarm link poll, and automatically queue re-authentication.
    env.dpLinkFail = true;
    env.nowMs += DisplayHdcpController::kLinkIntegrityPollIntervalMs;
    CHECK(ctrl.pollAllAuthenticatedHeads() == 0u);
    CHECK(ctrl.getHdcpStateAttr(0u).value == 0u);
    CHECK(ctrl.getHdcpStateAttr(1u).value == 0u);
    CHECK(!ctrl.isLinkPollArmed());

    // Clear fault and verify automatic re-auth recovery across both heads + link poll re-arm.
    env.dpLinkFail = false;
    CHECK(ctrl.runAllPendingAuthWork() == 2u);
    CHECK(ctrl.getHdcpStateAttr(0u).value == 2u);
    CHECK(ctrl.getHdcpStateAttr(1u).value == 2u);
    CHECK(ctrl.isLinkPollArmed());

    // Forwarding CP_IRQ by OTG index (OTG 3 -> head 1) routes cleanly to secondary head only.
    env.dpLinkFail = true;
    CHECK(!ctrl.forwardDpCpIrqByOtg(3u));
    CHECK(ctrl.getHdcpStateAttr(1u).value == 0u);
    CHECK(ctrl.getHdcpStateAttr(0u).value == 2u);
    env.dpLinkFail = false;

    // Unknown AUX / OTG indices fail closed without disturbing active sessions.
    CHECK(!ctrl.forwardDpCpIrqByAux(5u));
    CHECK(!ctrl.forwardDpCpIrqByOtg(5u));
    CHECK(ctrl.getHdcpStateAttr(0u).value == 2u);
}

} // namespace

int main() {
    struct TestCase { const char *name; void (*fn)(); };
    const TestCase cases[] = {
        { "hdmi_i2c_chunk_planner",              test_hdmi_i2c_chunk_planner },
        { "ta_absent_and_partial_load_fail_closed", test_ta_absent_and_partial_load_fail_closed },
        { "ta_status_error_never_fakes_encryption", test_ta_status_error_never_fakes_encryption },
        { "dp_hdcp23_e2e_and_cp_irq",            test_dp_hdcp23_e2e_and_cp_irq },
        { "hdmi_hdcp23_and_v2_dtm_fallback",     test_hdmi_hdcp23_and_v2_dtm_fallback },
        { "hdmi_hdcp14_fallback_and_ri_mismatch", test_hdmi_hdcp14_fallback_and_ri_mismatch },
        { "lifecycle_teardown_and_s3_unload_order", test_lifecycle_teardown_and_s3_unload_order },
        { "kill_switch_garnet_hdcp_0",           test_kill_switch_garnet_hdcp_0 },
        { "hdcp_limit_attribute_and_type1",      test_hdcp_limit_attribute_and_type1 },
        { "ta_init_failure_backoff_and_abi_offsets", test_ta_init_failure_backoff_and_abi_offsets },
        { "multi_head_independent_sessions",     test_multi_head_independent_sessions },
        { "dual_display_dtm_topology_and_async_modeset_resume",
          test_dual_display_dtm_topology_and_async_modeset_resume },
        { "periodic_link_poll_and_secondary_dp_cp_irq",
          test_periodic_link_poll_and_secondary_dp_cp_irq },
    };

    for (const auto &tc : cases) {
        gScenario = tc.name;
        const unsigned before = gFailures;
        tc.fn();
        printf("%s %s\n", before == gFailures ? "PASS" : "FAIL", tc.name);
    }
    printf("dcn41_hdcp_hw_test: %zu scenarios, %u failed checks\n",
           sizeof(cases) / sizeof(cases[0]), gFailures);
    return gFailures == 0u ? 0 : 1;
}
