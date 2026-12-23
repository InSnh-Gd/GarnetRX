// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Copyright (c) Advanced Micro Devices, Inc. (Linux drivers/gpu/drm/amd/display/modules/hdcp/hdcp_psp.h).
//
// Freestanding ABI marshaling for AMD PSP DTM + HDCP Trusted Applications,
// DCN 4.01 HDMI DC_I2C multi-chunk transfer planning, macOS IOFramebuffer
// 'hdcp'/'sHDC' attribute policy mapping, and honest telemetry formatting.
// Zero IOKit or OS framework includes (host-testable under ASan+UBSan).

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../amd/psp_ta_pure.h"
#include "dcn41_hdcp_pure.h"

namespace garnet {
namespace dcn {
namespace hdcp_hw {

constexpr uint32_t kMaxHeads = 4u;

// ---- Zero-Optimization Secret Scrubbing ----

inline void secure_zero(void *ptr, size_t len) {
    if (!ptr || len == 0u) return;
    volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

// ---- AMD PSP DTM TA Shared-Memory ABI (ta_dtm_if.h / hdcp_psp.h) ----

enum class TaDtmStatus : uint32_t {
    Success                   = 0x00u,
    GenericFailure            = 0x01u,
    InvalidParameter          = 0x02u,
    NullPointer               = 0x03u,
    InvalidCommand            = 0x04u,
};

namespace TaDtmEncoderType {
    constexpr uint32_t Dig = 0x10u; // Standard DIO DIG (TMDS / DP 1.4 SST)
    constexpr uint32_t Frl = 0x20u; // HPO HDMI 2.1 FRL
    constexpr uint32_t Dp2 = 0x30u; // HPO DP 2.0/2.1 UHBR
}

namespace TaDtmDioOutputType {
    constexpr uint32_t Invalid = 0u;
    constexpr uint32_t Direct  = 1u;
    constexpr uint32_t Dpia    = 2u;
}

namespace TaDtmHdcpMaxVer {
    constexpr uint32_t None   = 0u;
    constexpr uint32_t Hdcp1x = 10u;
    constexpr uint32_t Hdcp20 = 20u;
    constexpr uint32_t Hdcp21 = 21u;
    constexpr uint32_t Hdcp22 = 22u;
    constexpr uint32_t Hdcp23 = 23u;
}

// Per-head display routing plus the explicit DTM encoder/PHY identifiers that
// cannot be inferred from the compact DisplayBinding alone (notably when an
// HPO stream/link encoder index differs from the physical transmitter index).
struct HdcpHeadBinding : public rdna4hdcp::DisplayBinding {
    uint32_t phy_id = 0u;
    uint32_t dio_output_id = 0u;
    uint32_t dio_output_type = TaDtmDioOutputType::Direct;
    uint32_t link_hdcp_cap = 1u;
    bool     is_hpo = false;
    bool     is_frl = false;

    HdcpHeadBinding() = default;
    HdcpHeadBinding(const rdna4hdcp::DisplayBinding &b)
        : rdna4hdcp::DisplayBinding(b),
          phy_id(b.link),
          dio_output_id(b.link),
          dio_output_type(TaDtmDioOutputType::Direct),
          link_hdcp_cap(1u) {}
    HdcpHeadBinding(const rdna4hdcp::DisplayBinding &b, uint32_t phyId,
                    uint32_t dioOutputId,
                    uint32_t dioOutputType = TaDtmDioOutputType::Direct,
                    uint32_t linkCap = 1u,
                    bool hpo = false, bool frl = false)
        : rdna4hdcp::DisplayBinding(b),
          phy_id(phyId),
          dio_output_id(dioOutputId),
          dio_output_type(dioOutputType),
          link_hdcp_cap(linkCap),
          is_hpo(hpo),
          is_frl(frl) {}
    uint32_t resolve_phy_id() const { return phy_id; }
    uint32_t resolve_dio_output_id() const { return dio_output_id; }
};

struct TaDtmTopologyUpdateV2 {
    uint32_t display_handle;
    uint32_t is_active;
    uint32_t is_miracast;
    uint32_t controller;
    uint32_t ddc_line;
    uint32_t dig_be;
    uint32_t dig_fe;
    uint32_t dp_mst_vcid;
    uint32_t is_assr;
    uint32_t max_hdcp_supported_version;
};

struct TaDtmTopologyUpdateV3 {
    uint32_t display_handle;
    uint32_t is_active;
    uint32_t is_miracast;
    uint32_t controller;
    uint32_t ddc_line;
    uint32_t dig_be;
    uint32_t dig_fe;
    uint32_t dp_mst_vcid;
    uint32_t is_assr;
    uint32_t max_hdcp_supported_version;
    uint32_t encoder_type;
    uint32_t phy_id;
    uint32_t link_hdcp_cap;
    uint32_t dio_output_type;
    uint32_t dio_output_id;
};

struct TaDtmTopologyAssrEnable {
    uint32_t display_topology_dig_be_index;
};

union TaDtmCmdInput {
    TaDtmTopologyUpdateV2   topology_update_v2;
    TaDtmTopologyAssrEnable topology_assr_enable;
    TaDtmTopologyUpdateV3   topology_update_v3;
};

union TaDtmCmdOutput {
    uint32_t reserved;
};

struct TaDtmSharedMemory {
    uint32_t       cmd_id;
    uint32_t       resp_id;
    uint32_t       dtm_status;
    uint32_t       reserved;
    TaDtmCmdInput  dtm_in_message;
    TaDtmCmdOutput dtm_out_message;
};
static_assert(offsetof(TaDtmSharedMemory, dtm_out_message) == 76u,
              "TaDtmSharedMemory layout must match upstream Linux ta_dtm_shared_memory");
static_assert(sizeof(TaDtmSharedMemory) <= amdgpu::psp_ta::kTaDtmSharedMemBytes,
              "TaDtmSharedMemory must fit inside 16 KiB PSP DTM shared buffer");

// ---- AMD PSP HDCP TA Shared-Memory ABI (ta_hdcp_if.h / hdcp_psp.h) ----

enum class TaHdcpStatus : uint32_t {
    Success                      = 0x00u,
    GenericFailure               = 0x01u,
    NullPointer                  = 0x02u,
    FailedAllocatingSession      = 0x03u,
    FailedSetupTx                = 0x04u,
    InvalidParameter             = 0x05u,
    VhxError                     = 0x06u,
    SessionNotClosedProperly     = 0x07u,
    SrmFailure                   = 0x08u,
    MstAlreadyStarted            = 0x09u,
    AkeSendCertFailure           = 0x0Au,
    AkeNoStoredKmFailure         = 0x0Bu,
    AkeSendHPrimeFailure         = 0x0Cu,
    LcSendLPrimeFailure          = 0x0Du,
    SkeSendEksFailure            = 0x0Eu,
    RepAuthSendRxIdListFailure   = 0x0Fu,
};

enum class TaHdcpAuthStatus : uint32_t {
    AuthFailed         = 0u,
    AuthSuccess        = 1u,
    AuthPending        = 2u,
};

enum class TaHdcp2Version : uint32_t {
    Unknown = 0u,
    Ver20   = 20u,
    Ver21   = 21u,
    Ver22   = 22u,
    Ver23   = 23u,
};

namespace TaHdcp2ContentTypeNeg {
    constexpr uint32_t ForceType0   = 1u;
    constexpr uint32_t ForceType1   = 2u;
    constexpr uint32_t MaxSupported = 3u;
}

constexpr uint32_t kPspHdcpSrmFirstGenMaxSize = 5120u;

namespace TaHdcp2MsgId {
    constexpr uint32_t NullMessage            = 1u;
    constexpr uint32_t AkeInit                = 2u;
    constexpr uint32_t AkeSendCert            = 3u;
    constexpr uint32_t AkeNoStoredKm          = 4u;
    constexpr uint32_t AkeStoredKm            = 5u;
    constexpr uint32_t AkeSendRrx             = 6u;
    constexpr uint32_t AkeSendHPrime          = 7u;
    constexpr uint32_t AkeSendPairingInfo     = 8u;
    constexpr uint32_t LcInit                 = 9u;
    constexpr uint32_t LcSendLPrime           = 10u;
    constexpr uint32_t SkeSendEks             = 11u;
    constexpr uint32_t RepAuthSendRecvIdList  = 12u;
    constexpr uint32_t RepAuthVerifyRecvId    = 13u;
    constexpr uint32_t RepAuthSendAck         = 15u;
    constexpr uint32_t RepAuthStreamManage    = 16u;
    constexpr uint32_t RepAuthStreamReady     = 17u;
    constexpr uint32_t SignalContentTypeDp    = 129u;
}

constexpr uint32_t kTaHdcp1AnSize            = 8u;
constexpr uint32_t kTaHdcp1KsvSize           = 5u;
constexpr uint32_t kTaHdcp1MaxKsvEntries     = 127u;
constexpr uint32_t kTaHdcp1VPrimeSize        = 20u;

constexpr uint32_t kTaHdcp2MsgSizeAkeInit         = 12u;
constexpr uint32_t kTaHdcp2MsgSizeAkeSendCert     = 534u;
constexpr uint32_t kTaHdcp2MsgSizeAkeNoStoredKm   = 129u;
constexpr uint32_t kTaHdcp2MsgSizeAkeStoredKm     = 33u;
constexpr uint32_t kTaHdcp2MsgSizeAkeSendHPrime   = 33u;
constexpr uint32_t kTaHdcp2MsgSizeAkePairingInfo  = 17u;
constexpr uint32_t kTaHdcp2MsgSizeLcInit          = 9u;
constexpr uint32_t kTaHdcp2MsgSizeLcSendLPrime    = 33u;
constexpr uint32_t kTaHdcp2MsgSizeSkeSendEks      = 25u;
constexpr uint32_t kTaHdcp2MsgSizeRepSendRxIdList = 177u;
constexpr uint32_t kTaHdcp2MsgSizeRepSendAck      = 17u;
constexpr uint32_t kTaHdcp2MsgSizeRepStreamManage = 139u;
constexpr uint32_t kTaHdcp2MsgSizeRepStreamReady  = 33u;
constexpr uint32_t kTaHdcp2MsgSizeStreamTypeDp    = 1u;

constexpr uint32_t kTaHdcp2RxBufMaxSize =
    kTaHdcp2MsgSizeAkeSendCert + kTaHdcp2MsgSizeAkeSendHPrime + kTaHdcp2MsgSizeAkePairingInfo; // 584 B
constexpr uint32_t kTaHdcp2TxBufMaxSize =
    kTaHdcp2MsgSizeAkeNoStoredKm + kTaHdcp2MsgSizeAkeStoredKm + 6u; // 168 B

// Natural C alignment (matches upstream Linux drivers/gpu/drm/amd/display/modules/hdcp/hdcp_psp.h).

struct TaHdcp1CreateSessionInput {
    uint8_t display_handle;
};

struct TaHdcp1CreateSessionOutput {
    uint32_t session_handle;
    uint8_t  an_primary[kTaHdcp1AnSize];
    uint8_t  aksv_primary[kTaHdcp1KsvSize];
    uint8_t  ainfo_primary;
    uint8_t  an_secondary[kTaHdcp1AnSize];
    uint8_t  aksv_secondary[kTaHdcp1KsvSize];
    uint8_t  ainfo_secondary;
};

struct TaHdcp1DestroySessionInput {
    uint32_t session_handle;
};

struct TaHdcp1FirstPartAuthInput {
    uint32_t session_handle;
    uint8_t  bksv_primary[kTaHdcp1KsvSize];
    uint8_t  bksv_secondary[kTaHdcp1KsvSize];
    uint8_t  bcaps;
    uint16_t r0_prime_primary;
    uint16_t r0_prime_secondary;
};

struct TaHdcp1FirstPartAuthOutput {
    uint32_t authentication_status;
};

struct TaHdcp1SecondPartAuthInput {
    uint32_t session_handle;
    uint16_t bstatus_binfo;
    uint8_t  ksv_list[kTaHdcp1MaxKsvEntries][kTaHdcp1KsvSize];
    uint32_t ksv_list_size;
    uint8_t  pj_prime;
    uint8_t  v_prime[kTaHdcp1VPrimeSize];
};

struct TaHdcp1SecondPartAuthOutput {
    uint32_t authentication_status;
};

struct TaHdcp1EnableEncryptionInput {
    uint32_t session_handle;
};

struct TaHdcp1EnableDpStreamEncryptionInput {
    uint32_t session_handle;
    uint32_t display_handle;
};

struct TaHdcp1GetEncryptionStatusInput {
    uint32_t session_handle;
};

struct TaHdcp1GetEncryptionStatusOutput {
    uint32_t protection_level;
};

struct TaHdcp2CreateSessionInputV2 {
    uint32_t display_handle;
    uint32_t negotiate_content_type;
};

struct TaHdcp2CreateSessionOutputV2 {
    uint32_t session_handle;
};

struct TaHdcp2DestroySessionInput {
    uint32_t session_handle;
};

struct TaHdcp2SetEncryptionInput {
    uint32_t session_handle;
};

struct TaHdcp2EnableDpStreamEncryptionInput {
    uint32_t session_handle;
    uint32_t display_handle;
};

struct TaHdcp2GetEncryptionStatusInput {
    uint32_t session_handle;
};

struct TaHdcp2GetEncryptionStatusOutput {
    uint32_t hdcp2_type;
    uint32_t protection_level;
};

struct TaHdcp2MsgDesc {
    uint32_t msg_id;
    uint32_t msg_size;
};

struct TaHdcp2ProcessAuthMsgInputV2 {
    TaHdcp2MsgDesc msg1_desc;
    TaHdcp2MsgDesc msg2_desc;
    TaHdcp2MsgDesc msg3_desc;
    uint8_t        receiver_message[kTaHdcp2RxBufMaxSize];
};

struct TaHdcp2PrepareAuthMsgInputV2 {
    uint32_t msg1_id;
    uint32_t msg2_id;
};

struct TaHdcp2ProcessPrepareInputV2 {
    uint32_t                     session_handle;
    TaHdcp2ProcessAuthMsgInputV2 process;
    TaHdcp2PrepareAuthMsgInputV2 prepare;
};

struct TaHdcp2ProcessAuthMsgOutputV2 {
    uint32_t hdcp_version;
    uint32_t is_km_stored;
    uint32_t is_locality_precompute_support;
    uint32_t is_repeater;
    uint32_t msg1_status;
    uint32_t msg2_status;
    uint32_t msg3_status;
};

struct TaHdcp2PrepareAuthMsgOutputV2 {
    uint32_t       msg1_status;
    uint32_t       msg2_status;
    TaHdcp2MsgDesc msg1_desc;
    TaHdcp2MsgDesc msg2_desc;
    uint8_t        prepare_message[kTaHdcp2TxBufMaxSize];
};

struct TaHdcp2ProcessPrepareOutputV2 {
    uint32_t                      authentication_status;
    TaHdcp2ProcessAuthMsgOutputV2 process;
    TaHdcp2PrepareAuthMsgOutputV2 prepare;
};

struct TaHdcpSetSrmInput {
    uint32_t srm_buf_size;
    uint8_t  srm_buf[kPspHdcpSrmFirstGenMaxSize];
};

struct TaHdcpSetSrmOutput {
    uint8_t  valid_signature;
    uint32_t srm_version;
};

struct TaHdcpGetSrmOutput {
    uint32_t srm_version;
    uint32_t srm_buf_size;
    uint8_t  srm_buf[kPspHdcpSrmFirstGenMaxSize];
};

union TaHdcpCmdInput {
    TaHdcp1CreateSessionInput            hdcp1_create_session;
    TaHdcp1DestroySessionInput           hdcp1_destroy_session;
    TaHdcp1FirstPartAuthInput            hdcp1_first_part_authentication;
    TaHdcp1SecondPartAuthInput           hdcp1_second_part_authentication;
    TaHdcp1EnableEncryptionInput         hdcp1_enable_encryption;
    TaHdcp1EnableDpStreamEncryptionInput hdcp1_enable_dp_stream_encryption;
    TaHdcp1GetEncryptionStatusInput      hdcp1_get_encryption_status;
    TaHdcp2DestroySessionInput           hdcp2_destroy_session;
    TaHdcp2SetEncryptionInput            hdcp2_set_encryption;
    TaHdcp2GetEncryptionStatusInput      hdcp2_get_encryption_status;
    TaHdcp2CreateSessionInputV2          hdcp2_create_session_v2;
    TaHdcp2ProcessPrepareInputV2         hdcp2_prepare_process_authentication_message_v2;
    TaHdcp2EnableDpStreamEncryptionInput hdcp2_enable_dp_stream_encryption;
    TaHdcpSetSrmInput                    hdcp_set_srm;
};

union TaHdcpCmdOutput {
    TaHdcp1CreateSessionOutput       hdcp1_create_session;
    TaHdcp1FirstPartAuthOutput       hdcp1_first_part_authentication;
    TaHdcp1SecondPartAuthOutput      hdcp1_second_part_authentication;
    TaHdcp1GetEncryptionStatusOutput hdcp1_get_encryption_status;
    TaHdcp2GetEncryptionStatusOutput hdcp2_get_encryption_status;
    TaHdcp2CreateSessionOutputV2     hdcp2_create_session_v2;
    TaHdcp2ProcessPrepareOutputV2    hdcp2_prepare_process_authentication_message_v2;
    TaHdcpSetSrmOutput               hdcp_set_srm;
    TaHdcpGetSrmOutput               hdcp_get_srm;
};

struct TaHdcpSharedMemory {
    uint32_t        cmd_id;
    uint32_t        hdcp_status;
    uint32_t        reserved;
    TaHdcpCmdInput  in_msg;
    TaHdcpCmdOutput out_msg;
};
static_assert(offsetof(TaHdcpSharedMemory, hdcp_status) == 4u,
              "TaHdcpSharedMemory hdcp_status offset must match upstream hdcp_psp.h");
static_assert(offsetof(TaHdcpSharedMemory, in_msg) == 12u,
              "TaHdcpSharedMemory in_msg offset must match upstream hdcp_psp.h");
static_assert(offsetof(TaHdcpSharedMemory, out_msg) == 5136u,
              "TaHdcpSharedMemory out_msg offset must match upstream hdcp_psp.h (12 + 5124)");
static_assert(sizeof(TaHdcpSharedMemory) <= amdgpu::psp_ta::kTaHdcpSharedMemBytes,
              "TaHdcpSharedMemory must fit inside 16 KiB PSP HDCP shared buffer");

// ---- Pure Shared-Memory Fill & Validation Helpers ----

inline uint32_t select_dtm_encoder_type(rdna4hdcp::LinkTransport transport, bool isHpo, bool isFrl) {
    if (transport == rdna4hdcp::LinkTransport::HdmiI2c && isFrl) {
        return TaDtmEncoderType::Frl;
    }
    if (transport == rdna4hdcp::LinkTransport::DisplayPortAux && isHpo) {
        return TaDtmEncoderType::Dp2;
    }
    return TaDtmEncoderType::Dig;
}

inline void fill_dtm_topology_v3(TaDtmSharedMemory &shm,
                                 const HdcpHeadBinding &binding,
                                 bool enable, bool isHpo, bool isFrl,
                                 bool allowHdcp23) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaDtmCmd::TopologyUpdateV3;
    auto &in = shm.dtm_in_message.topology_update_v3;
    in.display_handle             = binding.display_id;
    in.is_active                  = enable ? 1u : 0u;
    in.is_miracast                = 0u;
    in.controller                 = binding.otg + 1u;       // CONTROLLER_ID_D0 + otg_inst (D0 == 1)
    in.ddc_line                   = binding.aux_or_ddc + 1u; // ddc_hw_inst + 1
    in.dig_be                     = binding.link;
    in.dig_fe                     = binding.dig;
    in.dp_mst_vcid                = 0u;
    in.is_assr                    = 0u;
    in.max_hdcp_supported_version = allowHdcp23 ? TaDtmHdcpMaxVer::Hdcp23 : TaDtmHdcpMaxVer::Hdcp1x;
    in.encoder_type               = select_dtm_encoder_type(binding.transport, isHpo, isFrl);
    in.phy_id                     = binding.phy_id;
    in.link_hdcp_cap              = binding.link_hdcp_cap ? 1u : 0u;
    in.dio_output_type            = binding.dio_output_type;
    in.dio_output_id              = binding.dio_output_id;
}

inline void fill_dtm_topology_v3(TaDtmSharedMemory &shm,
                                 const rdna4hdcp::DisplayBinding &binding,
                                 bool enable, bool isHpo, bool isFrl,
                                 bool allowHdcp23) {
    const HdcpHeadBinding headBinding(binding);
    fill_dtm_topology_v3(shm, headBinding, enable, isHpo, isFrl, allowHdcp23);
}

inline void fill_dtm_topology_v2(TaDtmSharedMemory &shm,
                                 const HdcpHeadBinding &binding,
                                 bool enable, bool allowHdcp23) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaDtmCmd::TopologyUpdateV2;
    auto &in = shm.dtm_in_message.topology_update_v2;
    in.display_handle             = binding.display_id;
    in.is_active                  = enable ? 1u : 0u;
    in.is_miracast                = 0u;
    in.controller                 = binding.otg + 1u;
    in.ddc_line                   = binding.aux_or_ddc + 1u;
    in.dig_be                     = binding.link;
    in.dig_fe                     = binding.dig;
    in.dp_mst_vcid                = 0u;
    in.is_assr                    = 0u;
    in.max_hdcp_supported_version = allowHdcp23 ? TaDtmHdcpMaxVer::Hdcp23 : TaDtmHdcpMaxVer::Hdcp1x;
}

inline void fill_dtm_topology_v2(TaDtmSharedMemory &shm,
                                 const rdna4hdcp::DisplayBinding &binding,
                                 bool enable, bool allowHdcp23) {
    const HdcpHeadBinding headBinding(binding);
    fill_dtm_topology_v2(shm, headBinding, enable, allowHdcp23);
}

inline bool validate_dtm_response(const TaDtmSharedMemory &shm) {
    return shm.dtm_status == static_cast<uint32_t>(TaDtmStatus::Success);
}

inline bool validate_hdcp_status(const TaHdcpSharedMemory &shm) {
    return shm.hdcp_status == static_cast<uint32_t>(TaHdcpStatus::Success);
}

inline void fill_hdcp_initialize(TaHdcpSharedMemory &shm) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::Initialize;
}

inline void fill_hdcp_destroy_all_sessions(TaHdcpSharedMemory &shm) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::HdcpDestroyAllSessions;
}

