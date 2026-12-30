/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_parallel_render.mm - Render passes recorded from several threads.
 */
#import "gm_native_objc_render_encoder_internal.h"
#import "gm_native_objc_texture.h"

using gm::native::mtl::make_native_objc_error;
using gm::native::render_detail::RecordedDraw;

@implementation GarnetNativeRenderCommandEncoder (Parallel)

- (nullable GarnetNativeRenderCommandEncoder *)gmNewParallelChild:(MTLRenderPassDescriptor *)descriptor
                                                            error:(NSError **)error {
    GarnetNativeRenderCommandEncoder *child =
        [[GarnetNativeRenderCommandEncoder alloc] initWithCommandBuffer:_cmdBuf device:self.device
                                                             descriptor:descriptor error:error];
    if (child) child->_parallelChild = true;
    return child;
}

- (void)gmAdoptDrawsOf:(GarnetNativeRenderCommandEncoder *)child {
    if (_ended || !_pools || !child->_pools) return;
    auto &dst = *_pools;
    auto &src = *child->_pools;
    const uint32_t textures = dst.texPool.append(src.texPool), samplers = dst.sampPool.append(src.sampPool),
                   buffers = dst.bufPool.append(src.bufPool), viewports = dst.vpPool.append(src.vpPool),
                   scissors = dst.scPool.append(src.scPool);
    dst.stageBufs.adopt(src.stageBufs);
    const uint32_t queries = static_cast<uint32_t>(_occQueries.size());
    for (RecordedDraw &d : src.draws) {
        for (auto *r : {&d.vsTextures, &d.fsTextures, &d.objTextures}) r->offset += textures;
        for (auto *r : {&d.vsSamplers, &d.fsSamplers, &d.objSamplers}) r->offset += samplers;
        d.retainedBuffers.offset += buffers;
        d.extraViewports.offset += viewports;
        d.extraScissors.offset += scissors;
        d.occlusionQueryIndex += queries;
        /* Equal versions mean equal bindings, and every encoder counts from one. */
        d.vsBindVer += _vsBindVer;
        d.fsBindVer += _fsBindVer;
        d.objBindVer += _objBindVer;
        dst.draws.push_back(std::move(d));
    }
    _vsBindVer += child->_vsBindVer;
    _fsBindVer += child->_fsBindVer;
    _objBindVer += child->_objBindVer;
    for (auto q : child->_occQueries) {
        q.src_query_index += queries;
        _occQueries.push_back(q);
    }
    for (auto &f : child->_pendingUpdateFences) _pendingUpdateFences.push_back(std::move(f));
    for (auto &p : child->_patchPrepasses) _patchPrepasses.push_back(std::move(p));
    for (const auto &u : src.usedIoSurfaceTextures) {
        gm::native::render_detail::record_used_iosurface_texture(dst, u.first, u.second);
    }
    src.clear_keep_capacity();
}

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeParallelRenderCommandEncoder : NSObject
@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;
@end

/* The children record on their own; the pass itself is one encoder that takes their draws, in the order
 * the children were made, when this one ends. */
@implementation GarnetNativeParallelRenderCommandEncoder {
    GarnetNativeCommandBuffer *_command;
    GarnetNativeRenderCommandEncoder *_pass;
    MTLRenderPassDescriptor *_descriptor;
    NSMutableArray<GarnetNativeRenderCommandEncoder *> *_children;
}

- (nullable instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)command
                                    descriptor:(MTLRenderPassDescriptor *)descriptor {
    self = [super init];
    if (!self) return nil;
    _pass = [command renderCommandEncoderWithDescriptor:descriptor];
    if (!_pass) return nil;
    _command = command;
    _device = command.device;
    _descriptor = [descriptor copy];
    _children = [NSMutableArray array];
    return self;
}

- (id)commandBuffer { return _command; }

- (nullable id)renderCommandEncoder {
    @synchronized (self) {
        NSError *error = nil;
        GarnetNativeRenderCommandEncoder *child = [_pass gmNewParallelChild:_descriptor error:&error];
        if (child) [_children addObject:child];
        else [_command gmRecordEncodeError:error ?: make_native_objc_error(4, @"the parallel encoder has ended")];
        return child;
    }
}

- (void)endEncoding {
    @synchronized (self) {
        if (!_pass) return;
        for (GarnetNativeRenderCommandEncoder *child in _children) {
            if (![child gmIsEnded]) {
                [_command gmRecordEncodeError:make_native_objc_error(
                    4, @"a parallel render encoder ended before the encoders made from it")];
                [child endEncoding];
            }
            [_pass gmAdoptDrawsOf:child];
        }
        [_pass endEncoding];
        _pass = nil;
        _children = nil;
    }
}

- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index {
    [(id<MTLRenderCommandEncoder>)_pass setColorStoreAction:action atIndex:index];
}
- (void)setDepthStoreAction:(MTLStoreAction)action {
    [(id<MTLRenderCommandEncoder>)_pass setDepthStoreAction:action];
}
- (void)setStencilStoreAction:(MTLStoreAction)action {
    [(id<MTLRenderCommandEncoder>)_pass setStencilStoreAction:action];
}
/* Custom sample positions for depth, the only option, survive every store. */
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)index {
    (void)options; (void)index;
}
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options { (void)options; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options { (void)options; }

- (void)barrierAfterQueueStages:(NSUInteger)after beforeStages:(NSUInteger)before API_AVAILABLE(macos(26.0)) {
    [(id<MTLRenderCommandEncoder>)_pass barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before];
}

/* Debug groups only label captures. */
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

@end

@implementation GarnetNativeCommandBuffer (ParallelRender)
- (nullable id)parallelRenderCommandEncoderWithDescriptor:(id)descriptor {
    return [[GarnetNativeParallelRenderCommandEncoder alloc] initWithCommandBuffer:self descriptor:descriptor];
}
@end
