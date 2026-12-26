/*
 * garnet_commands_internal.h - Slim cross-TU ObjC declarations for command queues,
 * command buffers, encoders, and counter-sampling entry points.
 */
#ifndef GARNET_COMMANDS_INTERNAL_H
#define GARNET_COMMANDS_INTERNAL_H

#include "garnet_metal_internal.h"
#include "garnet_counters.h"
#include "garnet_argument_scan.h"
#include "garnet_mtl4_pure.h"
#include "garnet_vkpool.h"
#include "garnet_async_compute.h"

#ifdef __OBJC__

typedef struct {
    __unsafe_unretained RDNA4Buffer *b;
    VkBuffer buf;
    VkBuffer vkBuf;
    uint64_t off;
    uint64_t len;
    uint64_t va;
    uint32_t gen;
    BOOL     ro;
} RDNA4BufSlot;

typedef struct {
    RDNA4BufSlot buf[31];
    uint32_t     bufMask;
    uint32_t     roBufMask;
    __unsafe_unretained RDNA4Texture *tex[128];
    uint64_t     texMaskLo;
    uint64_t     texMaskHi;
    __unsafe_unretained RDNA4SamplerState *smp[16];
    uint32_t     smpMask;
    const rdna4_argument_scan_reflection_plan *scanPlan;
} RDNA4StageState;

enum {
    RDNA4_RESOURCE_PIPELINE = 0u,
    RDNA4_RESOURCE_BUFFER   = 1u,
    RDNA4_RESOURCE_TEXTURE  = 2u,
    RDNA4_RESOURCE_SAMPLER  = 3u,
    RDNA4_RESOURCE_ACCEL    = 7u,
};

typedef struct {
    const RDNA4StageState *state;
    rdna4_as_work *works;
    size_t count;
} RDNA4ArgumentScanStage;

typedef struct {
    RDNA4ArgumentScanStage *stages;
    size_t count;
} RDNA4ArgumentScanPrepared;

typedef struct {
    rdna4dc_enc dc;
} RDNA4RenderEncCache;

@interface GarnetIOSWriteback : NSObject {
@public
    RDNA4Buffer *buffer;
    uint64_t gen;
}
@end

@interface RDNA4CommandSegment : NSObject {
@public
    VkCommandBuffer _vk;
    VkCommandPool _pool;
    BOOL _isCompute;
    uint32_t _workMask;
    BOOL ended;
    BOOL hostOnly;
    BOOL (^hostAction)(NSError **);
    NSMutableArray *waits;
    NSMutableArray *signals;
    NSMutableArray<RDNA4FenceCheckpoint *> *fenceUpdates;
    NSMutableArray<RDNA4FenceCheckpoint *> *fenceWaits;
    NSMapTable<RDNA4Texture *, GarnetIOSWriteback *> *iosWritebacks;
    NSMapTable *iosUploads;
    NSMutableSet<RDNA4Texture *> *iosWritten;
    NSMutableSet *argumentRefs;
    NSMutableArray *argumentPools;
}
@end

@class RDNA4CommandBuffer;

@interface RDNA4TimelineWaitEntry : NSObject {
@public
    VkSemaphore _sem;
    uint64_t _val;
    VkPipelineStageFlags _stage;
    RDNA4CommandBuffer *_cb;
    BOOL _isCompute;
}
@end

@interface RDNA4CommandQueue : _MTLCommandQueue {
@public
    id _dev;
    NSString *_lbl;
    gm_cmd_sched_t _sched;
    VkCommandPool _gfxPool;
    VkCommandPool _compPool;
    garnet_vkpool_t _cmdPool;
    garnet_vkpool_t _computeCmdPool;
    _Atomic int _orderLastWasCompute;
    _Atomic int _gfxSticky;
    pthread_mutex_t _poolMu;
    pthread_mutex_t _commitMu;
    pthread_mutex_t _tlWaitMu;
    NSMutableArray<RDNA4TimelineWaitEntry *> *_tlWaiters;
    BOOL _tlWaiterActive;
    dispatch_queue_t _directWaitQueue;
    NSMutableArray<RDNA4ResidencySet *> *_residencySets;
    pthread_mutex_t _resMu;
    NSUInteger _gpuPriority;
    unsigned short _gpuPriorityOffset;
    NSUInteger _bgPriority;
    unsigned short _bgPriorityOffset;
    dispatch_queue_t _completionQueue;
    dispatch_queue_t _submissionQueue;
    // The tail of the submission order: a committed buffer, or the place that -enqueue reserved.
    RDNA4CommandBuffer *_lastOrderedCommit;
    dispatch_group_t _enqueueTailGate;
    dispatch_group_t _lastIOSurfaceHandoff;
    BOOL _skipRender;
    BOOL _profilingEnabled;
    BOOL _schedReady;
    BOOL _isOpenGLQueue;
    NSMutableArray<RDNA4CommandBuffer *> *_heldCBs;
    BOOL _heldFlushTimerPending;
    pthread_mutex_t _heldMu;
    pthread_mutex_t _heldFlushMu;
}
- (instancetype)initWithDevice:(id)dev descriptor:(id)desc error:(NSError **)err;
- (BOOL)rdna4EnsureQueueReady GM_OBJC_DIRECT;
- (id)device;
- (NSArray<RDNA4ResidencySnapshot *> *)rdna4ResidencySnapshots;
- (VkCommandBuffer)rdna4AllocCmdFromPool:(VkCommandPool *)outPool GM_OBJC_DIRECT;
- (VkCommandBuffer)rdna4AllocCmdFromPool:(VkCommandPool *)outPool compute:(BOOL)isCompute GM_OBJC_DIRECT;
- (void)rdna4FreeCmd:(VkCommandBuffer)cmd pool:(VkCommandPool)pool GM_OBJC_DIRECT;
- (BOOL)rdna4QueuePrefersGfx GM_OBJC_DIRECT;
- (void)rdna4MarkQueueUsedGfx GM_OBJC_DIRECT;
- (BOOL)rdna4OrderLastWasCompute GM_OBJC_DIRECT;
- (void)rdna4NoteQueueSubmittedCompute:(BOOL)isCompute GM_OBJC_DIRECT;
- (void)rdna4EnqueueTimelineRetire:(RDNA4CommandBuffer *)cb signalVal:(uint64_t)sigVal isCompute:(BOOL)isCompute GM_OBJC_DIRECT;
- (void)rdna4HoldCommandBuffer:(RDNA4CommandBuffer *)cb GM_OBJC_DIRECT;
- (void)rdna4FlushHeldCommandBuffers GM_OBJC_DIRECT;
- (void)rdna4FlushHeldAndCommit:(RDNA4CommandBuffer *)cb GM_OBJC_DIRECT;
@end

