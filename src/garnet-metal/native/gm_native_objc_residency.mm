// SPDX-License-Identifier: MIT
#import "gm_native_objc_residency.h"
#import "gm_native_objc_heap.h"
#import "gm_native_objc_mtl4.h"
#import "gm_native_objc_texture.h"

namespace {
id backing(id object) {
    return [object isKindOfClass:GarnetNativeTensor.class] ? [(GarnetNativeTensor *)object gmBacking] : object;
}

bool valid_allocation(id object, GarnetDevice *device) {
    id resource = backing(object);
    return ([resource isKindOfClass:GarnetNativeBuffer.class] ||
            [resource isKindOfClass:GarnetNativeTexture.class] ||
            [resource isKindOfClass:GarnetNativeHeap.class]) && [resource device] == (id)device;
}

bool valid_snapshot(NSArray *allocations) {
    for (id allocation in allocations) {
        id resource = backing(allocation);
        if ([resource isAliasable]) return false;
        if ([resource isKindOfClass:GarnetNativeTexture.class] &&
            [[(GarnetNativeTexture *)resource parentTexture] isAliasable]) return false;
    }
    return true;
}
} // namespace

@implementation GarnetNativeResidencySet {
    NSMutableSet *_pending;
    NSArray *_committed;
    uint64_t _size;
    BOOL _requested;
}
- (instancetype)initWithDevice:(GarnetDevice *)device descriptor:(MTLResidencySetDescriptor *)desc API_AVAILABLE(macos(15.0)) {
    self = [super init];
    if (self) {
        _device = device;
        _label = [desc.label copy];
        _pending = [NSMutableSet setWithCapacity:MIN(desc.initialCapacity, 4096u)];
        _committed = @[];
    }
    return self;
}

- (void)gmChange:(const id __unsafe_unretained *)values count:(NSUInteger)count add:(BOOL)add {
    if (!values && count) [NSException raise:NSInvalidArgumentException format:@"missing allocations"];
    for (NSUInteger i = 0; i < count; ++i) {
        if (!valid_allocation(values[i], _device))
            [NSException raise:NSInvalidArgumentException format:@"invalid allocation or device"];
    }
    @synchronized (self) {
        for (NSUInteger i = 0; i < count; ++i) {
            if (add) [_pending addObject:values[i]];
            else [_pending removeObject:values[i]];
        }
    }
}
- (void)addAllocation:(id)allocation {
    __unsafe_unretained id value = allocation;
    [self gmChange:&value count:1 add:YES];
}
- (void)removeAllocation:(id)allocation {
    __unsafe_unretained id value = allocation;
    [self gmChange:&value count:1 add:NO];
}
- (void)addAllocations:(const id __unsafe_unretained *)allocations count:(NSUInteger)count {
    [self gmChange:allocations count:count add:YES];
}
- (void)removeAllocations:(const id __unsafe_unretained *)allocations count:(NSUInteger)count {
    [self gmChange:allocations count:count add:NO];
}
- (void)removeAllAllocations { @synchronized (self) { [_pending removeAllObjects]; } }
/* Membership queries include uncommitted changes (MTLResidencySet.h); only allocatedSize reports the last commit. */
- (BOOL)containsAllocation:(id)allocation { @synchronized (self) { return [_pending containsObject:allocation]; } }
- (NSArray *)allAllocations { @synchronized (self) { return _pending.allObjects; } }
- (NSUInteger)allocationCount { @synchronized (self) { return _pending.count; } }
- (uint64_t)allocatedSize { @synchronized (self) { return _size; } }

- (void)commit {
    @synchronized (self) {
        NSArray *next = _pending.allObjects;
        uint64_t bytes = 0;
        for (id value in next) {
            id obj = backing(value);
            const uint64_t n = [obj isKindOfClass:GarnetNativeHeap.class]
                ? [(GarnetNativeHeap *)obj size] : [obj allocatedSize];
            if (n > UINT64_MAX - bytes)
                [NSException raise:NSInvalidArgumentException format:@"residency footprint overflow"];
            bytes += n;
        }
        if (_requested && !valid_snapshot(next))
            [NSException raise:NSInvalidArgumentException format:@"aliasable allocation in resident set"];
        _committed = next;
        _size = bytes;
    }
}

// Native BOs stay mapped for their lifetime. Explicit residency additionally
// requires a usable committed set on each update, even without a queue.
- (void)requestResidency {
    @synchronized (self) {
        if (!valid_snapshot(_committed))
            [NSException raise:NSInvalidArgumentException format:@"cannot request aliasable allocation"];
        _requested = YES;
    }
}
- (void)endResidency { @synchronized (self) { _requested = NO; } }
- (NSArray *)gmSnapshot {
    @synchronized (self) { return valid_snapshot(_committed) ? _committed : nil; }
}
@end

void gmChangeResidencySets(NSMutableSet<GarnetNativeResidencySet *> *sets, GarnetDevice *device,
                           const id __unsafe_unretained *values, NSUInteger count, bool add) {
    if (!values && count) [NSException raise:NSInvalidArgumentException format:@"missing residency sets"];
    for (NSUInteger i = 0; i < count; ++i) {
        if (![values[i] isKindOfClass:GarnetNativeResidencySet.class] ||
            [(GarnetNativeResidencySet *)values[i] device] != device)
            [NSException raise:NSInvalidArgumentException format:@"invalid residency set or device"];
    }
    @synchronized (sets) {
        for (NSUInteger i = 0; i < count; ++i) {
            if (add) [sets addObject:values[i]];
            else [sets removeObject:values[i]];
        }
    }
}

@implementation GarnetDevice (Residency)
- (id)newResidencySetWithDescriptor:(MTLResidencySetDescriptor *)descriptor error:(NSError **)error API_AVAILABLE(macos(15.0)) {
    if (error) *error = nil;
    if (![descriptor isKindOfClass:MTLResidencySetDescriptor.class] ||
        descriptor.initialCapacity > 65536u) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @"invalid residency set descriptor or initialCapacity");
        return nil;
    }
    return [[GarnetNativeResidencySet alloc] initWithDevice:self descriptor:descriptor];
}
@end