inline void fill_hdcp1_create_session(TaHdcpSharedMemory &shm, uint32_t displayId) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::Hdcp1CreateSession;
    shm.in_msg.hdcp1_create_session.display_handle = static_cast<uint8_t>(displayId & 0xFFu);
}

inline bool parse_hdcp1_create_session(const TaHdcpSharedMemory &shm,
                                       uint32_t *outHandle,
                                       uint8_t outAn[rdna4hdcp::kHdcp14AnBytes],
                                       uint8_t outAksv[rdna4hdcp::kHdcp14KsvBytes]) {
    if (!validate_hdcp_status(shm) || !outHandle || !outAn || !outAksv) return false;
    const auto &out = shm.out_msg.hdcp1_create_session;
    if (out.session_handle == 0u || out.session_handle == 0xFFFFu ||
        out.session_handle == 0xFFFFFFFFu) {
        return false;
    }
    if (!rdna4hdcp::ksv_is_valid(out.aksv_primary)) {
        return false;
    }
    *outHandle = out.session_handle;
    memcpy(outAn, out.an_primary, rdna4hdcp::kHdcp14AnBytes);
    memcpy(outAksv, out.aksv_primary, rdna4hdcp::kHdcp14KsvBytes);
    return true;
}

inline void fill_hdcp1_destroy_session(TaHdcpSharedMemory &shm, uint32_t sessionHandle) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::Hdcp1DestroySession;
    shm.in_msg.hdcp1_destroy_session.session_handle = sessionHandle;
}