GARNET_INTERNAL_EXTERN dispatch_queue_t gm_cb_retire_dispatch_queue(void);

@interface RDNA4CommandBuffer : _MTLCommandBuffer {
@public
    RDNA4CommandQueue *_q;
    id _dev;
    NSString *_lbl;
    BOOL _retainedRefs;
    NSUInteger _protectionOptions;
    VkCommandBuffer _vk;
    VkCommandPool _pool;
    VkCommandBuffer _uploadVk;
    VkCommandPool _uploadPool;
    VkFence _vkFence;
    BOOL _recording;
    BOOL _ended;
    _Atomic bool _committed;
    _Atomic bool _heldOnQueue;
    _Atomic bool _activeEncodeTracked;
    BOOL _retiring;
    BOOL _completed;
    BOOL _iowPublished;
    BOOL _hasIOSWritebacks;
    BOOL _hasIOSUploads;
    BOOL _followsSharedWait;
    BOOL _gpuRetireUnresolved;
    _Atomic int _timelineRetireResult;
    dispatch_group_t _iosHandoff;
    dispatch_group_t _priorIOSurfaceHandoff;
    pthread_t _retireThread;
    pthread_t _schedThread;
    pthread_cond_t _retireCond;
    dispatch_semaphore_t _schedDoneSem;
    uint64_t _pser;
    double _kernelStart;
    double _kernelEnd;
    double _gpuStart;
    double _gpuEnd;
    gm_cb_state_t _core;
    gm_bytes_ring_t _bytesRing;
    gm_cb_res_sync_list_t _resSyncList;
    gm_hazard_tracker_t _hazard;
    NSError *_encErr;
    NSMutableArray *_iow;
    NSMutableArray *_retained;
    NSMutableArray *_heapRetained;
    NSMutableArray<RDNA4Heap *> *_usedHeaps;
    NSMutableArray *_scheduledHandlers;
    NSMutableArray *_completedHandlers;
    NSMutableArray *_presentDrawables;
    NSMutableArray *_pendingEventSignals;
    NSMutableArray *_pendingEventWaits;
    NSMutableArray<RDNA4Buffer *> *_pendingSyncDemote;
    pthread_mutex_t _retireMu;
    NSMutableArray<NSValue *> *_deferredFbs;
    NSMutableArray<NSValue *> *_deferredRps;
    NSMutableArray<NSValue *> *_deferredQueryPools;
    NSMutableArray<RDNA4ResidencySnapshot *> *_residencySnaps;
    BOOL _scheduleAfterPublish;
    BOOL _hasNonVsIOSWrite;
    _Atomic bool _needsDisplayPipeSync;
    RDNA4CommandSegment *_curSegment;
    NSMutableArray<RDNA4CommandSegment *> *_eventSegments;
    _Atomic bool _eventSegmentsSubmitted;
    BOOL _asyncCommitted;
    _Atomic bool _submissionPending;
    dispatch_group_t _deferredSubmission;
    dispatch_group_t _submissionOrder;
    // Set by -enqueue: what this buffer waits for, and what the buffers after it wait for.
    dispatch_group_t _enqueuePrior;
    dispatch_group_t _enqueueGate;
    BOOL _enqueueReserved;
    dispatch_semaphore_t _retireDoneSem;
    NSSet *_bufferAddressResources;
    RDNA4Buffer *_argumentTable;
    RDNA4Buffer *_privateArenaBuf;
    NSUInteger _argumentTableOffset;
    NSUInteger _argumentTableBytes;
    VkDescriptorSet _argumentSets[3];
    uint32_t _argumentTokenCounts[3];
    VkDescriptorPool _dp;
    VkDescriptorPool *_extraDps;
    uint32_t _extraDpCount;
    uint32_t _extraDpCap;
    BOOL _dbRingsBound;
    BOOL _hasPm4Submit;
    uint64_t _pm4ComputeSeq;
    uint64_t _pm4WsSeq;
    uint32_t _pm4WsHwIp;
    gm_cb_seg_queue_t _segQueue;
    NSMutableArray<NSValue *> *_extraSegCmds;
    NSMutableArray<NSValue *> *_extraSegPools;
    VkFence _tailRadvFence;
    VkCommandBuffer _linearInitVk;
    VkCommandPool _linearInitPool;
    NSMutableArray<RDNA4Texture *> *_linearInitTextures;
    NSMutableArray<RDNA4Texture *> *_eventDirty;
    NSMutableSet<RDNA4Texture *> *_eventFlushed;
    NSMapTable<RDNA4Texture *, GarnetIOSWriteback *> *_iosWritebacks;
    _Atomic bool _syncWaiterWaiting;
    NSMutableArray<RDNA4FenceCheckpoint *> *_fenceUpdates;
    NSMutableArray<RDNA4FenceCheckpoint *> *_fenceWaits;
    NSUInteger _fenceUpdatesSealedCount;
    NSUInteger _fenceWaitsSealedCount;
    NSMutableArray *_argumentIntents;
    NSMutableArray *_argumentSummaryAttempts;
    BOOL _isMetal4;
    __weak id _fxEncoder;
    RDNA4Buffer *_logRingBuf;
    uint64_t _logBufferAddr;
    uint32_t _pendingBarrierMask;
    uint32_t _pendingIndirectBarrierMask;
    BOOL _hasWork;
    NSMapTable<NSNumber *, RDNA4Texture *> *_iosPlaneWriters;
    NSMapTable<NSNumber *, NSNumber *> *_iosPlaneWriterSeq;
    NSMapTable<RDNA4Texture *, NSNumber *> *_iosPlaneReaderSeq;
    uint64_t _iosPlaneWriteSeq;
}
- (instancetype)initWithQueue:(RDNA4CommandQueue *)q;
- (instancetype)initWithQueue:(RDNA4CommandQueue *)q retainedReferences:(BOOL)retained;
- (instancetype)initWithMetal4Device:(id)dev command:(VkCommandBuffer)cmd;
- (void)commit;
- (void)commitAndHold;
- (void)waitUntilCompleted;
- (void)rdna4FlushFromHold GM_OBJC_DIRECT;
- (id)device;
- (VkCommandBuffer)vk;
- (VkCommandBuffer)rdna4TrackedVK GM_OBJC_DIRECT;
- (BOOL)rdna4EnsureRecording GM_OBJC_DIRECT;
- (void)rdna4DeferFramebuffer:(VkFramebuffer)fb renderPass:(VkRenderPass)rp GM_OBJC_DIRECT;
- (void)rdna4DeferQueryPool:(VkQueryPool)qp GM_OBJC_DIRECT;
- (void)rdna4Fail:(id)err;
- (NSError *)rdna4Error;
- (void)rdna4Retain:(id)obj;
- (void)rdna4RetainEncoded:(id)obj;
- (void)rdna4RetainArgument:(id)obj;
- (void)rdna4UseResource:(id)resource usage:(MTLResourceUsage)usage GM_OBJC_DIRECT;
- (void)rdna4UseHeap:(id)heap GM_OBJC_DIRECT;
- (void)rdna4UpdateFence:(id<MTLFence>)fence emitBarrier:(BOOL)emitBarrier GM_OBJC_DIRECT;
- (void)rdna4UpdateFence:(id<MTLFence>)fence GM_OBJC_DIRECT;
- (void)rdna4WaitForFence:(id<MTLFence>)fence emitBarrier:(BOOL)emitBarrier GM_OBJC_DIRECT;
- (void)rdna4WaitForFence:(id<MTLFence>)fence GM_OBJC_DIRECT;
- (BOOL)rdna4HasArgumentWrites GM_OBJC_DIRECT;
- (void)rdna4ArgumentCheckpoint GM_OBJC_DIRECT;
- (void)rdna4ArgumentWriteRanges:(id)buf ranges:(NSArray<NSValue *> *)ranges candidates:(NSSet *)cands;
- (VkDescriptorSet)rdna4AllocSet:(VkDescriptorSetLayout)l GM_OBJC_DIRECT;
- (void)rdna4CBRead:(id)res;
- (BOOL)rdna4IOFirstTouch:(RDNA4Texture *)tex GM_OBJC_DIRECT;
- (void)rdna4PrepareDispScanoutForCmd:(VkCommandBuffer)cmd GM_OBJC_DIRECT;
- (void)rdna4NoteDispCommit GM_OBJC_DIRECT;
- (void)rdna4CancelDispSlots GM_OBJC_DIRECT;
- (BOOL)rdna4EncodeOrderedHostAction:(BOOL (^)(NSError **))action error:(NSError **)error;
- (BOOL)rdna4NeedsMetal4LinearInit GM_OBJC_DIRECT;
- (BOOL)rdna4FinishMetal4RecordingWithLinearInit:(VkCommandBuffer)linearInit GM_OBJC_DIRECT;
- (void)rdna4AttachSharedLogState:(id)logState ringBuffer:(id)ringBuf dictionaries:(NSArray *)dicts GM_OBJC_DIRECT;
- (void)rdna4AttachResidencySnapshot:(RDNA4ResidencySnapshot *)snap GM_OBJC_DIRECT;
- (void)rdna4CollectMetal4SurfaceIDs:(NSMutableSet *)outIds GM_OBJC_DIRECT;
- (uint32_t)rdna4CopyMetal4ExtWaits:(VkSemaphore *)sems
                               vals:(uint64_t *)vals
                             stages:(VkPipelineStageFlags *)stages
                           maxCount:(uint32_t)maxCount GM_OBJC_DIRECT;
