// SPDX-License-Identifier: MIT
#pragma once

#import "gm_native_objc_objects.h"

NS_ASSUME_NONNULL_BEGIN

__attribute__((visibility("hidden")))
@interface GarnetNativeResidencySet : NSObject
@property(nonatomic, readonly) GarnetDevice *device;
@property(nonatomic, readonly, copy, nullable) NSString *label;
- (nullable NSArray *)gmSnapshot;
@end

// Validate the entire list before publishing any additions or removals.
void gmChangeResidencySets(NSMutableSet<GarnetNativeResidencySet *> *sets, GarnetDevice *device,
                           const id __unsafe_unretained _Nullable * _Nullable values, NSUInteger count, bool add);

NS_ASSUME_NONNULL_END
