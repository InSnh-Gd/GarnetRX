#pragma once

#include "amdgpu_vram.h"
#include "garnet_vcn_control_pure.h"
#include "garnet_vcn_queue_pure.h"
#include "rdna4_vmid_pool.h"
#include "vcn_v5_0_0.h"
#include "../vcn/garnet_jpeg_v5_pure.h"
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>

class IOTimerEventSource;
class IOWorkLoop;

namespace amdgpu {

struct BringupContext;

namespace vcn5 {

constexpr uint32_t kProbeDpg = 1u << 8;

struct Device {
    struct Instance {
        VRAMAllocation backing {};
        VramLayout memory {};
        IdleGate idle;
        uint32_t base = 0;
        uint32_t writePointer = 0;
        uint32_t sramBytes = 0;
        uint32_t firmwareWindowBytes = 0;
        uint32_t probeVmid = 0;
        uint64_t emitted = 0;
        uint64_t retired = 0;
        bool routed = false;
        bool powerUnconfirmed = false;
        bool ringEnabled = false;
        bool dpgEnabled = false;
        bool staticPowered = false;
    } instances[2];

    struct JpegInstance {
        VRAMAllocation backing {};
        garnet_jpeg5_vram_layout_t memory {};
        garnet_jpeg_pg_state_t pg {};
        uint32_t base = 0;
        uint32_t writePointer = 0;
        uint64_t emitted = 0;
        uint64_t retired = 0;
        uint64_t jobDeadline = 0;   // of the newest job; 0 = none in flight
        uint64_t failedFirst = 0;   // jobs dropped by the last engine reset
        uint64_t failedLast = 0;
        bool routed = false;
        bool ringEnabled = false;
    } jpeg[GARNET_JPEG5_MAX_INSTANCES];

    uint32_t jpegProbeMask = 0;
    uint64_t jpegUserEmitted = 0;
    uint64_t jpegUserRetired = 0;

    IOWorkLoop *workLoop = nullptr;
    IOTimerEventSource *timer = nullptr;
    IOLock *lock = nullptr;
    rdna4vmid::Pool vmids;
    uint32_t probeStatus = 0;
    uint32_t activePowerMask = 0;
    uint64_t userEmitted = 0;
    uint64_t userRetired = 0;
    GarnetVcnJobQueue userJobs {};
    GarnetVcnJobSlot scratchBatch[GARNET_VCN_QUEUE_MAX_INFLIGHT] {};
    bool rebindAllAfterDrain = false;
    garnet_vcn_workload_state_t workload { GARNET_SMU_WORKLOAD_DEFAULT, 0u };
    garnet_vcn_perf_hint_state_t perfHint { 0u, 0u, 0u, 0u, 0u, 0u };
    uint64_t prefixFullCount = 0;
    uint64_t prefixTrimCount = 0;
    uint64_t prefixZeroCount = 0;
    uint64_t cntlRepairCount = 0;
    uint64_t workloadSetCount = 0;
    uint64_t workloadErrCount = 0;
    bool suspended = false;
};

struct VcnVmRegs;
struct BatchUsage;
struct UserIb { uint64_t va; uint32_t dwords; };
uint32_t submit_mask(const BringupContext &ctx);
uint32_t jpeg_submit_mask(const BringupContext &ctx);
bool is_active(const BringupContext &ctx);
kern_return_t submit_user(BringupContext &ctx, uintptr_t owner, uint64_t appKey, uint64_t root, uint64_t tlbSeq,
                          const UserIb &ib, BatchUsage usage, uint32_t &instanceMask, uint64_t &sequence, uint64_t &fault,
                          uint32_t sessSlot = 0u, uint32_t sessId = 0u,
                          const volatile uint32_t *hostIbWords = nullptr,
                          uint32_t ownerPid = 0u);
kern_return_t wait_user(BringupContext &ctx, uint64_t seq, const uint64_t &fault, uint64_t timeoutNs, uint64_t out[3],
                        bool (*aliveFn)(void *) = nullptr, void *aliveCtx = nullptr);
kern_return_t submit_jpeg(BringupContext &ctx, uintptr_t owner, uint64_t root, uint64_t tlbSeq,
                          const uint32_t *ib, uint32_t ibDwords, uint64_t &sequence);
kern_return_t wait_jpeg(BringupContext &ctx, uint64_t seq, const uint64_t &fault, uint64_t timeoutNs, uint64_t out[3],
                        bool (*aliveFn)(void *) = nullptr, void *aliveCtx = nullptr);
kern_return_t release_user_vmid(BringupContext &ctx, uintptr_t owner);
kern_return_t mmhub_vmid_regs(const BringupContext &ctx, uint32_t vmid, VcnVmRegs &regs, uint32_t engine = 17u);
kern_return_t control_verb(BringupContext &ctx, uint64_t argScalar, uint64_t *outExtra, uint32_t outCount);
bool vt_enabled();
bool jpeg_enabled();
bool vt_proc_denied(const char *procName, bool isWsSession);
kern_return_t boot_probe(BringupContext &ctx, bool dpg);
kern_return_t quiesce(BringupContext &ctx, bool forceRecovering = false);
void resume(BringupContext &ctx, bool hwReset = false);
kern_return_t teardown(BringupContext &ctx);

} // namespace vcn5
} // namespace amdgpu