- (void)rdna4BeginAsyncResSyncCommit;
- (void)rdna4AbortAsyncResSyncCommit;
- (void)rdna4PublishMetal4Submission:(uint64_t)epoch
                       syncobjHandle:(uint32_t)syncobjHandle
                          fenceValue:(uint64_t)fenceValue GM_OBJC_DIRECT;
- (NSArray *)rdna4Metal4FenceUpdates;
- (NSArray *)rdna4Metal4FenceWaits;
- (void)rdna4FailMetal4FenceUpdates:(VkResult)fault GM_OBJC_DIRECT;
- (void)rdna4RetireMetal4Recording GM_OBJC_DIRECT;
- (BOOL)rdna4HasResidency GM_OBJC_DIRECT;
- (BOOL)rdna4HasIOTouches GM_OBJC_DIRECT;
- (BOOL)rdna4CurrentSegmentIsCompute GM_OBJC_DIRECT;
- (void)rdna4FlushManagedBuffer:(RDNA4Buffer *)buf endPass:(void (^)(void))endPass GM_OBJC_DIRECT;
- (void)rdna4FlushPendingBarrierForTransferPreserveNative:(BOOL)preserveNative GM_OBJC_DIRECT;
- (void)rdna4NotePendingBarrier:(uint32_t)dirtyMask GM_OBJC_DIRECT;
- (BOOL)rdna4FillSet:(VkDescriptorSet)set bindings:(const RDNA4PB *)pb count:(uint32_t)n state:(const RDNA4StageState *)st stage:(const char *)nm;
- (BOOL)rdna4Bytes:(const void *)bytes length:(NSUInteger)len buffer:(RDNA4Buffer * __strong *)bufOut offset:(NSUInteger *)offOut;
- (void)rdna4IOWritten:(RDNA4Texture *)t;
- (void)rdna4IOWritten:(RDNA4Texture *)t skipIoAccelPageon:(BOOL)skipPageon;
- (void)rdna4NoteIOSPlaneWriter:(RDNA4Texture *)tex GM_OBJC_DIRECT;
- (RDNA4Texture *)rdna4IOSPlaneWriterFor:(RDNA4Texture *)tex GM_OBJC_DIRECT;
- (BOOL)rdna4IOSPlaneAliasSeqPendingFor:(RDNA4Texture *)tex GM_OBJC_DIRECT;
- (void)rdna4MarkIOSPlaneAliasCopiedFor:(RDNA4Texture *)tex GM_OBJC_DIRECT;
- (void)rdna4TrackResourceWrite:(id)obj;
- (void)rdna4FlushEventWrites:(VkCommandBuffer)cmd GM_OBJC_DIRECT;
- (BOOL)rdna4Finish:(NSError **)err;
- (BOOL)rdna4WaitTimelineVal:(uint64_t)sigVal onComputeQueue:(BOOL)isCompute GM_OBJC_DIRECT;
- (void)rdna4SetTimelineRetireResult:(int)result GM_OBJC_DIRECT;
- (void)rdna4RetireCompleted GM_OBJC_DIRECT;
- (void)rdna4RetireCompletedOnQueue:(dispatch_queue_t)queue GM_OBJC_DIRECT;
- (void)rdna4PoolDone GM_OBJC_DIRECT;
- (void)rdna4TouchManaged:(RDNA4Buffer *)buf GM_OBJC_DIRECT GM_OBJC_EXT_RETAINED;
- (void)rdna4NoteSyncDemote:(RDNA4Buffer *)buf GM_OBJC_DIRECT GM_OBJC_EXT_RETAINED;
- (void)rdna4MarkGlobalManagedDrain GM_OBJC_DIRECT;
- (void)rdna4MarkIndirectArgbufOrRT GM_OBJC_DIRECT;
- (BOOL)rdna4ResidencyNeedsPerDispatchScan GM_OBJC_DIRECT;
- (void)rdna4EnumerateResidencyTextures:(void (^)(RDNA4Texture *tex, BOOL *stop))block GM_OBJC_DIRECT;
- (NSSet *)rdna4ResidencyDeclaredResources GM_OBJC_DIRECT;
- (void)rdna4AddExternalTimelineWait:(VkSemaphore)sem value:(uint64_t)val stage:(VkPipelineStageFlags)stage GM_OBJC_DIRECT;
- (BOOL)rdna4QueuePM4IB:(const uint32_t *)ibDw length:(uint32_t)lenDw
                   hwIp:(uint32_t)hwIp ctxId:(uint32_t)ctxId isKgq:(BOOL)isKgq GM_OBJC_DIRECT;