inline void fill_hdcp1_first_part_auth(TaHdcpSharedMemory &shm, uint32_t sessionHandle,
                                       const uint8_t bksv[rdna4hdcp::kHdcp14KsvBytes],
                                       uint8_t bcaps, uint16_t r0Prime) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::Hdcp1FirstPartAuth;
    auto &in = shm.in_msg.hdcp1_first_part_authentication;
    in.session_handle   = sessionHandle;
    memcpy(in.bksv_primary, bksv, rdna4hdcp::kHdcp14KsvBytes);
    in.bcaps            = bcaps;
    in.r0_prime_primary = r0Prime;
}

inline bool validate_hdcp1_first_part_resp(const TaHdcpSharedMemory &shm) {
    if (!validate_hdcp_status(shm)) return false;
    return shm.out_msg.hdcp1_first_part_authentication.authentication_status ==
           static_cast<uint32_t>(TaHdcpAuthStatus::AuthSuccess);
}

inline bool fill_hdcp1_second_part_auth(TaHdcpSharedMemory &shm, uint32_t sessionHandle,
                                        uint16_t binfoOrBstatus,
                                        const uint8_t *ksvList, uint32_t ksvCount,
                                        const uint8_t vPrime[rdna4hdcp::kHdcp14VPrimeBytes]) {
    if (ksvCount > kTaHdcp1MaxKsvEntries || !vPrime) return false;
    if (ksvCount > 0u && !ksvList) return false;
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::Hdcp1SecondPartAuth;
    auto &in = shm.in_msg.hdcp1_second_part_authentication;
    in.session_handle = sessionHandle;
    in.bstatus_binfo  = binfoOrBstatus;
    in.ksv_list_size  = ksvCount * kTaHdcp1KsvSize;
    if (ksvCount > 0u) {
        memcpy(in.ksv_list, ksvList, static_cast<size_t>(in.ksv_list_size));
    }
    memcpy(in.v_prime, vPrime, kTaHdcp1VPrimeSize);
    return true;
}