- (uint64_t)rdna4LogBufferAddress;
- (BOOL)rdna4TrySwitchToComputeQueue GM_OBJC_DIRECT;
- (void)rdna4PrepareBlitSegment GM_OBJC_DIRECT;
- (void)rdna4EnsureGfxSegment GM_OBJC_DIRECT;
- (void)rdna4FlushPendingBarrierForCompute:(VkCommandBuffer)cmd forceCompute:(BOOL)forceCompute concurrent:(BOOL)allowConcurrent indirect:(BOOL)indirect indirectBuf:(RDNA4Buffer *)indBuf indirectOff:(NSUInteger)indOff GM_OBJC_DIRECT;
- (void)rdna4FlushPendingBarrierForCompute:(VkCommandBuffer)cmd forceCompute:(BOOL)forceCompute concurrent:(BOOL)allowConcurrent indirect:(BOOL)indirect GM_OBJC_DIRECT;
- (void)rdna4FlushPendingBarrierForCompute:(VkCommandBuffer)cmd forceCompute:(BOOL)forceCompute concurrent:(BOOL)allowConcurrent GM_OBJC_DIRECT;
- (void)rdna4FlushPendingBarrierForCompute:(VkCommandBuffer)cmd forceCompute:(BOOL)forceCompute GM_OBJC_DIRECT;
- (void)rdna4FlushPendingBarrierForGraphics GM_OBJC_DIRECT;
- (void)rdna4FlushPendingBarrierForAll GM_OBJC_DIRECT;
- (id)rdna4TrackFXEncoder:(id)encoder GM_OBJC_DIRECT;
- (void)rdna4TouchLinearTexture:(RDNA4Texture *)tex GM_OBJC_DIRECT GM_OBJC_EXT_RETAINED;
- (void)rdna4TouchLinearTexture:(RDNA4Texture *)tex skipIoAccelPageon:(BOOL)skipPageon GM_OBJC_DIRECT GM_OBJC_EXT_RETAINED;
- (void)rdna4TouchLinearTexture:(RDNA4Texture *)tex skipIoAccelPageon:(BOOL)skipPageon forWrite:(BOOL)forWrite GM_OBJC_DIRECT GM_OBJC_EXT_RETAINED;
- (void)rdna4AddInternalCompletedHandler:(void (^)(void))block GM_OBJC_DIRECT;
- (gm_render_pass_buf_t *)rdna4AcquireRenderPassBuf:(BOOL *)ownedOut GM_OBJC_DIRECT;
- (void)rdna4ReleaseRenderPassBuf:(gm_render_pass_buf_t *)pb owned:(BOOL)owned GM_OBJC_DIRECT;
@end