inline bool validate_hdcp1_second_part_resp(const TaHdcpSharedMemory &shm) {
    if (!validate_hdcp_status(shm)) return false;
    return shm.out_msg.hdcp1_second_part_authentication.authentication_status ==
           static_cast<uint32_t>(TaHdcpAuthStatus::AuthSuccess);
}

inline void fill_hdcp1_enable_encryption(TaHdcpSharedMemory &shm, uint32_t sessionHandle) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::Hdcp1EnableEncryption;
    shm.in_msg.hdcp1_enable_encryption.session_handle = sessionHandle;
}

inline void fill_hdcp1_enable_dp_stream_encryption(TaHdcpSharedMemory &shm,
                                                   uint32_t sessionHandle,
                                                   uint32_t displayId) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::Hdcp1EnableDpStreamEncryption;
    shm.in_msg.hdcp1_enable_dp_stream_encryption.session_handle = sessionHandle;
    shm.in_msg.hdcp1_enable_dp_stream_encryption.display_handle = displayId;
}

inline void fill_hdcp1_get_encryption_status(TaHdcpSharedMemory &shm, uint32_t sessionHandle) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::Hdcp1GetEncryptionStatus;
    shm.in_msg.hdcp1_get_encryption_status.session_handle = sessionHandle;
}

inline bool parse_hdcp1_encryption_active(const TaHdcpSharedMemory &shm) {
    return validate_hdcp_status(shm) &&
           shm.out_msg.hdcp1_get_encryption_status.protection_level != 0u;
}

inline void fill_hdcp2_create_session_v2(TaHdcpSharedMemory &shm, uint32_t displayId) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::Hdcp2CreateSessionV2;
    shm.in_msg.hdcp2_create_session_v2.display_handle         = displayId;
    shm.in_msg.hdcp2_create_session_v2.negotiate_content_type = TaHdcp2ContentTypeNeg::MaxSupported;
}

inline bool parse_hdcp2_create_session_v2(const TaHdcpSharedMemory &shm, uint32_t *outHandle) {
    if (!validate_hdcp_status(shm) || !outHandle) return false;
    const uint32_t sid = shm.out_msg.hdcp2_create_session_v2.session_handle;
    if (sid == 0u || sid == 0xFFFFu || sid == 0xFFFFFFFFu) return false;
    *outHandle = sid;
    return true;
}

inline void fill_hdcp2_destroy_session(TaHdcpSharedMemory &shm, uint32_t sessionHandle) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::Hdcp2DestroySession;
    shm.in_msg.hdcp2_destroy_session.session_handle = sessionHandle;
}

inline void fill_hdcp2_set_encryption(TaHdcpSharedMemory &shm, uint32_t sessionHandle) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::Hdcp2SetEncryption;
    shm.in_msg.hdcp2_set_encryption.session_handle = sessionHandle;
}

inline void fill_hdcp2_enable_dp_stream_encryption(TaHdcpSharedMemory &shm,
                                                   uint32_t sessionHandle,
                                                   uint32_t displayId) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::Hdcp2EnableDpStreamEncryption;
    shm.in_msg.hdcp2_enable_dp_stream_encryption.session_handle = sessionHandle;
    shm.in_msg.hdcp2_enable_dp_stream_encryption.display_handle = displayId;
}

inline void fill_hdcp2_get_encryption_status(TaHdcpSharedMemory &shm, uint32_t sessionHandle) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::Hdcp2GetEncryptionStatus;
    shm.in_msg.hdcp2_get_encryption_status.session_handle = sessionHandle;
}

inline bool parse_hdcp2_encryption_active(const TaHdcpSharedMemory &shm) {
    return validate_hdcp_status(shm) &&
           shm.out_msg.hdcp2_get_encryption_status.protection_level != 0u;
}

inline void init_hdcp2_proc_prep(TaHdcpSharedMemory &shm, uint32_t sessionHandle) {
    secure_zero(&shm, sizeof(shm));
    shm.cmd_id = amdgpu::psp_ta::TaHdcpCmd::Hdcp2PrepareProcessAuthMsgV2;
    auto &in = shm.in_msg.hdcp2_prepare_process_authentication_message_v2;
    in.session_handle          = sessionHandle;
    in.process.msg1_desc.msg_id = TaHdcp2MsgId::NullMessage;
    in.process.msg2_desc.msg_id = TaHdcp2MsgId::NullMessage;
    in.process.msg3_desc.msg_id = TaHdcp2MsgId::NullMessage;
    in.prepare.msg1_id         = TaHdcp2MsgId::NullMessage;
    in.prepare.msg2_id         = TaHdcp2MsgId::NullMessage;
}

inline void fill_hdcp2_prepare_ake_init(TaHdcpSharedMemory &shm, uint32_t sessionHandle) {
    init_hdcp2_proc_prep(shm, sessionHandle);
    shm.in_msg.hdcp2_prepare_process_authentication_message_v2.prepare.msg1_id = TaHdcp2MsgId::AkeInit;
}

inline bool parse_hdcp2_prepare_ake_init(const TaHdcpSharedMemory &shm,
                                         uint8_t outRtx[rdna4hdcp::kHdcp2RtxBytes],
                                         uint8_t outTxCaps[rdna4hdcp::kHdcp2TxCapsBytes]) {
    if (!validate_hdcp_status(shm) || !outRtx || !outTxCaps) return false;
    const auto &out = shm.out_msg.hdcp2_prepare_process_authentication_message_v2;
    if (out.prepare.msg1_status != 0u) return false;
    const uint8_t *msg = out.prepare.prepare_message;
    if (msg[0] != rdna4hdcp::Hdcp2MsgId::AkeInit) return false;
    memcpy(outRtx, msg + 1u, rdna4hdcp::kHdcp2RtxBytes);
    memcpy(outTxCaps, msg + 1u + rdna4hdcp::kHdcp2RtxBytes, rdna4hdcp::kHdcp2TxCapsBytes);
    return true;
}

inline void fill_hdcp2_validate_cert_and_km(TaHdcpSharedMemory &shm, uint32_t sessionHandle,
                                            const uint8_t certRx[rdna4hdcp::kHdcp2CertRxBytes],
                                            const uint8_t rrx[rdna4hdcp::kHdcp2RrxBytes],
                                            const uint8_t rxCaps[rdna4hdcp::kHdcp2RxCapsBytes]) {
    init_hdcp2_proc_prep(shm, sessionHandle);
    auto &in = shm.in_msg.hdcp2_prepare_process_authentication_message_v2;
    in.process.msg1_desc.msg_id   = TaHdcp2MsgId::AkeSendCert;
    in.process.msg1_desc.msg_size = kTaHdcp2MsgSizeAkeSendCert;
    uint8_t *dst = in.process.receiver_message;
    dst[0] = rdna4hdcp::Hdcp2MsgId::AkeSendCert;
    memcpy(dst + 1u, certRx, rdna4hdcp::kHdcp2CertRxBytes);
    memcpy(dst + 1u + rdna4hdcp::kHdcp2CertRxBytes, rrx, rdna4hdcp::kHdcp2RrxBytes);
    memcpy(dst + 1u + rdna4hdcp::kHdcp2CertRxBytes + rdna4hdcp::kHdcp2RrxBytes,
           rxCaps, rdna4hdcp::kHdcp2RxCapsBytes);
    in.prepare.msg1_id = TaHdcp2MsgId::AkeNoStoredKm;
    in.prepare.msg2_id = TaHdcp2MsgId::AkeStoredKm;
}

inline bool parse_hdcp2_validate_cert_and_km(const TaHdcpSharedMemory &shm,
                                             bool *outUseStoredKm,
                                             uint8_t outEkpubKm[rdna4hdcp::kHdcp2EkpubKmBytes],
                                             uint8_t outEkhKm[rdna4hdcp::kHdcp2EkhKmBytes],
                                             uint8_t outM[rdna4hdcp::kHdcp2MBytes]) {
    if (!validate_hdcp_status(shm) || !outUseStoredKm || !outEkpubKm || !outEkhKm || !outM) {
        return false;
    }
    const auto &out = shm.out_msg.hdcp2_prepare_process_authentication_message_v2;
    if (out.process.msg1_status != 0u) return false;
    const uint8_t *buf = out.prepare.prepare_message;
    if (out.prepare.msg2_status == 0u &&
        buf[kTaHdcp2MsgSizeAkeNoStoredKm] == rdna4hdcp::Hdcp2MsgId::AkeStoredKm) {
        const uint8_t *stored = buf + kTaHdcp2MsgSizeAkeNoStoredKm;
        *outUseStoredKm = true;
        memcpy(outEkhKm, stored + 1u, rdna4hdcp::kHdcp2EkhKmBytes);
        memcpy(outM, stored + 1u + rdna4hdcp::kHdcp2EkhKmBytes, rdna4hdcp::kHdcp2MBytes);
        return true;
    }
    if (out.prepare.msg1_status == 0u && buf[0] == rdna4hdcp::Hdcp2MsgId::AkeNoStoredKm) {
        *outUseStoredKm = false;
        memcpy(outEkpubKm, buf + 1u, rdna4hdcp::kHdcp2EkpubKmBytes);
        return true;
    }
    return false;
}

inline void fill_hdcp2_validate_h_prime(TaHdcpSharedMemory &shm, uint32_t sessionHandle,
                                        const uint8_t hPrime[rdna4hdcp::kHdcp2HPrimeBytes]) {
    init_hdcp2_proc_prep(shm, sessionHandle);
    auto &in = shm.in_msg.hdcp2_prepare_process_authentication_message_v2;
    in.process.msg1_desc.msg_id   = TaHdcp2MsgId::AkeSendHPrime;
    in.process.msg1_desc.msg_size = kTaHdcp2MsgSizeAkeSendHPrime;
    in.process.receiver_message[0] = rdna4hdcp::Hdcp2MsgId::AkeSendHPrime;
    memcpy(in.process.receiver_message + 1u, hPrime, rdna4hdcp::kHdcp2HPrimeBytes);
}

inline bool validate_hdcp2_msg1_processed(const TaHdcpSharedMemory &shm) {
    if (!validate_hdcp_status(shm)) return false;
    return shm.out_msg.hdcp2_prepare_process_authentication_message_v2.process.msg1_status == 0u;
}

inline void fill_hdcp2_store_pairing_info(TaHdcpSharedMemory &shm, uint32_t sessionHandle,
                                          const uint8_t ekhKm[rdna4hdcp::kHdcp2EkhKmBytes]) {
    init_hdcp2_proc_prep(shm, sessionHandle);
    auto &in = shm.in_msg.hdcp2_prepare_process_authentication_message_v2;
    in.process.msg1_desc.msg_id   = TaHdcp2MsgId::AkeSendPairingInfo;
    in.process.msg1_desc.msg_size = kTaHdcp2MsgSizeAkePairingInfo;
    in.process.receiver_message[0] = rdna4hdcp::Hdcp2MsgId::AkeSendPairingInfo;
    memcpy(in.process.receiver_message + 1u, ekhKm, rdna4hdcp::kHdcp2EkhKmBytes);
}