@interface RDNA4CommandBuffer (RDNA4ArgumentCommands)
- (BOOL)rdna4PrepareArguments:(const RDNA4ArgumentTables *)tables resources:(NSSet *)resources writable:(NSSet *)writable scan:(const RDNA4ArgumentScanPrepared *)scan textures:(void (^)(RDNA4Texture *, VkImageLayout, BOOL))prepare GM_OBJC_DIRECT;
- (void)rdna4BindArguments:(const RDNA4ArgumentTables *)tables point:(VkPipelineBindPoint)point layout:(VkPipelineLayout)layout GM_OBJC_DIRECT;
- (void)rdna4CopyArgumentSets:(VkDescriptorSet [3])outSets GM_OBJC_DIRECT;
@end

@interface RDNA4Texture (GarnetCommandsInternal)
- (BOOL)rdna4BufLinear;
- (void)setLayout:(VkImageLayout)layout;
@end

typedef struct RDNA4RenderScratch RDNA4RenderScratch;

@interface RDNA4RenderEncoder : _MTLCommandEncoder {
@public
    RDNA4CommandBuffer *_cb;
    id _dev;
    VkCommandBuffer _vkCmd;
    VkRenderPass _rp;
    VkFramebuffer _fb;
    VkQueryPool _occPool;
    RDNA4Buffer *_visBuf;
    RDNA4RenderPipelineState *_pso;
    RDNA4DepthStencilState *_dsState;
    RDNA4DSInfo _dsi;
    VkFormat _dsVkFmt;
    uint32_t _encSamples;
    uint32_t _na;
    MTLWinding _wind;
    MTLTriangleFillMode _fillMode;
    MTLDepthClipMode _depthClipMode;
    float _tessFactorScale;
    id _tessFactorBuf;
    NSUInteger _tessFactorOff;
    NSUInteger _tessFactorStride;
    id _roReflection;
    BOOL _ended;
    BOOL _dcOn;
    BOOL _hasSamplePos;
    BOOL _fetch;
    BOOL _cleanFastOk;
    uint32_t _vbDirtyMask;
    uint32_t _nvp;
    uint32_t _nsr;
    MTLViewport *_extraVps;
    MTLScissorRect *_extraSrs;
    BOOL _ampHasMappings;
    rdna4amp_mapping _ampMappings[RDNA4AMP_MAX_SUPPORTED_COUNT];
    NSMutableSet *_argumentResources;
    NSMutableSet *_argumentWritable;
    gm_draw_cache_t _dc;
    gm_draw_dirty_t _dd;
    gm_render_pass_buf_t *_pb;
    BOOL _pbOwned;
    gm_occ_t *_occ;
    MTLViewport _vp;
    MTLScissorRect _sr;
    float _blend[4];
    float _bias[3];
    uint32_t _sref[2];
    VkCullModeFlags _cull;
    VkFrontFace _front;
    BOOL _fillLine;
    BOOL _depthClamp;
    uint32_t _rtW;
    uint32_t _rtH;
    uint32_t _w;
    uint32_t _h;
    uint32_t _rtLayers;
    uint32_t _dynDirty;
    BOOL _hostWriteDropped;
    BOOL _inPass;
    gm_render_pso_fast_t _psoFast;
    uint32_t _samplePosCount;
    MTLSamplePosition _samplePos[8];
    NSString *_lbl;
    RDNA4RenderEncCache _encCache;
    VkAttachmentReference _colorRefs[8];
    VkAttachmentReference _resolveRefs[8];
    VkAttachmentReference _inputRefs[8];
    VkImageView _colorAttViews[8];
    VkAttachmentReference _dsRef;
    uint32_t _attCount;
    uint32_t _colorCount;
    BOOL _hasResolve;
    BOOL _hasDepthAtt;
    BOOL _hasStencilAtt;
    BOOL _hasStorageWrite;
    BOOL _passStartedOnce;
    VkRenderPass _contRp;
    NSMutableArray<RDNA4Texture *> *_passAtts;
    uint32_t _vbufStrides[31];
    NSUInteger _ampCount;
    BOOL _dsStateEmitted;
    BOOL _useDynamicRendering;
    gm_eds3_state_t *_eds3;
    BOOL _boundShaderObj;
    VkShaderEXT _boundVsSo;
    VkShaderEXT _boundFsSo;
    BOOL _ws2dCandidate;
    gm_pm4_ws2d_pass_desc_t _ws2dPass;
    gm_pm4_ws2d_layer_t *_ws2dLayers;
    uint32_t _ws2dLayerCount;
    BOOL _ws2dSubmitted;
}
- (instancetype)initWithCB:(RDNA4CommandBuffer *)cb descriptor:(MTLRenderPassDescriptor *)d;
- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb descriptor:(MTLRenderPassDescriptor *)d;
- (RDNA4RenderScratch *)rdna4EnsureScratch GM_OBJC_DIRECT;
- (void)rdna4SetV4DirectArguments:(const rdna4mtl4_arguments *)args fragment:(BOOL)fragment GM_OBJC_DIRECT;
- (void)rdna4EndPass GM_OBJC_DIRECT;
- (void)rdna4BeginPass;
- (void)rdna4SyncResourceSegment;
- (void)rdna4SnapshotResources;
- (void)rdna4OccDraw GM_OBJC_DIRECT;
- (void)rdna4Need:(RDNA4Texture *)t layout:(VkImageLayout)l GM_OBJC_DIRECT GM_OBJC_EXT_RETAINED;
- (void)rdna4NeedTex:(RDNA4Texture *)t layout:(VkImageLayout)l writable:(BOOL)writable GM_OBJC_DIRECT GM_OBJC_EXT_RETAINED;
- (void)rdna4OwnResource:(id)object kind:(uint32_t)kind fragment:(BOOL)fragment index:(NSUInteger)index;
- (void)setTessellationFactorBuffer:(id)b offset:(NSUInteger)off instanceStride:(NSUInteger)st;
- (void)drawPatches:(NSUInteger)cp patchStart:(NSUInteger)ps patchCount:(NSUInteger)pc patchIndexBuffer:(id)pib patchIndexBufferOffset:(NSUInteger)pio instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi;
- (void)drawPatches:(NSUInteger)cp patchIndexBuffer:(id)pib patchIndexBufferOffset:(NSUInteger)pio indirectBuffer:(id)ib indirectBufferOffset:(NSUInteger)ibo;
- (void)drawIndexedPatches:(NSUInteger)cp patchStart:(NSUInteger)ps patchCount:(NSUInteger)pc patchIndexBuffer:(id)pib patchIndexBufferOffset:(NSUInteger)pio controlPointIndexBuffer:(id)cpib controlPointIndexBufferOffset:(NSUInteger)cpio instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi;
- (void)drawIndexedPatches:(NSUInteger)cp patchIndexBuffer:(id)pib patchIndexBufferOffset:(NSUInteger)pio controlPointIndexBuffer:(id)cpib controlPointIndexBufferOffset:(NSUInteger)cpio indirectBuffer:(id)ib indirectBufferOffset:(NSUInteger)ibo;
@end