inline void fill_hdcp2_prepare_lc_init(TaHdcpSharedMemory &shm, uint32_t sessionHandle) {
    init_hdcp2_proc_prep(shm, sessionHandle);
    shm.in_msg.hdcp2_prepare_process_authentication_message_v2.prepare.msg1_id = TaHdcp2MsgId::LcInit;
}

inline bool parse_hdcp2_prepare_lc_init(const TaHdcpSharedMemory &shm,
                                        uint8_t outRn[rdna4hdcp::kHdcp2RnBytes]) {
    if (!validate_hdcp_status(shm) || !outRn) return false;
    const auto &out = shm.out_msg.hdcp2_prepare_process_authentication_message_v2;
    if (out.prepare.msg1_status != 0u) return false;
    if (out.prepare.prepare_message[0] != rdna4hdcp::Hdcp2MsgId::LcInit) return false;
    memcpy(outRn, out.prepare.prepare_message + 1u, rdna4hdcp::kHdcp2RnBytes);
    return true;
}

inline void fill_hdcp2_validate_l_prime(TaHdcpSharedMemory &shm, uint32_t sessionHandle,
                                        const uint8_t lPrime[rdna4hdcp::kHdcp2LPrimeBytes]) {
    init_hdcp2_proc_prep(shm, sessionHandle);
    auto &in = shm.in_msg.hdcp2_prepare_process_authentication_message_v2;
    in.process.msg1_desc.msg_id   = TaHdcp2MsgId::LcSendLPrime;
    in.process.msg1_desc.msg_size = kTaHdcp2MsgSizeLcSendLPrime;
    in.process.receiver_message[0] = rdna4hdcp::Hdcp2MsgId::LcSendLPrime;
    memcpy(in.process.receiver_message + 1u, lPrime, rdna4hdcp::kHdcp2LPrimeBytes);
}

inline void fill_hdcp2_prepare_ske(TaHdcpSharedMemory &shm, uint32_t sessionHandle) {
    init_hdcp2_proc_prep(shm, sessionHandle);
    shm.in_msg.hdcp2_prepare_process_authentication_message_v2.prepare.msg1_id = TaHdcp2MsgId::SkeSendEks;
}

inline bool parse_hdcp2_prepare_ske(const TaHdcpSharedMemory &shm,
                                    uint8_t outEdkeyKs[rdna4hdcp::kHdcp2EdkeyKsBytes],
                                    uint8_t outRiv[rdna4hdcp::kHdcp2RivBytes]) {
    if (!validate_hdcp_status(shm) || !outEdkeyKs || !outRiv) return false;
    const auto &out = shm.out_msg.hdcp2_prepare_process_authentication_message_v2;
    if (out.prepare.msg1_status != 0u) return false;
    const uint8_t *msg = out.prepare.prepare_message;
    if (msg[0] != rdna4hdcp::Hdcp2MsgId::SkeSendEks) return false;
    memcpy(outEdkeyKs, msg + 1u, rdna4hdcp::kHdcp2EdkeyKsBytes);
    memcpy(outRiv, msg + 1u + rdna4hdcp::kHdcp2EdkeyKsBytes, rdna4hdcp::kHdcp2RivBytes);
    return true;
}

inline bool fill_hdcp2_validate_rx_id_list(TaHdcpSharedMemory &shm, uint32_t sessionHandle,
                                           const uint8_t rxInfo[rdna4hdcp::kHdcp2RxInfoBytes],
                                           const uint8_t seqNumV[rdna4hdcp::kHdcp2SeqNumBytes],
                                           const uint8_t vPrime[rdna4hdcp::kHdcp2VPrimeBytes],
                                           const uint8_t *rxIdList, uint32_t rxIdCount) {
    if (!rxInfo || !seqNumV || !vPrime || rxIdCount > rdna4hdcp::kHdcp2MaxDevices) return false;
    if (rxIdCount > 0u && !rxIdList) return false;
    const uint32_t listBytes = rxIdCount * rdna4hdcp::kHdcp2ReceiverIdBytes;
    const uint32_t msgBytes = 1u + rdna4hdcp::kHdcp2RxInfoBytes + rdna4hdcp::kHdcp2SeqNumBytes +
                              rdna4hdcp::kHdcp2VPrimeBytes + listBytes;
    if (msgBytes > kTaHdcp2RxBufMaxSize) return false;

    init_hdcp2_proc_prep(shm, sessionHandle);
    auto &in = shm.in_msg.hdcp2_prepare_process_authentication_message_v2;
    in.process.msg1_desc.msg_id   = TaHdcp2MsgId::RepAuthSendRecvIdList;
    in.process.msg1_desc.msg_size = msgBytes;
    uint8_t *dst = in.process.receiver_message;
    uint32_t off = 0u;
    dst[off++] = rdna4hdcp::Hdcp2MsgId::RepeaterSendReceiverIds;
    memcpy(dst + off, rxInfo, rdna4hdcp::kHdcp2RxInfoBytes); off += rdna4hdcp::kHdcp2RxInfoBytes;
    memcpy(dst + off, seqNumV, rdna4hdcp::kHdcp2SeqNumBytes); off += rdna4hdcp::kHdcp2SeqNumBytes;
    memcpy(dst + off, vPrime, rdna4hdcp::kHdcp2VPrimeBytes); off += rdna4hdcp::kHdcp2VPrimeBytes;
    if (listBytes > 0u) {
        memcpy(dst + off, rxIdList, listBytes);
    }
    in.prepare.msg1_id = TaHdcp2MsgId::RepAuthSendAck;
    return true;
}

inline bool parse_hdcp2_validate_rx_id_list(const TaHdcpSharedMemory &shm,
                                            uint8_t outVAck[rdna4hdcp::kHdcp2VAckBytes]) {
    if (!validate_hdcp_status(shm) || !outVAck) return false;
    const auto &out = shm.out_msg.hdcp2_prepare_process_authentication_message_v2;
    if (out.process.msg1_status != 0u || out.prepare.msg1_status != 0u) return false;
    if (out.prepare.prepare_message[0] != rdna4hdcp::Hdcp2MsgId::RepeaterSendAck) return false;
    memcpy(outVAck, out.prepare.prepare_message + 1u, rdna4hdcp::kHdcp2VAckBytes);
    return true;
}

inline void fill_hdcp2_prepare_stream_manage(TaHdcpSharedMemory &shm, uint32_t sessionHandle,
                                             uint8_t contentType) {
    init_hdcp2_proc_prep(shm, sessionHandle);
    auto &in = shm.in_msg.hdcp2_prepare_process_authentication_message_v2;
    in.process.msg1_desc.msg_id   = TaHdcp2MsgId::SignalContentTypeDp;
    in.process.msg1_desc.msg_size = kTaHdcp2MsgSizeStreamTypeDp;
    in.process.receiver_message[0] = (contentType != 0u) ? 1u : 0u;
    in.prepare.msg1_id            = TaHdcp2MsgId::RepAuthStreamManage;
}

inline bool parse_hdcp2_prepare_stream_manage(const TaHdcpSharedMemory &shm,
                                              uint8_t outSeqNumM[rdna4hdcp::kHdcp2SeqNumBytes],
                                              uint8_t outK[2],
                                              uint8_t outStreamIdType[2]) {
    if (!validate_hdcp_status(shm) || !outSeqNumM || !outK || !outStreamIdType) return false;
    const auto &out = shm.out_msg.hdcp2_prepare_process_authentication_message_v2;
    if (out.prepare.msg1_status != 0u) return false;
    const uint8_t *msg = out.prepare.prepare_message;
    if (msg[0] != rdna4hdcp::Hdcp2MsgId::RepeaterStreamManage) return false;
    memcpy(outSeqNumM, msg + 1u, rdna4hdcp::kHdcp2SeqNumBytes);
    memcpy(outK, msg + 4u, 2u);
    memcpy(outStreamIdType, msg + 6u, 2u);
    return true;
}