@interface RDNA4ComputeEncoder : _MTLCommandEncoder {
@public
    RDNA4CommandBuffer *_cb;
    id _dev;
    NSString *_lbl;
    VkCommandBuffer _vkCmd;
    gm_stage_slots_t _slots;
    RDNA4StageState _st;
    id _roReflection;
    RDNA4ComputePipelineState *_pso;
    uint32_t _local[3];
    uint32_t _tgMemLen[32];
    NSUInteger _tgMemLengths[32];
    NSUInteger _threadgroupBytes;
    MTLRegion _stageInRegion;
    BOOL _hasStageInRegion;
    NSMutableSet *_argumentResources;
    NSMutableSet *_argumentWritable;
    BOOL _set0Dirty;
    MTLDispatchType _dispatchType;
    BOOL _pendingSerialBarrier;
    uint32_t _bufStrides[31];
    VkPipeline _boundPipe;
    gm_draw_dirty_t _dd;
    NSMutableArray *_bufTexDirty;
    BOOL _dispatchedAny;
    BOOL _ended;
    gm_pm4_compute_encoder_t _pm4Enc;
    BOOL _pm4Active;
    BOOL _pm4Fallback;
}
- (instancetype)initWithCB:(RDNA4CommandBuffer *)cb;
- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb dispatchType:(MTLDispatchType)dispatchType;
- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb descriptor:(MTLComputePassDescriptor *)d;
- (void)rdna4SnapshotResources;
- (void)rdna4OwnResource:(id)object kind:(uint32_t)kind fragment:(BOOL)fragment index:(NSUInteger)index;
- (void)rdna4ICBComputeBarrier GM_OBJC_DIRECT;
- (void)rdna4SetV4DirectArguments:(const rdna4mtl4_arguments *)args GM_OBJC_DIRECT;
- (void)rdna4ResetComputeCache;
@end

@interface RDNA4BlitEncoder : _MTLCommandEncoder {
@public
    RDNA4CommandBuffer *_cb;
    id _dev;
    NSString *_lbl;
    VkCommandBuffer _vkCmd;
    NSMutableArray *_bufTexDirty;
    BOOL _hasDirtyManagedSync;
    BOOL _blittedAny;
    BOOL _transferWriteDirty;
    BOOL _ended;
}
- (instancetype)initWithCB:(RDNA4CommandBuffer *)cb;
- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb blit:(BOOL)blit;
- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb descriptor:(MTLBlitPassDescriptor *)d;
@end

@interface RDNA4Counter : NSObject {
@public
    NSString *_name;
}
- (instancetype)initWithName:(NSString *)name;
@end

@interface RDNA4CounterSet : NSObject {
@public
    NSString *_name;
    NSArray<id<MTLCounter>> *_counters;
}
- (instancetype)initTimestampSet;
@end

@interface RDNA4CounterSampleBuffer : NSObject {
@public
    id _dev;
    NSString *_lbl;
    VkQueryPool _qp;
    rdna4cnt_pool_state _state;
    pthread_mutex_t _mu;
    BOOL _muInit;
}
- (instancetype)initWithDevice:(id)dev
                    descriptor:(MTLCounterSampleBufferDescriptor *)d
                         error:(NSError **)err;
- (MTLStorageMode)rdna4StorageMode GM_OBJC_DIRECT;
- (BOOL)rdna4SampleOnCommandBuffer:(RDNA4CommandBuffer *)cb
                   vkCommandBuffer:(VkCommandBuffer)cmd
                       sampleIndex:(NSUInteger)sampleIndex
                           barrier:(BOOL)barrier
                        stageFlags:(VkPipelineStageFlagBits)stage
                               who:(const char *)who;
@end

/* Segment flags for coalesced barriers. */
#define GARNET_SEG_DIRTY_COMPUTE      (1u << 0)
#define GARNET_SEG_DIRTY_GRAPHICS     (1u << 1)
#define GARNET_SEG_DIRTY_TRANSFER     (1u << 2)
#define GARNET_SEG_DIRTY_RT           (1u << 3)
#define GARNET_SEG_DIRTY_FULL         (1u << 4)
#define GARNET_SEG_DIRTY_MANAGED_SYNC (1u << 6)

/* Cross-TU command/surface/counter entry points. */
GARNET_INTERNAL_EXTERN VkDescriptorPool rdna4_dp_take(void);
GARNET_INTERNAL_EXTERN void rdna4_dp_give(VkDescriptorPool dp);
GARNET_INTERNAL_EXTERN void rdna4_fence_close(uint64_t serial);
GARNET_INTERNAL_EXTERN int rdna4_event_wait_plain(id ev, uint64_t target, uint64_t timeoutNs);
GARNET_INTERNAL_EXTERN BOOL rdna4_ios_writeback_for_queue(VkCommandBuffer cmd, RDNA4Texture *t, BOOL forceSync, BOOL isComputeQueue);
GARNET_INTERNAL_EXTERN BOOL rdna4_ios_writeback_ex(VkCommandBuffer cmd, RDNA4Texture *t, BOOL forceSync);
GARNET_INTERNAL_EXTERN RDNA4Buffer *rdna4_ios_new_writeback(RDNA4Texture *tex);
GARNET_INTERNAL_EXTERN BOOL rdna4_ios_capture_uploads(RDNA4CommandSegment *segment);
GARNET_INTERNAL_EXTERN void rdna4_ios_retire_uploads(RDNA4CommandSegment *segment);
GARNET_INTERNAL_EXTERN void rdna4_cb_mark_texture_written(RDNA4CommandBuffer *cb, RDNA4Texture *tex);
GARNET_INTERNAL_EXTERN BOOL rdna4_cb_needs_texture_upload(RDNA4CommandBuffer *cb, RDNA4Texture *tex, uint64_t cbId);
GARNET_INTERNAL_EXTERN void rdna4_cb_sync_texture_upload(RDNA4CommandBuffer *cb, VkCommandBuffer cmd, RDNA4Texture *tex, BOOL compute, uint64_t cbId);
GARNET_INTERNAL_EXTERN BOOL rdna4_ios_publish_staging(RDNA4Texture *tex, RDNA4Buffer *staging);
GARNET_INTERNAL_EXTERN BOOL rdna4_ios_publish_staging_gen(RDNA4Texture *tex, RDNA4Buffer *staging,
                                                          uint64_t entryGen, BOOL forceSyncPublish);
GARNET_INTERNAL_EXTERN BOOL rdna4_ios_record_writeback(VkCommandBuffer cmd, RDNA4Texture *tex,
                                                       RDNA4Buffer *staging, BOOL isComputeQueue);