inline void fill_hdcp2_validate_m_prime(TaHdcpSharedMemory &shm, uint32_t sessionHandle,
                                        const uint8_t mPrime[rdna4hdcp::kHdcp2MPrimeBytes]) {
    init_hdcp2_proc_prep(shm, sessionHandle);
    auto &in = shm.in_msg.hdcp2_prepare_process_authentication_message_v2;
    in.process.msg1_desc.msg_id   = TaHdcp2MsgId::RepAuthStreamReady;
    in.process.msg1_desc.msg_size = kTaHdcp2MsgSizeRepStreamReady;
    in.process.receiver_message[0] = rdna4hdcp::Hdcp2MsgId::RepeaterStreamReady;
    memcpy(in.process.receiver_message + 1u, mPrime, rdna4hdcp::kHdcp2MPrimeBytes);
}

// ---- HDMI I2C Multi-Chunk Transfer Planner (DC_I2C 255-Byte FIFO Safe) ----

constexpr uint32_t kHdcpI2cMaxBurstBytes = 240u;
constexpr uint32_t kHdcpI2cMaxTotalBytes = 1024u;
constexpr uint32_t kHdcpI2cMaxChunks     = 8u;

constexpr bool is_hdmi_hdcp_fifo_offset(uint8_t offset) {
    return offset == rdna4hdcp::kHdmiHdcp14KsvFifo ||
           offset == rdna4hdcp::kHdmiHdcp2WriteMessage ||
           offset == rdna4hdcp::kHdmiHdcp2ReadMessage;
}

struct HdcpI2cChunk {
    bool     hasSubAddr  = false;
    uint8_t  subAddr     = 0u;
    uint32_t bufOffset   = 0u;
    uint32_t len         = 0u;
};

struct HdcpI2cChunkPlan {
    uint32_t     count = 0u;
    HdcpI2cChunk chunks[kHdcpI2cMaxChunks] {};
};

inline bool plan_hdmi_i2c_chunks(uint8_t baseOffset, uint32_t totalLen, bool isWrite,
                                 HdcpI2cChunkPlan &out) {
    out = {};
    if (totalLen == 0u || totalLen > kHdcpI2cMaxTotalBytes) return false;
    const bool isFifo = is_hdmi_hdcp_fifo_offset(baseOffset);
    // HDMI HDCP Write_Message (0x60) is always <= 129 B (fits in one 240 B DC_I2C burst);
    // splitting a FIFO write across separate START/STOP frames would violate HDMI HDCP framing.
    if (isWrite && isFifo && totalLen > kHdcpI2cMaxBurstBytes) {
        return false;
    }

    uint32_t done = 0u;
    while (done < totalLen) {
        if (out.count >= kHdcpI2cMaxChunks) {
            out = {};
            return false;
        }
        const uint32_t rem = totalLen - done;
        const uint32_t chunkLen = (rem > kHdcpI2cMaxBurstBytes) ? kHdcpI2cMaxBurstBytes : rem;
        HdcpI2cChunk &c = out.chunks[out.count++];
        c.bufOffset = done;
        c.len       = chunkLen;
        if (done == 0u) {
            c.hasSubAddr = true;
            c.subAddr    = baseOffset;
        } else if (isFifo) {
            // Continuation drain from HDMI Read_Message (0x80) or KSV FIFO (0x43).
            c.hasSubAddr = false;
            c.subAddr    = baseOffset;
        } else {
            if (static_cast<uint32_t>(baseOffset) + done > 0xFFu) {
                out = {};
                return false;
            }
            c.hasSubAddr = true;
            c.subAddr    = static_cast<uint8_t>(baseOffset + done);
        }
        done += chunkLen;
    }
    return true;
}

// ---- macOS IOFramebuffer 'hdcp' / 'sHDC' Attribute Contract ----

constexpr uint32_t kAttrLimitHdcp          = 0x68646370u; // 'hdcp' (kIOFBLimitHDCPAttribute)
constexpr uint32_t kAttrLimitHdcpState     = 0x73484443u; // 'sHDC' (kIOFBLimitHDCPStateAttribute)

constexpr uint32_t kHdcpLimitAllowAll      = 0x0u;
constexpr uint32_t kHdcpLimitNoHdcp1x      = 0x1u; // kIOFBHDCPLimit_NoHDCP1x
constexpr uint32_t kHdcpLimitNoHdcp20Type0 = 0x2u; // kIOFBHDCPLimit_NoHDCP20Type0
constexpr uint32_t kHdcpLimitNoHdcp20Type1 = 0x4u; // kIOFBHDCPLimit_NoHDCP20Type1
constexpr uint32_t kHdcpLimitMask          = 0x7u;
constexpr uint32_t kHdcpLimitDisableAll    = 0x7u;

inline void apply_hdcp_limit_mask(uint32_t rawLimitMask, bool bootEnabled,
                                  rdna4hdcp::HdcpPolicy &policy) {
    const uint32_t mask = rawLimitMask & kHdcpLimitMask;
    const bool allow1x    = (mask & kHdcpLimitNoHdcp1x) == 0u;
    const bool allow20T0  = (mask & kHdcpLimitNoHdcp20Type0) == 0u;
    const bool allow20T1  = (mask & kHdcpLimitNoHdcp20Type1) == 0u;
    const bool anyAllowed = allow1x || allow20T0 || allow20T1;

    policy.enabled               = bootEnabled && anyAllowed;
    policy.allow_hdcp14_fallback = allow1x;
    policy.allow_hdcp23          = allow20T0 || allow20T1;
    policy.content_type          = (!allow1x && !allow20T0 && allow20T1)
                                       ? rdna4hdcp::ContentType::Type1
                                       : rdna4hdcp::ContentType::Type0;
}

inline uint32_t policy_to_hdcp_limit_mask(const rdna4hdcp::HdcpPolicy &policy,
                                          bool bootEnabled, bool taReady) {
    if (!bootEnabled || !taReady || !policy.enabled) {
        return kHdcpLimitDisableAll;
    }
    uint32_t mask = kHdcpLimitAllowAll;
    if (!policy.allow_hdcp14_fallback) mask |= kHdcpLimitNoHdcp1x;
    if (!policy.allow_hdcp23) {
        mask |= kHdcpLimitNoHdcp20Type0 | kHdcpLimitNoHdcp20Type1;
    } else if (policy.content_type == rdna4hdcp::ContentType::Type1) {
        mask |= kHdcpLimitNoHdcp1x | kHdcpLimitNoHdcp20Type0;
    }
    return mask;
}

// Fail-closed 'sHDC' query value: strictly 0 unless policy enabled, PSP TA ready, AND authenticated.
inline uint32_t hdcp_state_attr_value(const rdna4hdcp::HdcpCapabilityReport &rep) {
    if (!rep.policy_enabled || !rep.psp_ta_ready || !rep.link_authenticated) {
        return 0u;
    }
    if (rep.active_version == rdna4hdcp::HdcpVersion::Hdcp23) return 2u;
    if (rep.active_version == rdna4hdcp::HdcpVersion::Hdcp14) return 1u;
    return 0u;
}

// ---- Honest Read-Only Telemetry Formatting ----