GARNET_INTERNAL_EXTERN NSArray<id<MTLCounterSet>> *rdna4_device_counter_sets(void);
GARNET_INTERNAL_EXTERN id<MTLCounterSampleBuffer> rdna4_device_new_counter_sample_buffer(id dev, MTLCounterSampleBufferDescriptor *desc, NSError **err);
GARNET_INTERNAL_EXTERN void rdna4_device_sample_timestamps(MTLTimestamp *cpuOut, MTLTimestamp *gpuOut);
GARNET_INTERNAL_EXTERN BOOL rdna4_device_supports_counter_sampling(MTLCounterSamplingPoint point);
GARNET_INTERNAL_EXTERN NSArray *rdna4_mtl4_queue_residency_snapshots(id device);
GARNET_INTERNAL_EXTERN NSError *rdna4_counter_err(MTLCounterSampleBufferError code, NSString *msg);

static inline void gm_emit_dynamic_ds_state(VkCommandBuffer cmd,
                                            uint32_t fRead, uint32_t bRead,
                                            uint32_t fWrite, uint32_t bWrite,
                                            uint32_t fRef, uint32_t bRef,
                                            BOOL hasDepth, const float bias[3]) {
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (vk->cmd_set_stencil_compare_mask) {
        vk->cmd_set_stencil_compare_mask(cmd, VK_STENCIL_FACE_FRONT_BIT, fRead);
        vk->cmd_set_stencil_compare_mask(cmd, VK_STENCIL_FACE_BACK_BIT, bRead);
    }
    if (vk->cmd_set_stencil_write_mask) {
        vk->cmd_set_stencil_write_mask(cmd, VK_STENCIL_FACE_FRONT_BIT, fWrite);
        vk->cmd_set_stencil_write_mask(cmd, VK_STENCIL_FACE_BACK_BIT, bWrite);
    }
    if (vk->cmd_set_stencil_reference) {
        vk->cmd_set_stencil_reference(cmd, VK_STENCIL_FACE_FRONT_BIT, fRef);
        vk->cmd_set_stencil_reference(cmd, VK_STENCIL_FACE_BACK_BIT, bRef);
    }
    if (hasDepth && bias && vk->cmd_set_depth_bias) {
        vk->cmd_set_depth_bias(cmd, bias[0], bias[1], bias[2]);
    }
}

static inline void gm_emit_fetch_barrier(VkCommandBuffer cmd) {
    if (!RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    VkMemoryBarrier mb;
    memset(&mb, 0, sizeof(mb));
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                           VK_DEPENDENCY_BY_REGION_BIT, 1u, &mb, 0u, NULL, 0u, NULL);
}

static inline void gm_emit_transfer_to_host_barrier(VkCommandBuffer cmd) {
    if (!RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    VkMemoryBarrier mb;
    memset(&mb, 0, sizeof(mb));
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                           0u, 1u, &mb, 0u, NULL, 0u, NULL);
}

static inline void gm_render_stage_set_buf(RDNA4StageState *st, uint32_t idx, RDNA4Buffer *b, uint64_t off) {
    if (!st || idx >= 31u) return;
    if (b) {
        st->buf[idx].b = b;
        st->buf[idx].buf = [b vkBuffer];
        st->buf[idx].vkBuf = [b vkBuffer];
        st->buf[idx].off = off;
        st->buf[idx].len = (uint64_t)b->_len;
        st->buf[idx].va = [b rdna4InternalGpuAddress];
        st->buf[idx].gen = [b rdna4BackingGen];
        st->buf[idx].ro = b->_hostReadOnly;
        st->bufMask |= (1u << idx);
        if (b->_hostReadOnly) st->roBufMask |= (1u << idx);
        else st->roBufMask &= ~(1u << idx);
    } else {
        memset(&st->buf[idx], 0, sizeof(st->buf[idx]));
        st->bufMask &= ~(1u << idx);
        st->roBufMask &= ~(1u << idx);
    }
}

GARNET_INTERNAL_EXTERN NSData *rdna4x_v5_build_compute_variant_json(const rdna4x_v5_runtime_facts_t *facts,
                                                                    const gm_stage_slots_t *slots,
                                                                    const RDNA4StageState *st,
                                                                    id dev,
                                                                    BOOL wantPartialTg,
                                                                    BOOL wantEmulatedSimd,
                                                                  BOOL wantFolded);
GARNET_INTERNAL_EXTERN NSData *rdna4x_v5_build_render_variant_json(const rdna4x_v5_runtime_facts_t *facts,
                                                                   uint32_t psoColorMask,
                                                                   const MTLPixelFormat psoColorFmts[8],
                                                                   uint32_t passColorMask,
                                                                   const MTLPixelFormat passColorFmts[8],
                                                                   const gm_stage_slots_t *vslots,
                                                                   const gm_stage_slots_t *fslots,
                                                                   const RDNA4StageState *vst,
                                                                   const RDNA4StageState *fst,
                                                                   id dev,
                                                                   BOOL depthClampActive,
                                                                   uint32_t provokingFlags,
                                                                   uint32_t ampFlags,
                                                                   BOOL regionViewports);
GARNET_INTERNAL_EXTERN NSData *rdna4x_v5_build_tile_variant_json(const rdna4x_v5_runtime_facts_t *facts,
                                                                 const gm_stage_slots_t *slots,
                                                                 const RDNA4StageState *st,
                                                                 id dev,
                                                                 uint32_t passImageblockBytes);

#endif /* __OBJC__ */

#endif /* GARNET_COMMANDS_INTERNAL_H */