inline const char *hdcp_state_name(rdna4hdcp::HdcpState st) {
    switch (st) {
    case rdna4hdcp::HdcpState::Disabled:          return "disabled";
    case rdna4hdcp::HdcpState::CapProbe:          return "cap-probe";
    case rdna4hdcp::HdcpState::Auth23:            return "auth-2.3";
    case rdna4hdcp::HdcpState::FallbackAuth14:    return "auth-1.4";
    case rdna4hdcp::HdcpState::Authenticated:     return "authenticated";
    case rdna4hdcp::HdcpState::LocalityCheck:     return "locality-check";
    case rdna4hdcp::HdcpState::RepeaterTopology:  return "repeater-topo";
    case rdna4hdcp::HdcpState::LinkIntegrityPoll: return "integrity-poll";
    case rdna4hdcp::HdcpState::Reauth:            return "reauth";
    case rdna4hdcp::HdcpState::FailedClosed:      return "failed-closed";
    }
    return "unknown";
}

inline const char *hdcp_version_name(rdna4hdcp::HdcpVersion ver) {
    switch (ver) {
    case rdna4hdcp::HdcpVersion::None:   return "none";
    case rdna4hdcp::HdcpVersion::Hdcp14: return "1.4";
    case rdna4hdcp::HdcpVersion::Hdcp23: return "2.3";
    }
    return "none";
}

inline const char *hdcp_failure_name(rdna4hdcp::FailureReason r) {
    switch (r) {
    case rdna4hdcp::FailureReason::None:                    return "none";
    case rdna4hdcp::FailureReason::KillSwitchDisabled:      return "kill-switch";
    case rdna4hdcp::FailureReason::InvalidBinding:          return "invalid-binding";
    case rdna4hdcp::FailureReason::PspTaUnavailable:        return "psp-ta-unavailable";
    case rdna4hdcp::FailureReason::DtmTopologyFailed:       return "dtm-topology-failed";
    case rdna4hdcp::FailureReason::TransportError:          return "transport-error";
    case rdna4hdcp::FailureReason::SinkNotCapable:          return "sink-not-capable";
    case rdna4hdcp::FailureReason::Type1RequiresHdcp23:     return "type1-requires-2.3";
    case rdna4hdcp::FailureReason::SessionCreateFailed:     return "session-create-failed";
    case rdna4hdcp::FailureReason::CertValidationFailed:    return "cert-invalid";
    case rdna4hdcp::FailureReason::TimeoutCertRx:           return "timeout-cert";
    case rdna4hdcp::FailureReason::TimeoutHPrime:           return "timeout-hprime";
    case rdna4hdcp::FailureReason::HPrimeMismatch:          return "hprime-mismatch";
    case rdna4hdcp::FailureReason::TimeoutPairing:          return "timeout-pairing";
    case rdna4hdcp::FailureReason::PairingStoreFailed:      return "pairing-failed";
    case rdna4hdcp::FailureReason::TimeoutLPrime:           return "timeout-lprime";
    case rdna4hdcp::FailureReason::LPrimeMismatch:          return "lprime-mismatch";
    case rdna4hdcp::FailureReason::SkePrepareFailed:        return "ske-failed";
    case rdna4hdcp::FailureReason::TimeoutRepeaterTopology: return "timeout-repeater";
    case rdna4hdcp::FailureReason::MaxDevsExceeded:         return "max-devs-exceeded";
    case rdna4hdcp::FailureReason::MaxCascadeExceeded:      return "max-cascade-exceeded";
    case rdna4hdcp::FailureReason::Type1TopologyDenied:     return "type1-topo-denied";
    case rdna4hdcp::FailureReason::SeqNumVInvalid:          return "seq-num-v-invalid";
    case rdna4hdcp::FailureReason::SeqNumVRollover:         return "seq-num-v-rollover";
    case rdna4hdcp::FailureReason::RepeaterAuthFailed:      return "repeater-auth-failed";
    case rdna4hdcp::FailureReason::TimeoutStreamReady:      return "timeout-stream-ready";
    case rdna4hdcp::FailureReason::MPrimeMismatch:          return "mprime-mismatch";
    case rdna4hdcp::FailureReason::InvalidKsv:              return "invalid-ksv";
    case rdna4hdcp::FailureReason::R0Mismatch:              return "r0-mismatch";
    case rdna4hdcp::FailureReason::EncryptionEnableFailed:  return "enc-enable-failed";
    case rdna4hdcp::FailureReason::LinkIntegrityFailure:    return "link-integrity-failed";
    case rdna4hdcp::FailureReason::RiPrimeMismatch:         return "ri-prime-mismatch";
    case rdna4hdcp::FailureReason::ReauthRequested:         return "reauth-requested";
    case rdna4hdcp::FailureReason::ReauthBudgetExhausted:   return "reauth-exhausted";
    case rdna4hdcp::FailureReason::HpdUnplugged:            return "hpd-unplugged";
    case rdna4hdcp::FailureReason::ModesetReset:            return "modeset-reset";
    case rdna4hdcp::FailureReason::S3Suspend:               return "s3-suspend";
    }
    return "unknown";
}

namespace detail {

inline void append_str(char *buf, size_t cap, size_t &pos, const char *s) {
    if (!buf || !s || cap == 0u) return;
    while (*s != '\0' && pos + 1u < cap) {
        buf[pos++] = *s++;
    }
    buf[pos] = '\0';
}

inline void append_hex_digit(char *buf, size_t cap, size_t &pos, uint32_t nibble) {
    static constexpr char kHex[] = "0123456789abcdef";
    if (!buf || pos + 1u >= cap) return;
    buf[pos++] = kHex[nibble & 0xFu];
    buf[pos] = '\0';
}

} // namespace detail

inline size_t format_hdcp_state_telemetry(const rdna4hdcp::HdcpCapabilityReport &rep,
                                          bool connected,
                                          bool isDp,
                                          uint32_t limitMask,
                                          char *outBuf,
                                          size_t outCap) {
    if (!outBuf || outCap == 0u) return 0u;
    size_t pos = 0u;
    outBuf[0] = '\0';
    detail::append_str(outBuf, outCap, pos, "state=");
    detail::append_str(outBuf, outCap, pos, hdcp_state_name(rep.state));
    detail::append_str(outBuf, outCap, pos, " ver=");
    detail::append_str(outBuf, outCap, pos, hdcp_version_name(rep.active_version));
    detail::append_str(outBuf, outCap, pos, " enc=");
    detail::append_str(outBuf, outCap, pos, rep.link_authenticated ? "1" : "0");
    detail::append_str(outBuf, outCap, pos, " ta=");
    detail::append_str(outBuf, outCap, pos, rep.psp_ta_ready ? "1" : "0");
    detail::append_str(outBuf, outCap, pos, " policy=");
    detail::append_str(outBuf, outCap, pos, rep.policy_enabled ? "on" : "off");
    detail::append_str(outBuf, outCap, pos, " conn=");
    detail::append_str(outBuf, outCap, pos, connected ? "1" : "0");
    detail::append_str(outBuf, outCap, pos, " link=");
    detail::append_str(outBuf, outCap, pos, isDp ? "dp" : "hdmi");
    detail::append_str(outBuf, outCap, pos, " limit=0x");
    detail::append_hex_digit(outBuf, outCap, pos, limitMask & kHdcpLimitMask);
    detail::append_str(outBuf, outCap, pos, " fairplay=0 reason=");
    detail::append_str(outBuf, outCap, pos, hdcp_failure_name(rep.last_failure));
    return pos;
}

} // namespace hdcp_hw
} // namespace dcn
} // namespace garnet
